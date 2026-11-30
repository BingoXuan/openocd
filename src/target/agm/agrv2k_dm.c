// SPDX-License-Identifier: GPL-2.0-or-later

#include "agrv2k_dm.h"
#include <stddef.h>

int agrv2k_dm_read(struct agrv2k_dm *dm, uint32_t reg, uint32_t *value)
{
	return dm->io.read(dm->io.ctx, reg, value) == 0 ? AGRV2K_DM_OK : AGRV2K_DM_IO;
}

int agrv2k_dm_write(struct agrv2k_dm *dm, uint32_t reg, uint32_t value)
{
	return dm->io.write(dm->io.ctx, reg, value) == 0 ? AGRV2K_DM_OK : AGRV2K_DM_IO;
}

static int wait_bits(struct agrv2k_dm *dm, uint32_t reg, uint32_t mask,
		uint32_t expected, uint32_t *last)
{
	int64_t deadline = dm->io.now_ms(dm->io.ctx) + dm->timeout_ms;
	for (;;) {
		int ret = agrv2k_dm_read(dm, reg, last);
		if (ret != AGRV2K_DM_OK)
			return ret;
		if ((*last & mask) == expected)
			return AGRV2K_DM_OK;
		if (dm->io.now_ms(dm->io.ctx) >= deadline)
			return AGRV2K_DM_TIMEOUT;
		dm->io.sleep_ms(dm->io.ctx, 1);
	}
}

static int require_halted(struct agrv2k_dm *dm)
{
	uint32_t status;
	int ret = agrv2k_dm_read(dm, AGRV2K_DMSTATUS, &status);
	if (ret != AGRV2K_DM_OK)
		return ret;
	return status & AGRV2K_ALLHALTED ? AGRV2K_DM_OK : AGRV2K_DM_NOT_HALTED;
}

static int abstract_ready(struct agrv2k_dm *dm, uint32_t *status)
{
	return wait_bits(dm, AGRV2K_ABSTRACTCS, AGRV2K_ABSTRACT_BUSY, 0, status);
}

static int execute_abstract(struct agrv2k_dm *dm, uint32_t command)
{
	uint32_t status;
	int ret = abstract_ready(dm, &status);
	if (ret != AGRV2K_DM_OK)
		return ret;
	if (status & AGRV2K_CMDERR_MASK) {
		ret = agrv2k_dm_write(dm, AGRV2K_ABSTRACTCS, AGRV2K_CMDERR_MASK);
		if (ret != AGRV2K_DM_OK)
			return ret;
	}
	ret = agrv2k_dm_write(dm, AGRV2K_COMMAND, command);
	if (ret != AGRV2K_DM_OK)
		return ret;
	ret = abstract_ready(dm, &status);
	if (ret != AGRV2K_DM_OK)
		return ret;
	dm->last_cmderr = (status >> 8) & 7;
	if (!dm->last_cmderr)
		return AGRV2K_DM_OK;
	ret = agrv2k_dm_write(dm, AGRV2K_ABSTRACTCS, AGRV2K_CMDERR_MASK);
	if (ret != AGRV2K_DM_OK)
		return ret;
	return dm->last_cmderr == 2 ? AGRV2K_DM_UNSUPPORTED : AGRV2K_DM_COMMAND_ERROR;
}

static int access_register(struct agrv2k_dm *dm, uint32_t regno,
		bool write, uint32_t *value)
{
	/* Access Register: RV32 aarsize=2, transfer=1; register number is 16 bits. */
	uint32_t status;
	int ret = abstract_ready(dm, &status);
	if (ret != AGRV2K_DM_OK)
		return ret;
	if (write) {
		ret = agrv2k_dm_write(dm, AGRV2K_DATA0, *value);
		if (ret != AGRV2K_DM_OK)
			return ret;
	}
	ret = execute_abstract(dm, (2U << 20) | (1U << 17) |
		(write ? (1U << 16) : 0) | regno);
	if (ret == AGRV2K_DM_OK && !write)
		ret = agrv2k_dm_read(dm, AGRV2K_DATA0, value);
	return ret;
}

static bool has_progbuf(const struct agrv2k_dm *dm)
{
	return dm->progbuf_words >= 2 || (dm->progbuf_words == 1 && dm->impebreak);
}

static int execute_progbuf(struct agrv2k_dm *dm, uint32_t instruction)
{
	if (!has_progbuf(dm))
		return AGRV2K_DM_UNSUPPORTED;
	uint32_t status;
	int ret = abstract_ready(dm, &status);
	if (ret != AGRV2K_DM_OK)
		return ret;
	ret = agrv2k_dm_write(dm, AGRV2K_PROGBUF0, instruction);
	if (ret != AGRV2K_DM_OK)
		return ret;
	if (dm->progbuf_words >= 2) {
		ret = agrv2k_dm_write(dm, AGRV2K_PROGBUF0 + 1, UINT32_C(0x00100073));
		if (ret != AGRV2K_DM_OK)
			return ret;
	}
	/* postexec=1, transfer=0: execute without modifying a GPR. */
	return execute_abstract(dm, (2U << 20) | (1U << 18));
}

