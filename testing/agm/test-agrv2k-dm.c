// SPDX-License-Identifier: GPL-2.0-or-later
/* Host model: DMI-visible behavior, GPR/CSR state, and bounded SRAM.
 * The production DM module is compiled directly, without OpenOCD or USB. */
#include "target/agm/agrv2k_dm.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

#define SRAM_BASE UINT32_C(0x20000000)
#define SRAM_SIZE 8192
#define TSELECT 0x7a0
#define TDATA1 0x7a1
#define TDATA2 0x7a2
#define TDATA3 0x7a3
#define TINFO 0x7a4
#define MODEL_TRIGGERS 8
#define TRIGGER_MCONTROL UINT32_C(0x20000000)
#define TRIGGER_MCONTROL6 UINT32_C(0x60000000)
#define TRIGGER_DMODE UINT32_C(0x08000000)
#define TRIGGER_DEBUG UINT32_C(0x00001044)
#define TRIGGER_CHAIN UINT32_C(0x00000800)

struct trigger_regs {
	uint32_t control, address, filter, info;
};

struct model {
	uint32_t dmi[128];
	uint32_t gpr[32];
	uint32_t csr[4096];
	uint8_t memory[SRAM_SIZE];
	int64_t time;
	unsigned int reads, writes, memory_reads, memory_writes, commands, fences, batches, write_batches, exchanges;
	bool running, reset, resume_ack, have_reset;
	bool busy_abstract, busy_sba, stall_halt, reject_csr, progbuf_exception;
	bool error_after_store;
	bool batch_busy_once;
	bool batch_abstract_busy_once;
	struct trigger_regs triggers[MODEL_TRIGGERS];
	unsigned int trigger_count;
	bool no_trigger_filter, reject_trigger_action, fail_trigger_address_once;
	bool fail_step_request_once;
	int fail_read, fail_write;
};

static uint32_t load(struct model *m, uint32_t address, unsigned int size)
{
	assert(address >= SRAM_BASE && (uint64_t)address + size <= SRAM_BASE + SRAM_SIZE);
	m->memory_reads++;
	uint32_t result = 0;
	for (unsigned int i = 0; i < size; ++i)
		result |= (uint32_t)m->memory[address - SRAM_BASE + i] << (8 * i);
	return result;
}

static void store(struct model *m, uint32_t address, unsigned int size, uint32_t value)
{
	assert(address >= SRAM_BASE && (uint64_t)address + size <= SRAM_BASE + SRAM_SIZE);
	for (unsigned int i = 0; i < size; ++i)
		m->memory[address - SRAM_BASE + i] = value >> (8 * i);
	m->memory_writes++;
}

static uint32_t status(struct model *m)
{
	uint32_t value = m->dmi[AGRV2K_DMSTATUS];
	value |= m->reset ? AGRV2K_ANYUNAVAIL :
		m->running ? AGRV2K_ALLRUNNING : AGRV2K_ALLHALTED;
	if (m->resume_ack)
		value |= AGRV2K_ALLRESUMEACK;
	if (m->have_reset)
		value |= AGRV2K_ANYHAVERESET;
	return value;
}

static int model_read(void *ctx, uint32_t reg, uint32_t *value)
{
	struct model *m = ctx;
	assert(reg < 128);
	m->reads++;
	if ((int)reg == m->fail_read)
		return -1;
	*value = reg == AGRV2K_DMSTATUS ? status(m) : m->dmi[reg];
	if (reg == AGRV2K_ABSTRACTCS && m->busy_abstract)
		*value |= AGRV2K_ABSTRACT_BUSY;
	if (reg == AGRV2K_SBCS && m->busy_sba)
		*value |= AGRV2K_SBBUSY;
	if (reg == AGRV2K_SBDATA0 && (m->dmi[AGRV2K_SBCS] & AGRV2K_SBREADONDATA)) {
		unsigned int size = 1U << ((m->dmi[AGRV2K_SBCS] >> 17) & 7);
		m->dmi[AGRV2K_SBDATA0] = load(m, m->dmi[AGRV2K_SBADDRESS0], size);
		if (m->dmi[AGRV2K_SBCS] & AGRV2K_SBAUTOINCREMENT)
			m->dmi[AGRV2K_SBADDRESS0] += size;
	}
	return 0;
}

static int model_read_many(void *ctx, const uint32_t *regs,
		uint32_t *values, unsigned int count)
{
	struct model *m = ctx;
	m->batches++;
	for (unsigned int i = 0; i < count; ++i) {
		if (model_read(ctx, regs[i], &values[i]) != 0)
			return -1;
		if (m->batch_busy_once && regs[i] == AGRV2K_SBCS) {
			values[i] |= AGRV2K_SBBUSY;
			m->batch_busy_once = false;
		}
	}
	return 0;
}

