// SPDX-License-Identifier: GPL-2.0-or-later
/* AGRV2K main Flash and explicit Leego factory programming. */
#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include "imp.h"
#include <target/algorithm.h>
#include <target/image.h>
#include <helper/fileio.h>
#include <helper/time_support.h>
#include <helper/binarybuffer.h>

#define AGRV2K_FLASH_BASE UINT32_C(0x80000000)
#define AGRV2K_FLASH_SIZE UINT32_C(0x100000)
#define AGRV2K_SECTOR_SIZE UINT32_C(4096)
#define AGRV2K_FMC UINT32_C(0x40001000)
#define AGRV2K_SR (AGRV2K_FMC + 0x0c)
#define AGRV2K_CR (AGRV2K_FMC + 0x10)
#define AGRV2K_OBR (AGRV2K_FMC + 0x1c)
#define AGRV2K_WRPR (AGRV2K_FMC + 0x20)
#define AGRV2K_OBR_RDPRT (1U << 1)
#define AGRV2K_CR_LOCK (1U << 7)
#define AGRV2K_CR_OPTWRE (1U << 9)
#define AGRV2K_CR_OPT_PROGRAM UINT32_C(0x11)
#define AGRV2K_CR_OPT_ERASE UINT32_C(0x20)
#define AGRV2K_CR_START UINT32_C(0x40)
#define AGRV2K_CR_MODES UINT32_C(0xd6ff)
#define AGRV2K_SR_CLEAR UINT32_C(0x34)
#define AGRV2K_DEVICE_ID_REG UINT32_C(0x03000100)
#define AGRV2K_DEVICE_ID UINT32_C(0x40200001)
#define AGRV2K_BOOT_MODE UINT32_C(0x03000000)
#define AGRV2K_OPTION_BASE UINT32_C(0x81000000)
#define AGRV2K_OPTION_SIZE 128U
#define AGRV2K_OPTION_TIMEOUT 10000U
#define AGRV2K_RDP_OPEN UINT16_C(0x5aa5)
#define AGRV2K_STORAGE_OFFSET UINT32_C(0xe5000)
#define AGRV2K_CPLD_OFFSET UINT32_C(0xe7000)
#define AGRV2K_RECORD_HEADER 256U
#define AGRV2K_FAST_PROGRAM UINT32_C(0x8211)
#define AGRV2K_FAST_STOP UINT32_C(0x200)
/* Beyond 8 KiB, backing up and restoring the FIFO costs more than it saves. */
#define AGRV2K_WRITE_WORK_AREA 8192U

struct agrv2k_flash_bank {
	bool probed;
};

static int agrv2k_wait(struct target *target, unsigned int timeout, bool done)
{
	int64_t deadline = timeval_ms() + timeout;
	for (;;) {
		uint32_t status;
		int ret = target_read_u32(target, AGRV2K_SR, &status);
		if (ret != ERROR_OK)
			return ret;
		if (!(status & 1) && (!done || (status & 0x34))) {
			if (status & 0x14) {
				LOG_TARGET_ERROR(target, "AGRV2K Flash status 0x%08" PRIx32, status);
				return ERROR_FLASH_OPERATION_FAILED;
			}
			return ERROR_OK;
		}
		if (timeval_ms() >= deadline)
			return ERROR_TARGET_TIMEOUT;
		alive_sleep(1);
	}
}

static int agrv2k_lock(struct target *target, uint32_t idle)
{
	/* Never change CR while a timed-out operation is still busy. Error status
	 * does not prevent relocking after the controller becomes idle. */
	int64_t deadline = timeval_ms() + 1000;
	uint32_t status;
	int ret;
	do {
		ret = target_read_u32(target, AGRV2K_SR, &status);
		if (ret != ERROR_OK)
			return ret;
		if (!(status & 1)) {
			int clear = target_write_u32(target, AGRV2K_SR, AGRV2K_SR_CLEAR);
			int lock = target_write_u32(target, AGRV2K_CR, idle | AGRV2K_CR_LOCK);
			return clear != ERROR_OK ? clear : lock;
		}
		alive_sleep(1);
	} while (timeval_ms() < deadline);
	return ERROR_TARGET_TIMEOUT;
}