int agrv2k_dm_examine(struct agrv2k_dm *dm)
{
	uint32_t status;
	int ret = agrv2k_dm_write(dm, AGRV2K_DMCONTROL, AGRV2K_DMACTIVE);
	if (ret != AGRV2K_DM_OK)
		return ret;
	ret = agrv2k_dm_read(dm, AGRV2K_DMSTATUS, &status);
	if (ret != AGRV2K_DM_OK)
		return ret;
	dm->version = status & 15;
	if ((dm->version != 2 && dm->version != 3) ||
		!(status & AGRV2K_AUTHENTICATED) || (status & AGRV2K_ANYNONEXISTENT))
		return AGRV2K_DM_UNSUPPORTED;
	dm->impebreak = status & AGRV2K_IMPEBREAK;
	ret = abstract_ready(dm, &status);
	if (ret != AGRV2K_DM_OK)
		return ret;
	if (!(status & 15))
		return AGRV2K_DM_UNSUPPORTED;
	dm->progbuf_words = (status >> 24) & 31;
	ret = agrv2k_dm_write(dm, AGRV2K_ABSTRACTAUTO, 0);
	if (ret != AGRV2K_DM_OK)
		return ret;
	return agrv2k_dm_read(dm, AGRV2K_SBCS, &dm->sbcs);
}

int agrv2k_dm_halt(struct agrv2k_dm *dm)
{
	int ret = agrv2k_dm_write(dm, AGRV2K_DMCONTROL, AGRV2K_DMACTIVE | AGRV2K_HALTREQ);
	if (ret != AGRV2K_DM_OK)
		return ret;
	uint32_t status;
	ret = wait_bits(dm, AGRV2K_DMSTATUS, AGRV2K_ALLHALTED, AGRV2K_ALLHALTED, &status);
	int cleanup = agrv2k_dm_write(dm, AGRV2K_DMCONTROL, AGRV2K_DMACTIVE);
	return ret != AGRV2K_DM_OK ? ret : cleanup;
}

static int csr_via_progbuf(struct agrv2k_dm *dm, uint32_t csr,
		bool write, uint32_t *value)
{
	if (!has_progbuf(dm) || csr >= 0x1000)
		return AGRV2K_DM_UNSUPPORTED;
	uint32_t saved;
	int ret = access_register(dm, AGRV2K_GPR_BASE + 8, false, &saved);
	if (ret != AGRV2K_DM_OK)
		return ret;
	if (write) {
		ret = access_register(dm, AGRV2K_GPR_BASE + 8, true, value);
		if (ret == AGRV2K_DM_OK)
			/* csrrw x0, csr, x8 */
			ret = execute_progbuf(dm, (csr << 20) | (8U << 15) | (1U << 12) | 0x73);
	} else {
		/* csrrs x8, csr, x0 */
		ret = execute_progbuf(dm, (csr << 20) | (2U << 12) | (8U << 7) | 0x73);
		if (ret == AGRV2K_DM_OK)
			ret = access_register(dm, AGRV2K_GPR_BASE + 8, false, value);
	}
	unsigned int cmderr = dm->last_cmderr;
	int cleanup = access_register(dm, AGRV2K_GPR_BASE + 8, true, &saved);
	if (cleanup != AGRV2K_DM_OK)
		return cleanup;
	dm->last_cmderr = cmderr;
	return ret;
}

int agrv2k_dm_reg_read(struct agrv2k_dm *dm, uint32_t regno, uint32_t *value)
{
	if (regno > AGRV2K_GPR_BASE + 31)
		return AGRV2K_DM_UNSUPPORTED;
	int ret = require_halted(dm);
	if (ret != AGRV2K_DM_OK)
		return ret;
	ret = access_register(dm, regno, false, value);
	if (ret == AGRV2K_DM_UNSUPPORTED && regno < AGRV2K_GPR_BASE)
		ret = csr_via_progbuf(dm, regno, false, value);
	return ret;
}

int agrv2k_dm_reg_write(struct agrv2k_dm *dm, uint32_t regno, uint32_t value)
{
	if (regno > AGRV2K_GPR_BASE + 31)
		return AGRV2K_DM_UNSUPPORTED;
	int ret = require_halted(dm);
	if (ret != AGRV2K_DM_OK)
		return ret;
	ret = access_register(dm, regno, true, &value);
	if (ret == AGRV2K_DM_UNSUPPORTED && regno < AGRV2K_GPR_BASE)
		ret = csr_via_progbuf(dm, regno, true, &value);
	return ret;
}