static uint32_t model_csr_read(struct model *m, unsigned int reg)
{
	struct trigger_regs *trigger = &m->triggers[m->csr[TSELECT]];
	switch (reg) {
	case TDATA1: return trigger->control;
	case TDATA2: return trigger->address;
	case TDATA3: return trigger->filter;
	case TINFO: return trigger->info;
	default: return m->csr[reg];
	}
}

static void model_csr_write(struct model *m, unsigned int reg, uint32_t value)
{
	struct trigger_regs *trigger = &m->triggers[m->csr[TSELECT]];
	switch (reg) {
	case TSELECT:
		m->csr[reg] = m->trigger_count ? value % m->trigger_count : 0;
		break;
	case TDATA1:
		trigger->control = m->reject_trigger_action ? value & ~UINT32_C(0x1000) : value;
		break;
	case TDATA2:
		assert(!(trigger->control & 7));
		trigger->address = value;
		break;
	default:
		m->csr[reg] = value;
		break;
	}
}

static bool model_execution_trigger(const struct model *m)
{
	for (unsigned int i = 0; i < m->trigger_count; ++i) {
		const struct trigger_regs *trigger = &m->triggers[i];
		uint32_t flags = TRIGGER_DMODE | TRIGGER_DEBUG;
		if ((trigger->control & flags) == flags && trigger->address == m->csr[AGRV2K_CSR_DPC])
			return true;
	}
	return false;
}

static void run_progbuf(struct model *m)
{
	if (m->progbuf_exception) {
		m->dmi[AGRV2K_ABSTRACTCS] |= 3U << 8;
		return;
	}
	assert(!m->running);
	if ((m->dmi[AGRV2K_ABSTRACTCS] >> 24) >= 2)
		assert(m->dmi[AGRV2K_PROGBUF0 + 1] == UINT32_C(0x00100073));
	else
		assert(m->dmi[AGRV2K_DMSTATUS] & AGRV2K_IMPEBREAK);
	uint32_t insn = m->dmi[AGRV2K_PROGBUF0];
	unsigned int opcode = insn & 127;
	unsigned int rs1 = (insn >> 15) & 31, rs2 = (insn >> 20) & 31;
	unsigned int rd = (insn >> 7) & 31, funct3 = (insn >> 12) & 7;
	if (opcode == 3) {
		unsigned int size = 1U << (funct3 & 3);
		m->gpr[rd] = load(m, m->gpr[rs1], size);
	} else if (opcode == 0x23) {
		store(m, m->gpr[rs1], 1U << funct3, m->gpr[rs2]);
	} else if (opcode == 0x73) {
		unsigned int csr = insn >> 20;
		if (csr == TDATA3 && m->no_trigger_filter) {
			m->dmi[AGRV2K_ABSTRACTCS] |= 3U << 8;
			return;
		}
		uint32_t old = model_csr_read(m, csr);
		if (funct3 == 1)
			model_csr_write(m, csr, m->gpr[rs1]);
		else
			assert(funct3 == 2 && rs1 == 0);
		if (rd)
			m->gpr[rd] = old;
	} else {
		assert(insn == UINT32_C(0x0330000f) || insn == UINT32_C(0x0000100f));
		m->fences++;
	}
	m->gpr[0] = 0;
}

static void abstract_command(struct model *m, uint32_t command)
{
	m->commands++;
	assert((command >> 24) == 0 && ((command >> 20) & 7) == 2);
	assert(!m->running);
	if (command & (1U << 17)) {
		unsigned int reg = command & 0xffff;
		if ((reg < 4096 && m->reject_csr) || (reg == TDATA3 && m->no_trigger_filter)) {
			m->dmi[AGRV2K_ABSTRACTCS] |= 2U << 8;
			return;
		}
		assert(reg < 4096 || (reg >= 0x1000 && reg < 0x1020));
		if (command & (1U << 16)) {
			if (reg < 4096)
				model_csr_write(m, reg, m->dmi[AGRV2K_DATA0]);
			else
				m->gpr[reg - 0x1000] = m->dmi[AGRV2K_DATA0];
		} else {
			m->dmi[AGRV2K_DATA0] = reg < 4096 ? model_csr_read(m, reg) : m->gpr[reg - 0x1000];
		}
		m->gpr[0] = 0;
	}
	if (command & (1U << 18))
		run_progbuf(m);
}