static int agrv2k_prepare(struct target *target, uint32_t *idle)
{
	if (target->state != TARGET_HALTED)
		return ERROR_TARGET_NOT_HALTED;
	int ret = agrv2k_wait(target, 1000, false);
	uint32_t control;
	if (ret == ERROR_OK)
		ret = target_read_u32(target, AGRV2K_CR, &control);
	if (ret != ERROR_OK)
		return ret;
	*idle = control & ~AGRV2K_CR_MODES;
	if (!(control & AGRV2K_CR_LOCK))
		return ERROR_OK;
	ret = target_write_u32(target, AGRV2K_FMC + 4, 0x45670123);
	if (ret == ERROR_OK)
		ret = target_write_u32(target, AGRV2K_FMC + 4, 0xcdef89ab);
	if (ret == ERROR_OK)
		ret = target_read_u32(target, AGRV2K_CR, &control);
	if (ret == ERROR_OK && (control & AGRV2K_CR_LOCK))
		ret = ERROR_FLASH_OPERATION_FAILED;
	if (ret != ERROR_OK)
		agrv2k_lock(target, *idle);
	return ret;
}

FLASH_BANK_COMMAND_HANDLER(agrv2k_flash_bank_command)
{
	if (CMD_ARGC != 6 || strcmp(target_type_name(bank->target), "agrv2k") ||
		bank->base != AGRV2K_FLASH_BASE || !bank->size || bank->size > AGRV2K_FLASH_SIZE ||
		(bank->size % AGRV2K_SECTOR_SIZE)) {
		LOG_ERROR("agrv2k requires its isolated target, main Flash base and a sector-aligned bounded size");
		return ERROR_COMMAND_ARGUMENT_INVALID;
	}
	bank->driver_priv = calloc(1, sizeof(struct agrv2k_flash_bank));
	if (!bank->driver_priv)
		return ERROR_FAIL;
	bank->write_start_alignment = 4;
	bank->write_end_alignment = 4;
	return ERROR_OK;
}

static int agrv2k_probe(struct flash_bank *bank)
{
	struct agrv2k_flash_bank *info = bank->driver_priv;
	if (info->probed)
		return ERROR_OK;
	uint32_t id;
	int ret = target_read_u32(bank->target, AGRV2K_DEVICE_ID_REG, &id);
	if (ret != ERROR_OK)
		return ret;
	if (id != AGRV2K_DEVICE_ID) {
		LOG_ERROR("Unsupported AGRV2K DEVICE_ID=0x%08" PRIx32, id);
		return ERROR_FLASH_OPERATION_FAILED;
	}
	bank->num_sectors = bank->size / AGRV2K_SECTOR_SIZE;
	bank->sectors = alloc_block_array(0, AGRV2K_SECTOR_SIZE, bank->num_sectors);
	if (!bank->sectors)
		return ERROR_FAIL;
	info->probed = true;
	return ERROR_OK;
}

static int agrv2k_erase(struct flash_bank *bank, unsigned int first, unsigned int last)
{
	static const uint8_t loader[] = {
#include "../../../contrib/loaders/flash/agrv2k/agrv2k_erase.inc"
	};
	if (first > last || last >= bank->num_sectors)
		return ERROR_FLASH_SECTOR_INVALID;
	struct target *target = bank->target;
	uint32_t idle;
	int ret = agrv2k_prepare(target, &idle);
	if (ret != ERROR_OK)
		return ret;
	struct working_area *code = NULL;
	ret = target_alloc_working_area(target, sizeof(loader), &code);
	if (ret == ERROR_OK)
		ret = target_write_buffer(target, code->address, sizeof(loader), loader);
	if (ret == ERROR_OK) {
		struct reg_param params[5];
		const char * const names[] = {"a0", "a1", "a2", "a3", "a4"};
		const uint32_t values[] = {AGRV2K_FMC, last - first + 1,
			bank->base + first * AGRV2K_SECTOR_SIZE, idle, 50000000};
		for (unsigned int i = 0; i < ARRAY_SIZE(params); ++i) {
			init_reg_param(&params[i], names[i], 32, i <= 2 ? PARAM_IN_OUT : PARAM_OUT);
			buf_set_u32(params[i].value, 0, 32, values[i]);
		}
		ret = target_run_algorithm(target, 0, NULL, ARRAY_SIZE(params), params,
			code->address, code->address + sizeof(loader) - 4, (last - first + 2) * 1000, NULL);
		if (ret == ERROR_OK && (buf_get_u32(params[0].value, 0, 32) ||
			buf_get_u32(params[1].value, 0, 32) || buf_get_u32(params[2].value, 0, 32) !=
			bank->base + (last + 1) * AGRV2K_SECTOR_SIZE)) {
			LOG_TARGET_ERROR(target, "AGRV2K erase loader failed at 0x%08" PRIx32
				", status=0x%08" PRIx32, buf_get_u32(params[2].value, 0, 32),
				buf_get_u32(params[0].value, 0, 32));
			ret = ERROR_FLASH_OPERATION_FAILED;
		}
		for (unsigned int i = 0; i < ARRAY_SIZE(params); ++i)
			destroy_reg_param(&params[i]);
	}
	for (unsigned int sector = first; sector <= last; ++sector)
		bank->sectors[sector].is_erased = ret == ERROR_OK ? 1 : -1;
	if (target->state != TARGET_HALTED) {
		LOG_TARGET_ERROR(target, "Erase loader not halted; SRAM left intact. Reset and reconnect required.");
		if (code) {
			free(code->backup);
			code->backup = NULL;
			target_free_working_area(target, code);
		}
		return ret == ERROR_OK ? ERROR_FAIL : ret;
	}
	int cleanup = agrv2k_lock(target, idle);
	if (ret == ERROR_OK)
		ret = cleanup;
	if (code) {
		cleanup = target_free_working_area(target, code);
		if (ret == ERROR_OK)
			ret = cleanup;
	}
	return ret;
}