static int gpr_transfer(struct agrv2k_dm *dm, uint32_t mask, const uint32_t *input, uint32_t *output)
{
	bool write = input != NULL;
	uint32_t values[32] = {0};
	if (!(mask & ~UINT32_C(1)))
		goto done;
	if (!dm->io.transfer_many) {
		for (unsigned int i = 1; i < 32; ++i) {
			if (!(mask & (UINT32_C(1) << i)))
				continue;
			int ret = write ? agrv2k_dm_reg_write(dm, AGRV2K_GPR_BASE + i, input[i]) :
				agrv2k_dm_reg_read(dm, AGRV2K_GPR_BASE + i, &values[i]);
			if (ret != AGRV2K_DM_OK)
				return ret;
		}
		goto done;
	}
	int ret = require_halted(dm);
	uint32_t status;
	if (ret == AGRV2K_DM_OK)
		ret = abstract_ready(dm, &status);
	if (ret == AGRV2K_DM_OK && (status & AGRV2K_CMDERR_MASK))
		ret = agrv2k_dm_write(dm, AGRV2K_ABSTRACTCS, AGRV2K_CMDERR_MASK);
	if (ret != AGRV2K_DM_OK)
		return ret;
	struct agrv2k_dm_transfer transfers[31 * 3];
	unsigned int pos = 0;
	for (unsigned int i = 1; i < 32; ++i) {
		if (!(mask & (UINT32_C(1) << i)))
			continue;
		uint32_t command = (2U << 20) | (1U << 17) |
			(write ? (1U << 16) : 0) | (AGRV2K_GPR_BASE + i);
		if (write)
			transfers[pos++] = (struct agrv2k_dm_transfer){AGRV2K_DATA0, input[i], true};
		transfers[pos++] = (struct agrv2k_dm_transfer){AGRV2K_COMMAND, command, true};
		transfers[pos++] = (struct agrv2k_dm_transfer){AGRV2K_ABSTRACTCS, 0, false};
		if (!write)
			transfers[pos++] = (struct agrv2k_dm_transfer){AGRV2K_DATA0, 0, false};
	}
	if (dm->io.transfer_many(dm->io.ctx, transfers, pos) != 0)
		return AGRV2K_DM_IO;
	/* Every command has its own checked completion. Never accept results
	 * from a busy/failed batch, or replay a partially issued command batch. */
	for (unsigned int i = write ? 2 : 1; i < pos; i += 3) {
		status = transfers[i].value;
		if (status & (AGRV2K_ABSTRACT_BUSY | AGRV2K_CMDERR_MASK)) {
			dm->last_cmderr = (status >> 8) & 7;
			if (abstract_ready(dm, &status) == AGRV2K_DM_OK)
				agrv2k_dm_write(dm, AGRV2K_ABSTRACTCS, AGRV2K_CMDERR_MASK);
			return AGRV2K_DM_COMMAND_ERROR;
		}
	}
	if (!write) {
		pos = 2;
		for (unsigned int i = 1; i < 32; ++i) {
			if (mask & (UINT32_C(1) << i)) {
				values[i] = transfers[pos].value;
				pos += 3;
			}
		}
	}
done:
	if (output) {
		for (unsigned int i = 0; i < 32; ++i) {
			if (mask & (UINT32_C(1) << i))
				output[i] = values[i];
		}
	}
	return AGRV2K_DM_OK;
}

int agrv2k_dm_gpr_read(struct agrv2k_dm *dm, uint32_t mask, uint32_t values[32])
{
	return gpr_transfer(dm, mask, NULL, values);
}

int agrv2k_dm_gpr_write(struct agrv2k_dm *dm, uint32_t mask, const uint32_t values[32])
{
	return gpr_transfer(dm, mask, values, NULL);
}

#define AGRV2K_CSR_MISA 0x301
#define AGRV2K_CSR_TSELECT 0x7a0
#define AGRV2K_CSR_TDATA1 0x7a1
#define AGRV2K_CSR_TDATA2 0x7a2
#define AGRV2K_CSR_TDATA3 0x7a3
#define AGRV2K_CSR_TINFO 0x7a4
#define AGRV2K_TRIGGER_MCONTROL 2U
#define AGRV2K_TRIGGER_MCONTROL6 6U
#define AGRV2K_TRIGGER_DISABLED 15U
#define AGRV2K_TRIGGER_DMODE (UINT32_C(1) << 27)
#define AGRV2K_TRIGGER_CHAIN (UINT32_C(1) << 11)
#define AGRV2K_TRIGGER_ACTION_DEBUG (UINT32_C(1) << 12)
#define AGRV2K_TRIGGER_ACCESS UINT32_C(7)
#define AGRV2K_TRIGGER_EXECUTE UINT32_C(4)

static bool trigger_control_matches(uint32_t actual, uint32_t expected)
{
	/* Ignore maskmax/hit for mcontrol and uncertain/hit1/hit0 for mcontrol6. */
	uint32_t ignored = (expected >> 28) == AGRV2K_TRIGGER_MCONTROL ? UINT32_C(0x07f00000) :
		(expected >> 28) == AGRV2K_TRIGGER_MCONTROL6 ? UINT32_C(0x06400000) : 0;
	return ((actual ^ expected) & ~ignored) == 0;
}