static int model_write(void *ctx, uint32_t reg, uint32_t value)
{
	struct model *m = ctx;
	assert(reg < 128);
	m->writes++;
	if ((int)reg == m->fail_write)
		return -1;
	if (reg == AGRV2K_DMCONTROL) {
		bool deassert = m->reset && !(value & AGRV2K_NDMRESET);
		m->reset = value & AGRV2K_NDMRESET;
		if (deassert) {
			m->have_reset = true;
			m->running = !(value & AGRV2K_HALTREQ);
		}
		if (value & AGRV2K_ACKHAVERESET)
			m->have_reset = false;
		if ((value & AGRV2K_HALTREQ) && !m->stall_halt) {
			m->running = false;
			m->csr[AGRV2K_CSR_DCSR] = 3U << 6;
		}
		m->resume_ack = value & AGRV2K_RESUMEREQ;
		if (m->resume_ack) {
			if (m->fail_step_request_once && (m->csr[AGRV2K_CSR_DCSR] & 4)) {
				m->fail_step_request_once = false;
				m->running = true;
				return -1;
			}
			if (model_execution_trigger(m)) {
				m->running = false;
				m->csr[AGRV2K_CSR_DCSR] = (m->csr[AGRV2K_CSR_DCSR] & ~0x1c0U) | (2U << 6);
			} else if (m->csr[AGRV2K_CSR_DCSR] & 4) {
				m->running = false;
				m->csr[AGRV2K_CSR_DPC] += 4;
				m->csr[AGRV2K_CSR_DCSR] = (m->csr[AGRV2K_CSR_DCSR] & ~0x1c0U) | (4U << 6);
			} else {
				m->running = true;
			}
		}
	} else if (reg == AGRV2K_ABSTRACTCS) {
		m->dmi[reg] &= ~(value & AGRV2K_CMDERR_MASK);
		return 0;
	} else if (reg == AGRV2K_COMMAND) {
		abstract_command(m, value);
		if (m->fail_trigger_address_once && (value & 0x3ffffU) == (0x30000U | TDATA2)) {
			m->fail_trigger_address_once = false;
			return -1;
		}
	} else if (reg == AGRV2K_SBCS) {
		assert(!m->busy_sba);
		uint32_t fixed = m->dmi[reg] & UINT32_C(0xe0000fff);
		uint32_t errors = m->dmi[reg] & (AGRV2K_SBERROR_MASK | AGRV2K_SBBUSYERROR);
		m->dmi[reg] = fixed | (errors & ~value) | (value & UINT32_C(0x1f8000));
		return 0;
	} else if (reg == AGRV2K_SBADDRESS0 && (m->dmi[AGRV2K_SBCS] & AGRV2K_SBREADONADDR)) {
		unsigned int size = 1U << ((m->dmi[AGRV2K_SBCS] >> 17) & 7);
		m->dmi[AGRV2K_SBDATA0] = load(m, value, size);
		m->dmi[reg] = value + ((m->dmi[AGRV2K_SBCS] & AGRV2K_SBAUTOINCREMENT) ? size : 0);
		return 0;
	} else if (reg == AGRV2K_SBDATA0) {
		store(m, m->dmi[AGRV2K_SBADDRESS0], 1U << ((m->dmi[AGRV2K_SBCS] >> 17) & 7), value);
		if (m->dmi[AGRV2K_SBCS] & AGRV2K_SBAUTOINCREMENT)
			m->dmi[AGRV2K_SBADDRESS0] += 1U << ((m->dmi[AGRV2K_SBCS] >> 17) & 7);
		if (m->error_after_store)
			m->dmi[AGRV2K_SBCS] |= 2U << 12;
	}
	m->dmi[reg] = value;
	return 0;
}

static int model_write_many(void *ctx, uint32_t reg, const uint32_t *values, unsigned int count)
{
	struct model *m = ctx;
	m->write_batches++;
	assert(reg == AGRV2K_SBDATA0 && count <= 1024);
	for (unsigned int i = 0; i < count; ++i) {
		if (model_write(ctx, reg, values[i]) != 0)
			return -1;
	}
	return 0;
}

static int model_transfer_many(void *ctx, struct agrv2k_dm_transfer *transfers, unsigned int count)
{
	struct model *m = ctx;
	m->exchanges++;
	for (unsigned int i = 0; i < count; ++i) {
		struct agrv2k_dm_transfer *t = &transfers[i];
		int ret = t->write ? model_write(ctx, t->reg, t->value) : model_read(ctx, t->reg, &t->value);
		if (ret)
			return ret;
		if (!t->write && t->reg == AGRV2K_ABSTRACTCS && m->batch_abstract_busy_once) {
			t->value |= AGRV2K_ABSTRACT_BUSY;
			m->batch_abstract_busy_once = false;
		}
	}
	return 0;
}

static int64_t model_now(void *ctx)
{
	return ((struct model *)ctx)->time;
}

static void model_sleep(void *ctx, unsigned int ms)
{
	((struct model *)ctx)->time += ms;
}