static int agrv2k_write_fifo(struct target *target, const uint8_t *buffer, uint32_t bytes,
		struct working_area *fifo, struct working_area *code, uint32_t code_size,
		struct reg_param *params, unsigned int num_params, uint32_t control)
{
	uint32_t address = buf_get_u32(params[4].value, 0, 32);
	int ret = target_write_u32(target, AGRV2K_SR, 0x34);
	if (ret == ERROR_OK)
		ret = target_write_u32(target, AGRV2K_CR, control);
	if (ret == ERROR_OK)
		ret = target_run_flash_async_algorithm(target, buffer, bytes / 4, 4,
			0, NULL, num_params, params, fifo->address, fifo->size,
			code->address, code->address + code_size - 4, NULL);
	/* The common FIFO service can time out before joining the loader. */
	if (target->running_alg) {
		target_write_u32(target, fifo->address, 0);
		int cleanup = target_wait_algorithm(target, 0, NULL, num_params, params,
			code->address + code_size - 4, 1000, NULL);
		if (cleanup != ERROR_OK)
			ret = cleanup;
	}
	uint32_t status = buf_get_u32(params[0].value, 0, 32);
	uint32_t next = buf_get_u32(params[4].value, 0, 32);
	if ((ret == ERROR_OK || status != AGRV2K_FMC) && (status || next != address + bytes)) {
		LOG_ERROR("AGRV2K FIFO loader stopped at 0x%08" PRIx32 ", status=0x%08" PRIx32,
			next, status);
		if (ret == ERROR_OK)
			ret = ERROR_FLASH_OPERATION_FAILED;
	}
	return ret;
}

static int agrv2k_write(struct flash_bank *bank, const uint8_t *buffer,
		uint32_t offset, uint32_t count)
{
	static const uint8_t loader[] = {
#include "../../../contrib/loaders/flash/agrv2k/agrv2k.inc"
	};
	struct target *target = bank->target;
	if (target->state != TARGET_HALTED)
		return ERROR_TARGET_NOT_HALTED;
	if ((offset & 3) || offset > bank->size || count > bank->size - offset ||
		((count + 3) & ~3U) > bank->size - offset)
		return ERROR_FLASH_DST_OUT_OF_BANK;
	if (!count)
		return ERROR_OK;
	uint32_t bytes = (count + 3) & ~3U;
	uint8_t *padded = NULL;
	if (bytes != count) {
		padded = malloc(bytes);
		if (!padded)
			return ERROR_FAIL;
		memcpy(padded, buffer, count);
		memset(padded + count, 0xff, bytes - count);
		buffer = padded;
	}
	struct working_area *code = NULL, *fifo = NULL;
	int ret = target_alloc_working_area(target, sizeof(loader), &code);
	if (ret == ERROR_OK)
		ret = target_write_buffer(target, code->address, sizeof(loader), loader);
	if (ret == ERROR_OK) {
		uint32_t available = MIN(target_get_working_area_avail(target), AGRV2K_WRITE_WORK_AREA - sizeof(loader));
		ret = ERROR_TARGET_RESOURCE_NOT_AVAILABLE;
		for (unsigned int size = available > 8 ? MIN(MAX(256U, bytes + 4), available - 8) & ~3U : 0;
			size >= 256; size = (size / 2) & ~3U) {
			ret = target_alloc_working_area_try(target, size + 8, &fifo);
			if (ret == ERROR_OK)
				break;
		}
	}
	if (ret != ERROR_OK)
		goto release;
	uint32_t idle;
	ret = agrv2k_prepare(target, &idle);
	if (ret != ERROR_OK)
		goto release;
	struct reg_param params[7];
	const char * const names[] = {"a0", "a1", "a2", "a3", "a4", "a5", "a6"};
	const uint32_t values[] = {AGRV2K_FMC, bytes / 4, fifo->address,
		fifo->address + fifo->size, bank->base + offset, 1000000, idle | AGRV2K_FAST_STOP};
	for (unsigned int i = 0; i < ARRAY_SIZE(params); ++i) {
		init_reg_param(&params[i], names[i], 32, i == 0 || i == 4 ? PARAM_IN_OUT : PARAM_OUT);
		buf_set_u32(params[i].value, 0, 32, values[i]);
	}
	LOG_INFO("AGRV2K SRAM FIFO loader: %" PRIu32 " bytes, %" PRIu32
		" byte buffer at 0x%08" PRIx32, count, fifo->size - 12, (uint32_t)fifo->address);
	ret = agrv2k_write_fifo(target, buffer, bytes, fifo, code, sizeof(loader), params,
		ARRAY_SIZE(params), idle | AGRV2K_FAST_PROGRAM);
	for (unsigned int i = 0; i < ARRAY_SIZE(params); ++i)
		destroy_reg_param(&params[i]);
	if (target->state != TARGET_HALTED) {
		LOG_TARGET_ERROR(target, "Loader not halted; SRAM left intact. Reset and reconnect required.");
		/* Do not restore code beneath a running hart. Drop the host backups
		 * without writing SRAM or keeping allocator pointers to this frame. */
		free(fifo->backup);
		fifo->backup = NULL;
		free(code->backup);
		code->backup = NULL;
		if (ret == ERROR_OK)
			ret = ERROR_TARGET_NOT_HALTED;
		goto release;
	}
	/* A transport failure may stop the hart before its closing instruction.
	 * FastStop commits the partial page, then lock waits for the bus to idle. */
	if (ret != ERROR_OK)
		target_write_u32(target, AGRV2K_CR, idle | AGRV2K_FAST_STOP);
	int cleanup = agrv2k_lock(target, idle);
	if (ret == ERROR_OK)
		ret = cleanup;
release:
	if (fifo) {
		int result = target_free_working_area(target, fifo);
		if (ret == ERROR_OK)
			ret = result;
	}
	if (code) {
		int result = target_free_working_area(target, code);
		if (ret == ERROR_OK)
			ret = result;
	}
	free(padded);
	return ret;
}