static int trigger_select(struct agrv2k_dm *dm, unsigned int index)
{
	int ret = agrv2k_dm_reg_write(dm, AGRV2K_CSR_TSELECT, index);
	uint32_t selected;
	if (ret == AGRV2K_DM_OK)
		ret = agrv2k_dm_reg_read(dm, AGRV2K_CSR_TSELECT, &selected);
	if (ret == AGRV2K_DM_OK && selected != index)
		return AGRV2K_DM_UNSUPPORTED;
	return ret;
}

static int trigger_restore_select(struct agrv2k_dm *dm, uint32_t select, int result)
{
	int cleanup = trigger_select(dm, select);
	if (cleanup != AGRV2K_DM_OK) {
		dm->trigger_state_unknown = true;
		return cleanup;
	}
	return result;
}

static int trigger_read(struct agrv2k_dm *dm, uint32_t *control, uint32_t *address)
{
	int ret = agrv2k_dm_reg_read(dm, AGRV2K_CSR_TDATA1, control);
	if (ret == AGRV2K_DM_OK)
		ret = agrv2k_dm_reg_read(dm, AGRV2K_CSR_TDATA2, address);
	return ret;
}

static int trigger_write(struct agrv2k_dm *dm, uint32_t control, uint32_t address)
{
	/* Disable all matches before changing the address. Check WARL readback
	 * so an unwanted action or match mode can never reach a running hart. */
	uint32_t actual;
	int ret = agrv2k_dm_reg_write(dm, AGRV2K_CSR_TDATA1, control & ~AGRV2K_TRIGGER_ACCESS);
	if (ret == AGRV2K_DM_OK)
		ret = agrv2k_dm_reg_read(dm, AGRV2K_CSR_TDATA1, &actual);
	if (ret == AGRV2K_DM_OK && (actual & AGRV2K_TRIGGER_ACCESS))
		return AGRV2K_DM_UNSUPPORTED;
	if (ret == AGRV2K_DM_OK)
		ret = agrv2k_dm_reg_write(dm, AGRV2K_CSR_TDATA2, address);
	if (ret == AGRV2K_DM_OK)
		ret = agrv2k_dm_reg_read(dm, AGRV2K_CSR_TDATA2, &actual);
	if (ret == AGRV2K_DM_OK && actual != address)
		return AGRV2K_DM_UNSUPPORTED;
	if (ret == AGRV2K_DM_OK)
		ret = agrv2k_dm_reg_write(dm, AGRV2K_CSR_TDATA1, control);
	if (ret == AGRV2K_DM_OK)
		ret = agrv2k_dm_reg_read(dm, AGRV2K_CSR_TDATA1, &actual);
	if (ret == AGRV2K_DM_OK && !trigger_control_matches(actual, control))
		return AGRV2K_DM_UNSUPPORTED;
	return ret;
}

static bool optional_csr_absent(const struct agrv2k_dm *dm, int result)
{
	/* The program-buffer fallback reports an illegal CSR as an exception. */
	return result == AGRV2K_DM_UNSUPPORTED ||
		(result == AGRV2K_DM_COMMAND_ERROR && dm->last_cmderr == 3);
}

int agrv2k_dm_trigger_add(struct agrv2k_dm *dm, struct agrv2k_trigger slots[AGRV2K_MAX_TRIGGERS],
		uint32_t address, unsigned int *index)
{
	uint32_t misa, select;
	int ret = agrv2k_dm_reg_read(dm, AGRV2K_CSR_MISA, &misa);
	if (ret == AGRV2K_DM_OK)
		ret = agrv2k_dm_reg_read(dm, AGRV2K_CSR_TSELECT, &select);
	if (ret != AGRV2K_DM_OK)
		return optional_csr_absent(dm, ret) ? AGRV2K_DM_UNSUPPORTED : ret;
	uint32_t modes = (1U << 6) | ((misa & (1U << 18)) ? 1U << 4 : 0) |
		((misa & (1U << 20)) ? 1U << 3 : 0);
	bool previous_chain = false;
	ret = AGRV2K_DM_UNSUPPORTED;
	for (unsigned int i = 0; i < AGRV2K_MAX_TRIGGERS; ++i) {
		ret = trigger_select(dm, i);
		if (ret != AGRV2K_DM_OK)
			break;
		uint32_t old_control, old_address;
		ret = trigger_read(dm, &old_control, &old_address);
		if (ret != AGRV2K_DM_OK)
			break;
		unsigned int type = old_control >> 28;
		bool chained = previous_chain || (old_control & AGRV2K_TRIGGER_CHAIN);
		previous_chain = old_control & AGRV2K_TRIGGER_CHAIN;
		ret = AGRV2K_DM_UNSUPPORTED;
		if (!type)
			break;
		if (chained || slots[i].control || (old_control & (AGRV2K_TRIGGER_ACCESS | AGRV2K_TRIGGER_DMODE)))
			continue;
		if (type == AGRV2K_TRIGGER_DISABLED) {
			uint32_t info;
			ret = agrv2k_dm_reg_read(dm, AGRV2K_CSR_TINFO, &info);
			if (optional_csr_absent(dm, ret)) {
				ret = AGRV2K_DM_UNSUPPORTED;
				continue;
			}
			if (ret != AGRV2K_DM_OK)
				break;
			type = (info & (1U << AGRV2K_TRIGGER_MCONTROL)) ? AGRV2K_TRIGGER_MCONTROL :
				(info & (1U << AGRV2K_TRIGGER_MCONTROL6)) ? AGRV2K_TRIGGER_MCONTROL6 : 0;
		}
		ret = AGRV2K_DM_UNSUPPORTED;
		if (type != AGRV2K_TRIGGER_MCONTROL && type != AGRV2K_TRIGGER_MCONTROL6)
			continue;
		/* Respect context filters that another debugger or firmware configured. */
		uint32_t filter;
		ret = agrv2k_dm_reg_read(dm, AGRV2K_CSR_TDATA3, &filter);
		if (ret == AGRV2K_DM_OK && filter) {
			ret = AGRV2K_DM_UNSUPPORTED;
			continue;
		}
		if (ret != AGRV2K_DM_OK && !optional_csr_absent(dm, ret))
			break;
		uint32_t control = ((uint32_t)type << 28) | AGRV2K_TRIGGER_DMODE | modes |
			AGRV2K_TRIGGER_ACTION_DEBUG | AGRV2K_TRIGGER_EXECUTE;
		struct agrv2k_trigger *trigger = &slots[i];
		*trigger = (struct agrv2k_trigger){control, address, old_control, old_address};
		*index = i;
		ret = trigger_write(dm, control, address);
		if (ret != AGRV2K_DM_OK) {
			if (trigger_write(dm, old_control, old_address) == AGRV2K_DM_OK) {
				trigger->control = 0;
				/* WARL rejection can be specific to this slot. */
				if (ret == AGRV2K_DM_UNSUPPORTED)
					continue;
			} else {
				dm->trigger_state_unknown = true;
			}
		}
		break;
	}
	return trigger_restore_select(dm, select, ret);
}