static struct agrv2k_dm make_dm(struct model *m)
{
	memset(m, 0, sizeof(*m));
	m->fail_read = -1;
	m->fail_write = -1;
	m->dmi[AGRV2K_DMSTATUS] = 2 | AGRV2K_AUTHENTICATED | AGRV2K_IMPEBREAK;
	m->dmi[AGRV2K_ABSTRACTCS] = (8U << 24) | 1;
	m->dmi[AGRV2K_SBCS] = (1U << 29) | (32U << 5) | 7;
	m->csr[0x301] = UINT32_C(0x40801125);
	for (unsigned int i = 1; i < 32; ++i)
		m->gpr[i] = UINT32_C(0x12340000) + i;
	return (struct agrv2k_dm) {
		.io = {.read = model_read, .write = model_write, .now_ms = model_now,
			.sleep_ms = model_sleep, .ctx = m, .read_many = model_read_many,
			.write_many = model_write_many, .transfer_many = model_transfer_many},
		.timeout_ms = 10,
	};
}

static void check_probe(void)
{
	struct model m;
	struct agrv2k_dm dm = make_dm(&m);
	m.running = true;
	assert(agrv2k_dm_examine(&dm) == AGRV2K_DM_OK);
	assert(m.running && !m.memory_writes);
	assert(dm.version == 2 && dm.progbuf_words == 8);
	m.dmi[AGRV2K_DMSTATUS] = 3 | AGRV2K_AUTHENTICATED;
	assert(agrv2k_dm_examine(&dm) == AGRV2K_DM_OK && dm.version == 3);
	for (unsigned int v = 0; v < 16; ++v) {
		if (v == 2 || v == 3)
			continue;
		m.dmi[AGRV2K_DMSTATUS] = v | AGRV2K_AUTHENTICATED;
		assert(agrv2k_dm_examine(&dm) == AGRV2K_DM_UNSUPPORTED);
	}
	m.dmi[AGRV2K_DMSTATUS] = 2;
	assert(agrv2k_dm_examine(&dm) == AGRV2K_DM_UNSUPPORTED);
}

static void check_registers_and_run(void)
{
	struct model m;
	struct agrv2k_dm dm = make_dm(&m);
	assert(agrv2k_dm_examine(&dm) == 0);
	uint32_t value;
	unsigned int commands = m.commands;
	assert(agrv2k_dm_reg_write(&dm, 0x10000, 123) == AGRV2K_DM_UNSUPPORTED);
	assert(m.commands == commands);
	assert(agrv2k_dm_reg_write(&dm, 0x1001, 0xabcdef01) == 0);
	assert(agrv2k_dm_reg_read(&dm, 0x1001, &value) == 0 && value == 0xabcdef01);
	assert(agrv2k_dm_reg_write(&dm, 0x1000, UINT32_MAX) == 0 && m.gpr[0] == 0);
	m.reject_csr = true;
	uint32_t saved_s0 = m.gpr[8];
	assert(agrv2k_dm_reg_read(&dm, 0x301, &value) == 0 && value == 0x40801125);
	assert(m.gpr[8] == saved_s0);
	assert(agrv2k_dm_reg_write(&dm, AGRV2K_CSR_DPC, SRAM_BASE) == 0);
	assert(m.csr[AGRV2K_CSR_DPC] == SRAM_BASE && m.gpr[8] == saved_s0);
	assert(agrv2k_dm_resume(&dm, true) == 0 && !m.running);
	assert(m.csr[AGRV2K_CSR_DPC] == SRAM_BASE + 4 && m.fences == 2);
	assert(agrv2k_dm_resume(&dm, false) == 0 && m.running);
	assert(!(m.csr[AGRV2K_CSR_DCSR] & 4) && m.fences == 4);
	assert(agrv2k_dm_reg_read(&dm, 0x1001, &value) == AGRV2K_DM_NOT_HALTED);
	assert(agrv2k_dm_halt(&dm) == 0 && !m.running);
	assert(!(m.dmi[AGRV2K_DMCONTROL] & AGRV2K_HALTREQ));
}

static void check_memory(bool sba)
{
	struct model m;
	struct agrv2k_dm dm = make_dm(&m);
	if (!sba)
		m.dmi[AGRV2K_SBCS] = 0;
	assert(agrv2k_dm_examine(&dm) == 0);
	uint8_t input[] = {0xc2, 0xa9, 0x00, 0xff, 0x55, 0x66, 0x80, 0x7f};
	uint8_t output[sizeof(input)];
	uint32_t saved_s0 = m.gpr[8], saved_s1 = m.gpr[9];
	for (unsigned int size = 1; size <= 4; size *= 2) {
		memset(m.memory, 0xcc, sizeof(m.memory));
		assert(agrv2k_dm_write_memory(&dm, SRAM_BASE + 8, size, sizeof(input) / size, input) == 0);
		assert(agrv2k_dm_read_memory(&dm, SRAM_BASE + 8, size, sizeof(input) / size, output) == 0);
		assert(!memcmp(input, output, sizeof(input)));
		assert(m.memory[7] == 0xcc && m.memory[16] == 0xcc);
		assert(m.gpr[8] == saved_s0 && m.gpr[9] == saved_s1);
	}
	unsigned int writes = m.writes;
	assert(agrv2k_dm_write_memory(&dm, SRAM_BASE + 1, 4, 1, input) == AGRV2K_DM_UNSUPPORTED);
	assert(agrv2k_dm_write_memory(&dm, UINT32_C(0xfffffffc), 4, 2, input) == AGRV2K_DM_UNSUPPORTED);
	assert(agrv2k_dm_write_memory(&dm, SRAM_BASE, 0, 1, input) == AGRV2K_DM_UNSUPPORTED);
	assert(m.writes == writes);
	m.running = true;
	if (sba)
		assert(agrv2k_dm_read_memory(&dm, SRAM_BASE, 4, 1, output) == 0);
	else
		assert(agrv2k_dm_write_memory(&dm, SRAM_BASE, 4, 1, input) == AGRV2K_DM_NOT_HALTED);
}