struct agrv2k_release_record {
	const uint8_t *data;
	uint32_t length;
};

struct agrv2k_release {
	struct agrv2k_release_record mcu;
	struct agrv2k_release_record cpld;
	struct agrv2k_release_record options;
};

/* AGM record headers use the reflected CRC-32; OpenOCD image CRCs differ. */
static uint32_t agrv2k_header_crc(const uint8_t *data)
{
	uint32_t crc = UINT32_MAX;
	for (size_t i = 0; i < AGRV2K_RECORD_HEADER - 4; ++i) {
		crc ^= data[i];
		for (unsigned int bit = 0; bit < 8; ++bit)
			crc = (crc >> 1) ^ ((crc & 1) ? UINT32_C(0xedb88320) : 0);
	}
	return ~crc;
}

static bool agrv2k_option_pair(const uint8_t *options, unsigned int offset, uint32_t address)
{
	return le_to_h_u32(options + offset) == address && le_to_h_u32(options + offset + 4) == ~address;
}

static bool agrv2k_option_pair_erased(const uint8_t *options, unsigned int offset)
{
	return le_to_h_u32(options + offset) == UINT32_MAX && le_to_h_u32(options + offset + 4) == UINT32_MAX;
}

static int agrv2k_decode_release(const uint8_t *bytes, size_t length, struct agrv2k_release *release)
{
	for (size_t offset = 0; offset < length;) {
		const uint8_t *header = bytes + offset;
		if (length - offset < AGRV2K_RECORD_HEADER || le_to_h_u32(header) != AGRV2K_DEVICE_ID ||
			le_to_h_u32(header + AGRV2K_RECORD_HEADER - 4) != agrv2k_header_crc(header)) {
			LOG_ERROR("Invalid AGRV2K release header at offset 0x%zx", offset);
			return ERROR_IMAGE_FORMAT_ERROR;
		}
		uint32_t size = le_to_h_u32(header + 4);
		uint32_t address = le_to_h_u32(header + 8);
		offset += AGRV2K_RECORD_HEADER;
		struct agrv2k_release_record *record;
		if (address == AGRV2K_FLASH_BASE && size <= AGRV2K_STORAGE_OFFSET)
			record = &release->mcu;
		else if (address == AGRV2K_FLASH_BASE + AGRV2K_CPLD_OFFSET &&
			size <= AGRV2K_FLASH_SIZE - AGRV2K_CPLD_OFFSET)
			record = &release->cpld;
		else if (address == AGRV2K_OPTION_BASE && size == AGRV2K_OPTION_SIZE)
			record = &release->options;
		else {
			LOG_ERROR("AGRV2K release record outside the Leego layout: 0x%08" PRIx32 "+0x%" PRIx32,
				address, size);
			return ERROR_IMAGE_FORMAT_ERROR;
		}
		if (!size || size > length - offset || record->data) {
			LOG_ERROR("Empty, truncated or duplicate record at 0x%08" PRIx32, address);
			return ERROR_IMAGE_FORMAT_ERROR;
		}
		*record = (struct agrv2k_release_record){ .data = bytes + offset, .length = size };
		offset += size;
	}
	const uint8_t *options = release->options.data;
	if (!release->mcu.data || !release->cpld.data || !options) {
		LOG_ERROR("AGRV2K factory release requires MCU, CPLD startup and 128 option bytes");
		return ERROR_IMAGE_FORMAT_ERROR;
	}
	uint32_t cpld = AGRV2K_FLASH_BASE + AGRV2K_CPLD_OFFSET;
	uint32_t compressed = le_to_h_u32(options + 0x38);
	bool direct = agrv2k_option_pair(options, 0x30, cpld) &&
		agrv2k_option_pair_erased(options, 0x38) && agrv2k_option_pair_erased(options, 0x40);
	bool unpack = agrv2k_option_pair_erased(options, 0x30) &&
		agrv2k_option_pair(options, 0x40, cpld) && agrv2k_option_pair(options, 0x38, compressed) &&
		!(compressed & 3) && compressed > cpld && compressed < cpld + release->cpld.length;
	if (le_to_h_u16(options) != AGRV2K_RDP_OPEN || (!direct && !unpack)) {
		LOG_ERROR("AGRV2K release has invalid RDP or CPLD startup options");
		return ERROR_IMAGE_FORMAT_ERROR;
	}
	return ERROR_OK;
}