static int trigger_update(struct agrv2k_dm *dm, unsigned int index, const struct agrv2k_trigger *trigger,
		uint32_t control, uint32_t address)
{
	if (index >= AGRV2K_MAX_TRIGGERS || !trigger->control)
		return AGRV2K_DM_UNSUPPORTED;
	uint32_t select, actual, actual_address;
	int ret = agrv2k_dm_reg_read(dm, AGRV2K_CSR_TSELECT, &select);
	if (ret != AGRV2K_DM_OK)
		return ret;
	ret = trigger_select(dm, index);
	if (ret == AGRV2K_DM_OK)
		ret = trigger_read(dm, &actual, &actual_address);
	if (ret == AGRV2K_DM_OK && (actual_address != address || !trigger_control_matches(actual, control))) {
		bool ours = actual_address == trigger->address &&
			(trigger_control_matches(actual, trigger->control) ||
			trigger_control_matches(actual, trigger->control & ~AGRV2K_TRIGGER_EXECUTE));
		bool original = actual_address == trigger->saved_address &&
			trigger_control_matches(actual, trigger->saved_control);
		if (!ours && !original)
			ret = AGRV2K_DM_COMMAND_ERROR;
		else {
			ret = trigger_write(dm, control, address);
			if (ret != AGRV2K_DM_OK && trigger_write(dm, actual, actual_address) != AGRV2K_DM_OK)
				dm->trigger_state_unknown = true;
		}
	}
	return trigger_restore_select(dm, select, ret);
}

int agrv2k_dm_trigger_enable(struct agrv2k_dm *dm, unsigned int index,
		const struct agrv2k_trigger *trigger, bool enable)
{
	uint32_t control = enable ? trigger->control : trigger->control & ~AGRV2K_TRIGGER_EXECUTE;
	return trigger_update(dm, index, trigger, control, trigger->address);
}

int agrv2k_dm_trigger_remove(struct agrv2k_dm *dm, unsigned int index, struct agrv2k_trigger *trigger)
{
	int ret = trigger_update(dm, index, trigger, trigger->saved_control, trigger->saved_address);
	if (ret == AGRV2K_DM_OK)
		trigger->control = 0;
	return ret;
}

int agrv2k_dm_trigger_step(struct agrv2k_dm *dm, unsigned int index, const struct agrv2k_trigger *trigger)
{
	int ret = agrv2k_dm_trigger_enable(dm, index, trigger, false);
	if (ret != AGRV2K_DM_OK)
		return ret;
	ret = agrv2k_dm_resume(dm, true);
	/* An error after RESUMEREQ may leave the hart running. Confirm it is
	 * halted before attempting to restore the breakpoint. */
	if (ret != AGRV2K_DM_OK && agrv2k_dm_halt(dm) != AGRV2K_DM_OK) {
		dm->trigger_state_unknown = true;
		return ret;
	}
	int cleanup = agrv2k_dm_trigger_enable(dm, index, trigger, true);
	if (cleanup != AGRV2K_DM_OK) {
		dm->trigger_state_unknown = true;
		return cleanup;
	}
	return ret;
}