static void check_failures(void)
{
	struct model m;
	struct agrv2k_dm dm = make_dm(&m);
	assert(agrv2k_dm_examine(&dm) == 0);
	uint8_t bytes[4] = {1, 2, 3, 4};
	m.error_after_store = true;
	assert(agrv2k_dm_write_memory(&dm, SRAM_BASE, 4, 1, bytes) == AGRV2K_DM_COMMAND_ERROR);
	assert(m.memory_writes == 1 && m.commands == 0);
	assert(!(m.dmi[AGRV2K_SBCS] & AGRV2K_SBERROR_MASK));
	m.error_after_store = false;
	m.busy_sba = true;
	unsigned int writes = m.writes;
	assert(agrv2k_dm_write_memory(&dm, SRAM_BASE, 4, 1, bytes) == AGRV2K_DM_TIMEOUT);
	assert(m.writes == writes && m.time == 10);
	m.busy_sba = false;
	m.busy_abstract = true;
	uint32_t value;
	assert(agrv2k_dm_reg_read(&dm, 0x1001, &value) == AGRV2K_DM_TIMEOUT);
	assert(m.writes == writes && m.time == 20);
	m.busy_abstract = false;
	m.fail_read = AGRV2K_DATA0;
	assert(agrv2k_dm_reg_read(&dm, 0x1001, &value) == AGRV2K_DM_IO);
	m.fail_read = -1;
	m.fail_write = AGRV2K_COMMAND;
	assert(agrv2k_dm_reg_write(&dm, 0x1001, 0x777) == AGRV2K_DM_IO);
	assert(m.gpr[1] == 0x12340001);
}

static void check_progbuf_failure(void)
{
	struct model m;
	struct agrv2k_dm dm = make_dm(&m);
	m.dmi[AGRV2K_SBCS] = 0;
	assert(agrv2k_dm_examine(&dm) == 0);
	uint32_t s0 = m.gpr[8], s1 = m.gpr[9];
	m.progbuf_exception = true;
	uint8_t bytes[4] = {1, 2, 3, 4};
	assert(agrv2k_dm_write_memory(&dm, SRAM_BASE, 4, 1, bytes) == AGRV2K_DM_COMMAND_ERROR);
	assert(m.gpr[8] == s0 && m.gpr[9] == s1 && m.memory_writes == 0);
	m.progbuf_exception = false;
	dm.progbuf_words = 1;
	dm.impebreak = false;
	assert(agrv2k_dm_write_memory(&dm, SRAM_BASE, 4, 1, bytes) == AGRV2K_DM_UNSUPPORTED);
	dm.impebreak = true;
	m.dmi[AGRV2K_ABSTRACTCS] = (1U << 24) | 1;
	assert(agrv2k_dm_write_memory(&dm, SRAM_BASE, 4, 1, bytes) == 0);
	assert(load(&m, SRAM_BASE, 4) == 0x04030201);
}

static void check_reset_and_contexts(void)
{
	struct model a, b;
	struct agrv2k_dm da = make_dm(&a), db = make_dm(&b);
	assert(agrv2k_dm_examine(&da) == 0 && agrv2k_dm_examine(&db) == 0);
	assert(agrv2k_dm_reset_assert(&da, true) == 0 && a.reset && !b.reset);
	assert(agrv2k_dm_reset_deassert(&da, true) == 0 && !a.reset && !a.running);
	assert(agrv2k_dm_reset_assert(&da, false) == 0);
	assert(agrv2k_dm_reset_deassert(&da, false) == 0 && a.running);
	assert(!b.running && !b.memory_writes);
	a.stall_halt = true;
	assert(agrv2k_dm_halt(&da) == AGRV2K_DM_TIMEOUT && a.running);
	uint32_t value;
	assert(agrv2k_dm_reg_read(&db, 0x1001, &value) == 0 && value == 0x12340001);
}