static int agrv2k_target_ready(struct target *target, uint32_t *obr, uint32_t *wrpr)
{
	int ret = target_wait_state(target, TARGET_HALTED, 1000);
	uint32_t id, boot_mode;
	if (ret == ERROR_OK)
		ret = target_read_u32(target, AGRV2K_DEVICE_ID_REG, &id);
	if (ret == ERROR_OK)
		ret = target_read_u32(target, AGRV2K_BOOT_MODE, &boot_mode);
	if (ret != ERROR_OK)
		return ret;
	if (id != AGRV2K_DEVICE_ID || (boot_mode & 1)) {
		LOG_TARGET_ERROR(target, "AGRV2K factory release requires DEVICE_ID 0x%08" PRIx32
			" and Flash boot; got id=0x%08" PRIx32 ", BOOT_MODE=0x%08" PRIx32,
			AGRV2K_DEVICE_ID, id, boot_mode);
		return ERROR_FLASH_OPERATION_FAILED;
	}
	ret = target_read_u32(target, AGRV2K_OBR, obr);
	if (ret == ERROR_OK)
		ret = target_read_u32(target, AGRV2K_WRPR, wrpr);
	return ret;
}

static int agrv2k_check_locked(struct target *target)
{
	uint32_t control;
	int ret = target_read_u32(target, AGRV2K_CR, &control);
	if (ret == ERROR_OK && (control & AGRV2K_CR_MODES) != AGRV2K_CR_LOCK) {
		LOG_TARGET_ERROR(target, "AGRV2K Flash did not return to locked idle (CR=0x%08" PRIx32 ")", control);
		ret = ERROR_FLASH_OPERATION_FAILED;
	}
	return ret;
}

static int agrv2k_read_options(struct target *target, uint8_t *options)
{
	return target_read_memory(target, AGRV2K_OPTION_BASE, 4, AGRV2K_OPTION_SIZE / 4, options);
}

static int agrv2k_verify_options(struct target *target, const uint8_t *desired)
{
	uint8_t actual[AGRV2K_OPTION_SIZE];
	int ret = agrv2k_read_options(target, actual);
	if (ret == ERROR_OK && memcmp(actual, desired, sizeof(actual))) {
		LOG_TARGET_ERROR(target, "AGRV2K option byte readback differs from the requested settings");
		ret = ERROR_FLASH_OPERATION_FAILED;
	}
	return ret;
}