int agrv2k_dm_resume(struct agrv2k_dm *dm, bool step)
{
	uint32_t dcsr;
	int ret = agrv2k_dm_reg_read(dm, AGRV2K_CSR_DCSR, &dcsr);
	if (ret != AGRV2K_DM_OK)
		return ret;
	/* Enable debugger ebreak handling; preserve all unrelated DCSR fields. */
	dcsr = (dcsr & ~4U) | (step ? 4U : 0) | (1U << 15) | (1U << 13) | (1U << 12);
	ret = agrv2k_dm_reg_write(dm, AGRV2K_CSR_DCSR, dcsr);
	if (ret != AGRV2K_DM_OK)
		return ret;
	/* Synchronize data and instruction fetch before running freshly loaded SRAM. */
	ret = execute_progbuf(dm, UINT32_C(0x0330000f));
	if (ret == AGRV2K_DM_OK)
		ret = execute_progbuf(dm, UINT32_C(0x0000100f));
	if (ret != AGRV2K_DM_OK)
		return ret;
	ret = agrv2k_dm_write(dm, AGRV2K_DMCONTROL, AGRV2K_DMACTIVE | AGRV2K_RESUMEREQ);
	if (ret != AGRV2K_DM_OK)
		return ret;
	uint32_t status;
	ret = wait_bits(dm, AGRV2K_DMSTATUS, AGRV2K_ALLRESUMEACK, AGRV2K_ALLRESUMEACK, &status);
	int cleanup = agrv2k_dm_write(dm, AGRV2K_DMCONTROL, AGRV2K_DMACTIVE);
	if (ret != AGRV2K_DM_OK)
		return ret;
	if (cleanup != AGRV2K_DM_OK)
		return cleanup;
	if (step)
		return wait_bits(dm, AGRV2K_DMSTATUS, AGRV2K_ALLHALTED, AGRV2K_ALLHALTED, &status);
	return AGRV2K_DM_OK;
}

int agrv2k_dm_reset_assert(struct agrv2k_dm *dm, bool halt)
{
	return agrv2k_dm_write(dm, AGRV2K_DMCONTROL,
		AGRV2K_DMACTIVE | AGRV2K_NDMRESET | (halt ? AGRV2K_HALTREQ : 0));
}

int agrv2k_dm_reset_deassert(struct agrv2k_dm *dm, bool halt)
{
	int ret = agrv2k_dm_write(dm, AGRV2K_DMCONTROL,
		AGRV2K_DMACTIVE | AGRV2K_ACKHAVERESET | (halt ? AGRV2K_HALTREQ : 0));
	if (ret != AGRV2K_DM_OK)
		return ret;
	uint32_t status;
	uint32_t wanted = halt ? AGRV2K_ALLHALTED : AGRV2K_ALLRUNNING;
	ret = wait_bits(dm, AGRV2K_DMSTATUS, wanted, wanted, &status);
	int cleanup = agrv2k_dm_write(dm, AGRV2K_DMCONTROL, AGRV2K_DMACTIVE);
	return ret != AGRV2K_DM_OK ? ret : cleanup;
}

static bool has_sba(const struct agrv2k_dm *dm, unsigned int size)
{
	/* SBA v1 semantics only. Other implementations use the program buffer. */
	unsigned int encoding = size == 4 ? 2 : size == 2 ? 1 : 0;
	return (dm->sbcs >> 29) == 1 && ((dm->sbcs >> 5) & 127) >= 32 &&
		(dm->sbcs & (1U << encoding));
}

static int sba_wait(struct agrv2k_dm *dm)
{
	uint32_t status;
	int ret = wait_bits(dm, AGRV2K_SBCS, AGRV2K_SBBUSY, 0, &status);
	if (ret != AGRV2K_DM_OK)
		return ret;
	if (status & (AGRV2K_SBERROR_MASK | AGRV2K_SBBUSYERROR))
		return AGRV2K_DM_COMMAND_ERROR;
	return AGRV2K_DM_OK;
}

static int memory_sba(struct agrv2k_dm *dm, uint32_t address,
		unsigned int size, bool write, uint32_t *value)
{
	int ret = sba_wait(dm);
	if (ret != AGRV2K_DM_OK) {
		if (ret == AGRV2K_DM_COMMAND_ERROR)
			agrv2k_dm_write(dm, AGRV2K_SBCS, AGRV2K_SBERROR_MASK | AGRV2K_SBBUSYERROR);
		return ret;
	}
	unsigned int encoding = size == 4 ? 2 : size == 2 ? 1 : 0;
	uint32_t control = (encoding << 17) | (write ? 0 : AGRV2K_SBREADONADDR);
	ret = agrv2k_dm_write(dm, AGRV2K_SBCS, control);
	if (ret == AGRV2K_DM_OK)
		ret = agrv2k_dm_write(dm, AGRV2K_SBADDRESS0, address);
	if (ret == AGRV2K_DM_OK && write)
		ret = agrv2k_dm_write(dm, AGRV2K_SBDATA0, *value);
	if (ret == AGRV2K_DM_OK)
		ret = sba_wait(dm);
	if (ret == AGRV2K_DM_OK && !write)
		ret = agrv2k_dm_read(dm, AGRV2K_SBDATA0, value);
	if (ret == AGRV2K_DM_COMMAND_ERROR)
		agrv2k_dm_write(dm, AGRV2K_SBCS, AGRV2K_SBERROR_MASK | AGRV2K_SBBUSYERROR);
	/* Do not retry an issued SBA transaction through another access method. */
	return ret;
}