static void check_burst(void)
{
	struct model m;
	struct agrv2k_dm dm = make_dm(&m);
	assert(agrv2k_dm_examine(&dm) == 0);
	for (unsigned int i = 0; i < SRAM_SIZE; ++i)
		m.memory[i] = (i * 37) ^ 0xa5;
	uint8_t output[SRAM_SIZE];
	assert(agrv2k_dm_read_memory(&dm, SRAM_BASE, 4, SRAM_SIZE / 4, output) == 0);
	assert(!memcmp(output, m.memory, sizeof(output)));
	assert(m.memory_reads == SRAM_SIZE / 4 && m.batches == (SRAM_SIZE / 4 + 254) / 256);
	assert(!(m.dmi[AGRV2K_SBCS] & AGRV2K_SBREADONDATA));
	/* A read at the last two words must not prefetch outside bounded SRAM. */
	assert(agrv2k_dm_read_memory(&dm, SRAM_BASE + SRAM_SIZE - 8, 4, 2, output) == 0);
	assert(!memcmp(output, m.memory + SRAM_SIZE - 8, 8));
	m.batch_busy_once = true;
	unsigned int before = m.memory_reads;
	assert(agrv2k_dm_read_memory(&dm, SRAM_BASE, 4, 2, output) == AGRV2K_DM_COMMAND_ERROR);
	assert(m.memory_reads - before == 2 && m.commands == 0);
	assert(!(m.dmi[AGRV2K_SBCS] & AGRV2K_SBREADONDATA));
	assert(agrv2k_dm_read_memory(&dm, SRAM_BASE, 4, 2, output) == 0);
	m.fail_read = AGRV2K_SBDATA0;
	assert(agrv2k_dm_read_memory(&dm, SRAM_BASE, 4, 2, output) == AGRV2K_DM_IO);
	assert(!(m.dmi[AGRV2K_SBCS] & AGRV2K_SBREADONDATA));
}

static void check_write_burst(void)
{
	struct model m;
	struct agrv2k_dm dm = make_dm(&m);
	assert(agrv2k_dm_examine(&dm) == 0);
	uint8_t input[SRAM_SIZE];
	for (unsigned int i = 0; i < sizeof(input); ++i)
		input[i] = (i * 43) ^ 0x93;
	m.running = true;
	assert(agrv2k_dm_write_memory(&dm, SRAM_BASE, 4, SRAM_SIZE / 4, input) == 0);
	assert(!memcmp(input, m.memory, sizeof(input)) && m.write_batches == 2);
	assert(m.memory_writes == SRAM_SIZE / 4 && m.commands == 0);
	assert(!(m.dmi[AGRV2K_SBCS] & AGRV2K_SBAUTOINCREMENT));
	m.error_after_store = true;
	unsigned int before = m.memory_writes;
	assert(agrv2k_dm_write_memory(&dm, SRAM_BASE, 4, 2, input) == AGRV2K_DM_COMMAND_ERROR);
	assert(m.memory_writes - before == 2 && m.commands == 0);
	assert(!(m.dmi[AGRV2K_SBCS] & (AGRV2K_SBERROR_MASK | AGRV2K_SBAUTOINCREMENT)));
	m.error_after_store = false;
	m.fail_write = AGRV2K_SBDATA0;
	assert(agrv2k_dm_write_memory(&dm, SRAM_BASE, 4, 2, input) == AGRV2K_DM_IO);
	m.fail_write = -1;
	assert(agrv2k_dm_write_memory(&dm, SRAM_BASE, 4, 2, input) == 0);
	/* A one-word peripheral/Flash write must retain the checked scalar path. */
	before = m.write_batches;
	assert(agrv2k_dm_write_memory(&dm, SRAM_BASE, 4, 1, input) == 0);
	assert(m.write_batches == before);
}