static int agrv2k_program_options(struct target *target, uint8_t *current,
		const uint8_t *desired, bool erase)
{
	uint32_t idle;
	int ret = agrv2k_prepare(target, &idle);
	if (ret != ERROR_OK)
		return ret;
	ret = target_write_u32(target, AGRV2K_FMC + 8, 0x45670123);
	if (ret == ERROR_OK)
		ret = target_write_u32(target, AGRV2K_FMC + 8, 0xcdef89ab);
	uint32_t control;
	if (ret == ERROR_OK)
		ret = target_read_u32(target, AGRV2K_CR, &control);
	if (ret == ERROR_OK && (control & (AGRV2K_CR_LOCK | AGRV2K_CR_OPTWRE)) != AGRV2K_CR_OPTWRE) {
		LOG_TARGET_ERROR(target, "AGRV2K option unlock failed");
		ret = ERROR_FLASH_OPERATION_FAILED;
	}
	uint32_t opt = idle | AGRV2K_CR_OPTWRE;
	if (erase && ret == ERROR_OK) {
		ret = target_write_u32(target, AGRV2K_SR, AGRV2K_SR_CLEAR);
		if (ret == ERROR_OK)
			ret = target_write_u32(target, AGRV2K_CR, opt | AGRV2K_CR_OPT_ERASE);
		if (ret == ERROR_OK)
			ret = target_write_u32(target, AGRV2K_CR, opt | AGRV2K_CR_OPT_ERASE | AGRV2K_CR_START);
		if (ret == ERROR_OK)
			ret = agrv2k_wait(target, AGRV2K_OPTION_TIMEOUT, true);
		if (ret == ERROR_OK)
			ret = agrv2k_read_options(target, current);
	}
	if (ret == ERROR_OK)
		ret = target_write_u32(target, AGRV2K_CR, opt | AGRV2K_CR_OPT_PROGRAM);
	/* RDP is programmed first. Restoring 0x5aa5 can mass erase main Flash. */
	for (unsigned int i = 0; i < AGRV2K_OPTION_SIZE && ret == ERROR_OK; i += 2) {
		uint16_t value = le_to_h_u16(desired + i);
		uint16_t old = le_to_h_u16(current + i);
		if (old == value)
			continue;
		if (old != UINT16_MAX) {
			LOG_TARGET_ERROR(target, "AGRV2K option erase did not clear offset 0x%02x", i);
			ret = ERROR_FLASH_OPERATION_FAILED;
			break;
		}
		ret = target_write_u32(target, AGRV2K_SR, AGRV2K_SR_CLEAR);
		if (ret == ERROR_OK)
			ret = target_write_u16(target, AGRV2K_OPTION_BASE + i, value);
		if (ret == ERROR_OK)
			ret = agrv2k_wait(target, AGRV2K_OPTION_TIMEOUT, true);
		if (i == 0 && ret == ERROR_OK)
			ret = agrv2k_read_options(target, current);
	}
	int cleanup = agrv2k_lock(target, idle);
	if (ret == ERROR_OK)
		ret = cleanup;
	return ret == ERROR_OK ? agrv2k_check_locked(target) : ret;
}

static int agrv2k_load_release(const char *path, uint8_t **bytes, size_t *size)
{
	struct fileio *file;
	int ret = fileio_open(&file, path, FILEIO_READ, FILEIO_BINARY);
	if (ret != ERROR_OK)
		return ret;
	ret = fileio_size(file, size);
	if (ret == ERROR_OK && (!*size || *size > AGRV2K_FLASH_SIZE + AGRV2K_OPTION_SIZE + 3 * AGRV2K_RECORD_HEADER))
		ret = ERROR_IMAGE_FORMAT_ERROR;
	if (ret == ERROR_OK) {
		*bytes = malloc(*size);
		if (!*bytes)
			ret = ERROR_FAIL;
	}
	if (ret == ERROR_OK) {
		size_t count;
		ret = fileio_read(file, *size, *bytes, &count);
		if (ret == ERROR_OK && count != *size)
			ret = ERROR_FILEIO_OPERATION_FAILED;
	}
	int close = fileio_close(file);
	return ret == ERROR_OK ? close : ret;
}

static uint32_t agrv2k_rotr32(uint32_t value, unsigned int bits)
{
	return (value >> bits) | (value << (32 - bits));
}

/* SHA-256 (FIPS 180-4), kept local so factory programming needs no external
 * checksum program or crypto library in a portable OpenOCD package. */