static int memory_progbuf(struct agrv2k_dm *dm, uint32_t address,
		unsigned int size, bool write, uint32_t *value)
{
	if (!has_progbuf(dm))
		return AGRV2K_DM_UNSUPPORTED;
	int ret = require_halted(dm);
	if (ret != AGRV2K_DM_OK)
		return ret;
	uint32_t saved_s0, saved_s1;
	ret = access_register(dm, AGRV2K_GPR_BASE + 8, false, &saved_s0);
	if (ret != AGRV2K_DM_OK)
		return ret;
	ret = access_register(dm, AGRV2K_GPR_BASE + 9, false, &saved_s1);
	if (ret != AGRV2K_DM_OK)
		return ret;
	ret = access_register(dm, AGRV2K_GPR_BASE + 8, true, &address);
	if (ret == AGRV2K_DM_OK && write)
		ret = access_register(dm, AGRV2K_GPR_BASE + 9, true, value);
	unsigned int encoding = size == 4 ? 2 : size == 2 ? 1 : 0;
	if (ret == AGRV2K_DM_OK) {
		uint32_t instruction;
		if (write)
			instruction = (9U << 20) | (8U << 15) | (encoding << 12) | 0x23;
		else
			instruction = (8U << 15) | ((encoding + (size < 4 ? 4 : 0)) << 12) |
				(9U << 7) | 0x03;
		ret = execute_progbuf(dm, instruction);
	}
	if (ret == AGRV2K_DM_OK && !write)
		ret = access_register(dm, AGRV2K_GPR_BASE + 9, false, value);
	int cleanup_s0 = access_register(dm, AGRV2K_GPR_BASE + 8, true, &saved_s0);
	int cleanup_s1 = access_register(dm, AGRV2K_GPR_BASE + 9, true, &saved_s1);
	if (ret != AGRV2K_DM_OK)
		return ret;
	return cleanup_s0 != AGRV2K_DM_OK ? cleanup_s0 : cleanup_s1;
}

static int memory_check(uint32_t address, unsigned int size, uint32_t count)
{
	if ((size != 1 && size != 2 && size != 4) || (address & (size - 1)) ||
		(uint64_t)size * count > UINT64_C(0x100000000) - address)
		return AGRV2K_DM_UNSUPPORTED;
	return AGRV2K_DM_OK;
}

static bool burst_read_region(uint32_t address, uint32_t count)
{
	uint64_t end = (uint64_t)address + 4ULL * count;
	/* Only ordinary VF407 flash/SRAM. Never speculate on peripheral windows. */
	return (address >= UINT32_C(0x80000000) && end <= UINT32_C(0x80100000)) ||
		(address >= UINT32_C(0x20000000) && end <= UINT32_C(0x20020000));
}

static void store_le32(uint8_t *buffer, uint32_t value)
{
	for (unsigned int i = 0; i < 4; ++i)
		buffer[i] = value >> (8 * i);
}

static int write_memory_burst(struct agrv2k_dm *dm, uint32_t address,
		uint32_t count, const uint8_t *buffer)
{
	int ret = sba_wait(dm);
	if (ret != AGRV2K_DM_OK)
		return ret;
	ret = agrv2k_dm_write(dm, AGRV2K_SBCS, (2U << 17) | AGRV2K_SBAUTOINCREMENT);
	if (ret == AGRV2K_DM_OK)
		ret = agrv2k_dm_write(dm, AGRV2K_SBADDRESS0, address);
	while (ret == AGRV2K_DM_OK && count) {
		uint32_t values[1024];
		unsigned int words = count < 1024 ? count : 1024;
		for (unsigned int i = 0; i < words; ++i) {
			values[i] = 0;
			for (unsigned int j = 0; j < 4; ++j)
				values[i] |= (uint32_t)*buffer++ << (8 * j);
		}
		if (dm->io.write_many(dm->io.ctx, AGRV2K_SBDATA0, values, words) != 0)
			ret = AGRV2K_DM_IO;
		else
			ret = sba_wait(dm);
		count -= words;
	}
	/* A batch may have written a prefix. Never replay it or fall back. */
	uint32_t status;
	int cleanup = wait_bits(dm, AGRV2K_SBCS, AGRV2K_SBBUSY, 0, &status);
	if (cleanup == AGRV2K_DM_OK)
		cleanup = agrv2k_dm_write(dm, AGRV2K_SBCS,
			(2U << 17) | AGRV2K_SBERROR_MASK | AGRV2K_SBBUSYERROR);
	if (ret == AGRV2K_DM_OK)
		ret = cleanup;
	return ret;
}