static void check_gpr_context(void)
{
	struct model m;
	struct agrv2k_dm dm = make_dm(&m);
	assert(agrv2k_dm_examine(&dm) == 0);
	uint32_t values[32], unchanged[32];
	for (unsigned int i = 1; i < 32; ++i)
		m.gpr[i] = UINT32_C(0xa5010000) + i;
	assert(agrv2k_dm_gpr_read(&dm, UINT32_MAX, values) == 0);
	assert(!memcmp(values, m.gpr, sizeof(values)) && m.exchanges == 1 && m.commands == 31);
	for (unsigned int i = 1; i < 32; ++i)
		values[i] ^= UINT32_C(0xfedcba98);
	assert(agrv2k_dm_gpr_write(&dm, UINT32_MAX, values) == 0);
	assert(!memcmp(values, m.gpr, sizeof(values)) && m.exchanges == 2 && m.commands == 62);
	uint32_t mask = (UINT32_C(1) << 10) | (UINT32_C(1) << 31);
	memcpy(unchanged, m.gpr, sizeof(unchanged));
	values[10] ^= 0xa5a5;
	values[31] ^= 0x5a5a;
	assert(agrv2k_dm_gpr_write(&dm, mask, values) == 0);
	for (unsigned int i = 0; i < 32; ++i)
		assert(m.gpr[i] == (mask & (UINT32_C(1) << i) ? values[i] : unchanged[i]));
	memset(values, 0x63, sizeof(values));
	assert(agrv2k_dm_gpr_read(&dm, mask, values) == 0);
	for (unsigned int i = 0; i < 32; ++i)
		assert(values[i] == (mask & (UINT32_C(1) << i) ? m.gpr[i] : UINT32_C(0x63636363)));
	memset(values, 0x63, sizeof(values));
	memcpy(unchanged, values, sizeof(values));
	m.batch_abstract_busy_once = true;
	assert(agrv2k_dm_gpr_read(&dm, UINT32_MAX, values) == AGRV2K_DM_COMMAND_ERROR);
	assert(!memcmp(values, unchanged, sizeof(values)));
	m.fail_write = AGRV2K_COMMAND;
	unsigned int before = m.commands;
	assert(agrv2k_dm_gpr_read(&dm, UINT32_MAX, values) == AGRV2K_DM_IO);
	assert(m.commands == before && !memcmp(values, unchanged, sizeof(values)));
	assert(agrv2k_dm_gpr_write(&dm, UINT32_MAX, values) == AGRV2K_DM_IO);
	assert(m.commands == before);
	m.fail_write = -1;
	dm.io.transfer_many = NULL;
	assert(agrv2k_dm_gpr_read(&dm, UINT32_MAX, values) == 0);
	assert(!memcmp(values, m.gpr, sizeof(values)));
	assert(agrv2k_dm_gpr_write(&dm, UINT32_MAX, values) == 0);
	m.running = true;
	assert(agrv2k_dm_gpr_read(&dm, UINT32_MAX, values) == AGRV2K_DM_NOT_HALTED);
	assert(agrv2k_dm_gpr_write(&dm, UINT32_MAX, values) == AGRV2K_DM_NOT_HALTED);
	m.running = false;
	dm.io.transfer_many = model_transfer_many;
	m.busy_abstract = true;
	before = m.commands;
	assert(agrv2k_dm_gpr_read(&dm, UINT32_MAX, values) == AGRV2K_DM_TIMEOUT);
	assert(m.commands == before);
}

static void check_trigger_lifecycle(void)
{
	struct model m;
	struct agrv2k_dm dm = make_dm(&m);
	assert(agrv2k_dm_examine(&dm) == 0);
	struct agrv2k_trigger slots[AGRV2K_MAX_TRIGGERS] = {0};
	m.trigger_count = 8;
	m.csr[TSELECT] = 3;
	m.triggers[0] = (struct trigger_regs){TRIGGER_MCONTROL | TRIGGER_DMODE | TRIGGER_DEBUG,
		UINT32_C(0x80003000), 0, 0};
	m.triggers[1].control = TRIGGER_MCONTROL | TRIGGER_CHAIN;
	m.triggers[2].control = TRIGGER_MCONTROL;
	m.triggers[3] = (struct trigger_regs){.control = TRIGGER_MCONTROL, .filter = 1};
	m.triggers[4] = (struct trigger_regs){.control = TRIGGER_MCONTROL6, .address = 0x40};
	m.triggers[5] = (struct trigger_regs){.control = UINT32_C(0xf0000000), .info = 1U << 2};
	struct trigger_regs before[MODEL_TRIGGERS];
	memcpy(before, m.triggers, sizeof(before));
	const uint32_t pc = UINT32_C(0x80004002);
	unsigned int index, other;
	assert(agrv2k_dm_trigger_add(&dm, slots, pc, &index) == 0 && index == 4);
	assert(m.triggers[index].control == (TRIGGER_MCONTROL6 | TRIGGER_DMODE | TRIGGER_DEBUG));
	assert(agrv2k_dm_trigger_add(&dm, slots, pc + 8, &other) == 0 && other == 5);
	assert(m.triggers[other].control == (TRIGGER_MCONTROL | TRIGGER_DMODE | TRIGGER_DEBUG));
	assert(m.csr[TSELECT] == 3 && !memcmp(m.triggers, before, index * sizeof(before[0])));
	m.csr[AGRV2K_CSR_DPC] = pc;
	assert(agrv2k_dm_resume(&dm, false) == 0 && !m.running);
	assert(((m.csr[AGRV2K_CSR_DCSR] >> 6) & 7) == 2);
	assert(agrv2k_dm_trigger_step(&dm, index, &slots[index]) == 0);
	assert(((m.csr[AGRV2K_CSR_DCSR] >> 6) & 7) == 4 && m.csr[AGRV2K_CSR_DPC] == pc + 4);
	assert(m.triggers[index].control == slots[index].control && m.csr[TSELECT] == 3);
	assert(agrv2k_dm_resume(&dm, false) == 0 && m.running);
	assert(agrv2k_dm_halt(&dm) == 0);
	assert(agrv2k_dm_trigger_remove(&dm, index, &slots[index]) == 0 && !slots[index].control);
	assert(agrv2k_dm_trigger_remove(&dm, other, &slots[other]) == 0 && !slots[other].control);
	assert(!memcmp(m.triggers, before, sizeof(before)) && m.csr[TSELECT] == 3);
	assert(!m.memory_writes && !dm.trigger_state_unknown);
}