static void agrv2k_sha256_block(uint32_t *hash, const uint8_t *block)
{
	static const uint32_t constants[64] = {
		0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
		0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
		0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
		0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
		0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
		0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
		0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
		0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
	};
	uint32_t words[64];
	for (unsigned int i = 0; i < 16; ++i)
		words[i] = be_to_h_u32(block + 4 * i);
	for (unsigned int i = 16; i < ARRAY_SIZE(words); ++i) {
		uint32_t x = words[i - 15];
		uint32_t y = words[i - 2];
		uint32_t sigma0 = agrv2k_rotr32(x, 7) ^ agrv2k_rotr32(x, 18) ^ (x >> 3);
		uint32_t sigma1 = agrv2k_rotr32(y, 17) ^ agrv2k_rotr32(y, 19) ^ (y >> 10);
		words[i] = words[i - 16] + sigma0 + words[i - 7] + sigma1;
	}
	uint32_t a = hash[0], b = hash[1], c = hash[2], d = hash[3];
	uint32_t e = hash[4], f = hash[5], g = hash[6], h = hash[7];
	for (unsigned int i = 0; i < ARRAY_SIZE(words); ++i) {
		uint32_t sigma1 = agrv2k_rotr32(e, 6) ^ agrv2k_rotr32(e, 11) ^ agrv2k_rotr32(e, 25);
		uint32_t choice = (e & f) ^ (~e & g);
		uint32_t first = h + sigma1 + choice + constants[i] + words[i];
		uint32_t sigma0 = agrv2k_rotr32(a, 2) ^ agrv2k_rotr32(a, 13) ^ agrv2k_rotr32(a, 22);
		uint32_t majority = (a & b) ^ (a & c) ^ (b & c);
		h = g;
		g = f;
		f = e;
		e = d + first;
		d = c;
		c = b;
		b = a;
		a = first + sigma0 + majority;
	}
	const uint32_t work[] = { a, b, c, d, e, f, g, h };
	for (unsigned int i = 0; i < ARRAY_SIZE(work); ++i)
		hash[i] += work[i];
}

static int agrv2k_release_digest(const uint8_t *bytes, size_t size, const char *expected)
{
	uint32_t hash[] = {
		0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19,
	};
	size_t offset;
	for (offset = 0; size - offset >= 64; offset += 64)
		agrv2k_sha256_block(hash, bytes + offset);
	uint8_t final[128] = { 0 };
	size_t remaining = size - offset;
	memcpy(final, bytes + offset, remaining);
	final[remaining] = 0x80;
	size_t padded = remaining < 56 ? 64 : 128;
	/* A release is bounded to about 1 MiB; the high length word is zero. */
	h_u32_to_be(final + padded - 4, size * 8);
	for (offset = 0; offset < padded; offset += 64)
		agrv2k_sha256_block(hash, final + offset);
	char digest[65];
	for (unsigned int i = 0; i < ARRAY_SIZE(hash); ++i)
		snprintf(digest + i * 8, 9, "%08" PRIx32, hash[i]);
	if (expected && strcasecmp(digest, expected)) {
		LOG_ERROR("AGRV2K release SHA-256 does not match (got %s)", digest);
		return ERROR_IMAGE_FORMAT_ERROR;
	}
	LOG_INFO("AGRV2K release SHA-256: %s%s", digest, expected ? " (matched)" : "");
	return ERROR_OK;
}