static int read_memory_burst(struct agrv2k_dm *dm, uint32_t address,
		uint32_t count, uint8_t *buffer)
{
	int ret = sba_wait(dm);
	if (ret != AGRV2K_DM_OK)
		return ret;
	uint32_t control = (2U << 17) | AGRV2K_SBREADONADDR |
		AGRV2K_SBREADONDATA | AGRV2K_SBAUTOINCREMENT;
	ret = agrv2k_dm_write(dm, AGRV2K_SBCS, control);
	if (ret == AGRV2K_DM_OK)
		ret = agrv2k_dm_write(dm, AGRV2K_SBADDRESS0, address);
	while (ret == AGRV2K_DM_OK && count > 1) {
		/* Every data read starts the next access. Leave the final word for
		 * a non-triggering read, so no access goes past the requested range. */
		unsigned int words = count - 1 < 256 ? count - 1 : 256;
		uint32_t regs[257], values[257];
		for (unsigned int i = 0; i < words; ++i) {
			regs[i] = AGRV2K_SBDATA0;
		}
		/* Sticky SBA errors validate the complete bounded batch. Repeated
		 * SBDATA reads reuse AP TAR instead of alternating it for every word. */
		regs[words] = AGRV2K_SBCS;
		if (dm->io.read_many(dm->io.ctx, regs, values, words + 1) != 0) {
			ret = AGRV2K_DM_IO;
			break;
		}
		if (values[words] & (AGRV2K_SBBUSY | AGRV2K_SBBUSYERROR | AGRV2K_SBERROR_MASK)) {
			ret = AGRV2K_DM_COMMAND_ERROR;
			break;
		}
		for (unsigned int i = 0; i < words; ++i) {
			store_le32(buffer, values[i]);
			buffer += 4;
		}
		count -= words;
	}
	if (ret == AGRV2K_DM_OK)
		ret = sba_wait(dm);
	if (ret == AGRV2K_DM_OK)
		/* Disable read-on-data before consuming the final prefetched word. */
		ret = agrv2k_dm_write(dm, AGRV2K_SBCS, 2U << 17);
	uint32_t value;
	if (ret == AGRV2K_DM_OK)
		ret = agrv2k_dm_read(dm, AGRV2K_SBDATA0, &value);
	if (ret == AGRV2K_DM_OK) {
		store_le32(buffer, value);
		return AGRV2K_DM_OK;
	}
	/* Disable prefetch and clear sticky error only after the bus is idle.
	 * A failed burst is reported; no automatic retry or method fallback. */
	uint32_t status;
	if (wait_bits(dm, AGRV2K_SBCS, AGRV2K_SBBUSY, 0, &status) == AGRV2K_DM_OK)
		agrv2k_dm_write(dm, AGRV2K_SBCS, (2U << 17) | AGRV2K_SBERROR_MASK | AGRV2K_SBBUSYERROR);
	return ret;
}

int agrv2k_dm_read_memory(struct agrv2k_dm *dm, uint32_t address,
		unsigned int size, uint32_t count, uint8_t *buffer)
{
	int ret = memory_check(address, size, count);
	if (ret != AGRV2K_DM_OK)
		return ret;
	if (size == 4 && count > 1 && has_sba(dm, size) && dm->io.read_many &&
		burst_read_region(address, count))
		return read_memory_burst(dm, address, count, buffer);
	for (uint32_t i = 0; i < count; ++i) {
		uint32_t value = 0;
		ret = has_sba(dm, size) ? memory_sba(dm, address, size, false, &value) :
			memory_progbuf(dm, address, size, false, &value);
		if (ret != AGRV2K_DM_OK)
			return ret;
		for (unsigned int j = 0; j < size; ++j)
			*buffer++ = value >> (8 * j);
		address += size;
	}
	return AGRV2K_DM_OK;
}

int agrv2k_dm_write_memory(struct agrv2k_dm *dm, uint32_t address,
		unsigned int size, uint32_t count, const uint8_t *buffer)
{
	int ret = memory_check(address, size, count);
	if (ret != AGRV2K_DM_OK)
		return ret;
	/* Never batch Flash programming or peripheral writes. Only ordinary
	 * SRAM can be staged while the asynchronous loader is running. */
	if (size == 4 && count > 1 && has_sba(dm, size) && dm->io.write_many &&
		address >= UINT32_C(0x20000000) &&
		(uint64_t)address + 4ULL * count <= UINT32_C(0x20020000))
		return write_memory_burst(dm, address, count, buffer);
	for (uint32_t i = 0; i < count; ++i) {
		uint32_t value = 0;
		for (unsigned int j = 0; j < size; ++j)
			value |= (uint32_t)*buffer++ << (8 * j);
		ret = has_sba(dm, size) ? memory_sba(dm, address, size, true, &value) :
			memory_progbuf(dm, address, size, true, &value);
		if (ret != AGRV2K_DM_OK)
			return ret;
		address += size;
	}
	return AGRV2K_DM_OK;
}