static void check_trigger_rollback(void)
{
	struct model m;
	struct agrv2k_dm dm = make_dm(&m);
	assert(agrv2k_dm_examine(&dm) == 0);
	struct agrv2k_trigger slots[AGRV2K_MAX_TRIGGERS] = {0};
	m.trigger_count = 2;
	m.csr[TSELECT] = 1;
	m.triggers[0] = (struct trigger_regs){TRIGGER_MCONTROL, 0x20, 0, 0};
	m.triggers[1].control = TRIGGER_MCONTROL | TRIGGER_DMODE | TRIGGER_DEBUG;
	const uint32_t pc = SRAM_BASE + 0x100;
	unsigned int index;
	m.reject_trigger_action = true;
	assert(agrv2k_dm_trigger_add(&dm, slots, pc, &index) == AGRV2K_DM_UNSUPPORTED);
	assert(!slots[0].control && !dm.trigger_state_unknown);
	assert(m.triggers[0].control == TRIGGER_MCONTROL && m.triggers[0].address == 0x20 && m.csr[TSELECT] == 1);
	m.reject_trigger_action = false;
	m.fail_trigger_address_once = true;
	assert(agrv2k_dm_trigger_add(&dm, slots, pc, &index) == AGRV2K_DM_IO);
	assert(!slots[0].control && !dm.trigger_state_unknown);
	assert(m.triggers[0].control == TRIGGER_MCONTROL && m.triggers[0].address == 0x20 && m.csr[TSELECT] == 1);
	assert(agrv2k_dm_trigger_add(&dm, slots, pc, &index) == 0 && index == 0);
	assert(agrv2k_dm_trigger_add(&dm, slots, pc + 4, &index) == AGRV2K_DM_UNSUPPORTED);
	assert(m.csr[TSELECT] == 1 && m.triggers[0].address == pc);
	m.csr[AGRV2K_CSR_DPC] = pc;
	m.fail_step_request_once = true;
	assert(agrv2k_dm_trigger_step(&dm, 0, &slots[0]) == AGRV2K_DM_IO);
	assert(!dm.trigger_state_unknown && !m.running && m.csr[AGRV2K_CSR_DPC] == pc);
	assert(m.triggers[0].control == slots[0].control && m.csr[TSELECT] == 1);
	/* A changed slot is no longer ours to restore. */
	m.triggers[0].address = pc + 4;
	assert(agrv2k_dm_trigger_remove(&dm, 0, &slots[0]) == AGRV2K_DM_COMMAND_ERROR);
	assert(slots[0].control && m.triggers[0].address == pc + 4 && m.csr[TSELECT] == 1);
	m.triggers[0].address = pc;
	m.fail_step_request_once = true;
	m.stall_halt = true;
	assert(agrv2k_dm_trigger_step(&dm, 0, &slots[0]) == AGRV2K_DM_IO);
	assert(dm.trigger_state_unknown && m.running && !(m.triggers[0].control & 4));
}

static void check_trigger_progbuf(void)
{
	struct model m;
	struct agrv2k_dm dm = make_dm(&m);
	assert(agrv2k_dm_examine(&dm) == 0);
	struct agrv2k_trigger slots[AGRV2K_MAX_TRIGGERS] = {0};
	unsigned int index;
	assert(agrv2k_dm_trigger_add(&dm, slots, SRAM_BASE, &index) == AGRV2K_DM_UNSUPPORTED);
	m.trigger_count = 1;
	m.triggers[0].control = TRIGGER_MCONTROL;
	m.reject_csr = true;
	m.no_trigger_filter = true;
	uint32_t s0 = m.gpr[8];
	assert(agrv2k_dm_trigger_add(&dm, slots, SRAM_BASE, &index) == 0 && index == 0 && m.gpr[8] == s0);
	assert(agrv2k_dm_trigger_remove(&dm, index, &slots[index]) == 0 && m.gpr[8] == s0);
}

int main(void)
{
	check_probe();
	check_registers_and_run();
	check_memory(true);
	check_memory(false);
	check_failures();
	check_progbuf_failure();
	check_reset_and_contexts();
	check_burst();
	check_write_burst();
	check_gpr_context();
	check_trigger_lifecycle();
	check_trigger_rollback();
	check_trigger_progbuf();
	puts("AGRV2K_DM_CONTRACTS_PASS groups=13");
	return 0;
}