static int agrv2k_factory_program(struct command_context *context, struct flash_bank *bank,
		const struct agrv2k_release *release)
{
	struct target *target = bank->target;
	int ret = agrv2k_probe(bank);
	if (ret == ERROR_OK)
		ret = command_run_line(context, "reset halt");
	uint32_t obr, wrpr;
	if (ret == ERROR_OK)
		ret = agrv2k_target_ready(target, &obr, &wrpr);
	if (ret != ERROR_OK)
		return ret;
	LOG_INFO("AGRV2K initial protection OBR=0x%08" PRIx32 ", WRPR=0x%08" PRIx32, obr, wrpr);
	uint8_t current[AGRV2K_OPTION_SIZE], desired[AGRV2K_OPTION_SIZE];
	ret = agrv2k_read_options(target, current);
	if (ret != ERROR_OK)
		return ret;
	memcpy(desired, release->options.data, sizeof(desired));
	/* Preserve oscillator configuration and calibration where the release leaves them unspecified. */
	for (unsigned int i = 0x20; i <= 0x22; i += 2) {
		if (le_to_h_u16(desired + i) == UINT16_MAX)
			memcpy(desired + i, current + i, 2);
	}
	bool erase = wrpr != UINT32_MAX || ((obr & AGRV2K_OBR_RDPRT) && le_to_h_u16(current) == AGRV2K_RDP_OPEN);
	/* An already programmed option halfword must be erased before a change. */
	for (unsigned int i = 0; i < sizeof(desired) && !erase; i += 2) {
		uint16_t old = le_to_h_u16(current + i);
		erase = old != UINT16_MAX && old != le_to_h_u16(desired + i);
	}
	if (erase || memcmp(current, desired, sizeof(desired))) {
		LOG_INFO("AGRV2K %s option bytes", erase ? "erasing and programming" : "programming");
		ret = agrv2k_program_options(target, current, desired, erase);
		if (ret == ERROR_OK)
			ret = command_run_line(context, "reset halt");
		if (ret == ERROR_OK)
			ret = agrv2k_target_ready(target, &obr, &wrpr);
		if (ret != ERROR_OK)
			return ret;
	} else {
		LOG_INFO("AGRV2K option bytes already match");
	}
	if ((obr & AGRV2K_OBR_RDPRT) || wrpr != UINT32_MAX) {
		LOG_TARGET_ERROR(target, "AGRV2K protection remains active: OBR=0x%08" PRIx32
			", WRPR=0x%08" PRIx32, obr, wrpr);
		return ERROR_FLASH_OPERATION_FAILED;
	}
	ret = agrv2k_verify_options(target, desired);
	if (ret != ERROR_OK)
		return ret;
	LOG_INFO("AGRV2K protection clear; erasing all 1 MiB of main Flash, including storage");
	ret = agrv2k_erase(bank, 0, bank->num_sectors - 1);
	if (ret == ERROR_OK)
		ret = agrv2k_write(bank, release->cpld.data, AGRV2K_CPLD_OFFSET, release->cpld.length);
	if (ret == ERROR_OK)
		ret = agrv2k_write(bank, release->mcu.data, 0, release->mcu.length);
	if (ret == ERROR_OK)
		ret = flash_driver_verify(bank, release->cpld.data, AGRV2K_CPLD_OFFSET, release->cpld.length);
	if (ret == ERROR_OK)
		ret = flash_driver_verify(bank, release->mcu.data, 0, release->mcu.length);
	uint8_t erased_storage[AGRV2K_CPLD_OFFSET - AGRV2K_STORAGE_OFFSET];
	memset(erased_storage, 0xff, sizeof(erased_storage));
	if (ret == ERROR_OK)
		ret = flash_driver_verify(bank, erased_storage, AGRV2K_STORAGE_OFFSET, sizeof(erased_storage));
	if (ret == ERROR_OK)
		ret = agrv2k_verify_options(target, desired);
	if (ret == ERROR_OK)
		ret = agrv2k_check_locked(target);
	if (ret != ERROR_OK)
		return ret;
	LOG_INFO("AGRV2K MCU, CPLD, options and blank storage verified");
	ret = command_run_line(context, "reset run");
	if (ret == ERROR_OK)
		LOG_INFO("AGRV2K reset issued; confirm startup using the firmware's health check");
	return ret;
}

COMMAND_HANDLER(agrv2k_handle_factory_program)
{
	if (CMD_ARGC < 2 || CMD_ARGC > 3)
		return ERROR_COMMAND_SYNTAX_ERROR;
	struct flash_bank *bank = get_flash_bank_by_name_noprobe(CMD_ARGV[0]);
	if (!bank || bank->driver != &agrv2k_flash || bank->size != AGRV2K_FLASH_SIZE) {
		LOG_ERROR("Factory programming requires an AGRV2K bank with AGRV2K_FLASH_WRITABLE_SIZE set to 0x100000");
		return ERROR_FLASH_BANK_INVALID;
	}
	uint8_t *bytes = NULL;
	size_t size;
	int ret = agrv2k_load_release(CMD_ARGV[1], &bytes, &size);
	struct agrv2k_release release = { 0 };
	if (ret == ERROR_OK)
		ret = agrv2k_decode_release(bytes, size, &release);
	if (ret == ERROR_OK)
		ret = agrv2k_release_digest(bytes, size, CMD_ARGC == 3 ? CMD_ARGV[2] : NULL);
	if (ret == ERROR_OK)
		ret = agrv2k_factory_program(CMD_CTX, bank, &release);
	free(bytes);
	return ret;
}

static const struct command_registration agrv2k_flash_exec_commands[] = {
	{
		.name = "factory_program",
		.handler = agrv2k_handle_factory_program,
		.mode = COMMAND_EXEC,
		.usage = "bank_name release.bin [expected_sha256]",
		.help = "Erase all Leego AGRV2K main Flash, apply release options, program, verify and reset.",
	},
	COMMAND_REGISTRATION_DONE
};

static const struct command_registration agrv2k_flash_commands[] = {
	{
		.name = "agrv2k",
		.mode = COMMAND_ANY,
		.help = "AGRV2K Flash commands",
		.usage = "",
		.chain = agrv2k_flash_exec_commands,
	},
	COMMAND_REGISTRATION_DONE
};

const struct flash_driver agrv2k_flash = {
	.name = "agrv2k",
	.commands = agrv2k_flash_commands,
	.flash_bank_command = agrv2k_flash_bank_command,
	.erase = agrv2k_erase,
	.write = agrv2k_write,
	.read = default_flash_read,
	.probe = agrv2k_probe,
	.auto_probe = agrv2k_probe,
	.erase_check = default_flash_blank_check,
	.free_driver_priv = default_flash_free_driver_priv,
};
