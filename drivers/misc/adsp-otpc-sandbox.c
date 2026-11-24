// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Emulated parts whose OTP is programmed through an OTP library, for the
 * ADSP OTP driver tests (test/dm/adsp_otp_otpc.c):
 * the ADSP-SC594 family, the ADSP-SC598 family and the ADSP-SC84x.
 *
 * On sandbox, adsp-otp-otpc.c reads the registers and the OTP of a part
 * through the sandbox_adsp_otpc_*() functions in this file. The OTP library
 * that a buffer carries is also emulated here:
 * sandbox_adsp_otp_lib_init() is its init() function.
 *
 * An emulated part consists of its OTP area, the registers of its OTP
 * controller (OTPC) that the driver reads, and the state of its lock. A
 * 16-bit unit of the OTP can only be programmed once, and a programmed
 * lock takes effect at a reset. Faults can be injected (asm/test.h).
 *
 * The emulated library only has the format of a library: a header that
 * passes the checks of the driver, and no code (sandbox_adsp_otpc_library()).
 * Its behaviour is invented and only follows the interface in
 * include/adsp_otp_lib.h. It does not reflect how a real part is
 * programmed, how its counter is encoded or how it is locked.
 *
 * Copyright 2026 Analog Devices Inc.
 */

#include <adsp_otp.h>
#include <dm.h>
#include <mapmem.h>
#include <asm/test.h>
#include <asm/unaligned.h>
#include <linux/bitops.h>
#include <linux/kernel.h>
#include <linux/string.h>

#include "adsp-otp-otpc.h"

#define REGS_SIZE		0x100
/* Larger than the OTP area of any part */
#define OTP_SIZE		0x400

#define OTPC_CTL		0x00
#define CTL_READMODE		BIT(0)
#define OTPC_STAT		0x04
#define STAT_ADDRERR		BIT(13)
#define OTPC_SECU_STATE		0x2c
#define SECU_LOCKED		1

/* The version of the emulated library, and the filler in place of its code */
#define LIB_VERSION		ADSP_OTP_LIB_VERSION(1, 2, 3)
/* The build information of the emulated library, a multiple of 4 bytes */
#define LIB_INFO		"git=sandbox\n"
#define LIB_INFO_SIZE		(sizeof(LIB_INFO) - 1)
static_assert(!(LIB_INFO_SIZE % sizeof(u32)));
#define LIB_FILLER		0xea

/* The buffer SoC id of each emulated part */
static const u32 otpc_soc_ids[SANDBOX_ADSP_OTPC_PARTS] = {
	[SANDBOX_ADSP_OTPC_SC84X] = ADSP_OTP_SC84X_ID,
	[SANDBOX_ADSP_OTPC_SC594] = ADSP_OTP_SC594_ID,
	[SANDBOX_ADSP_OTPC_SC598] = ADSP_OTP_SC598_ID,
};

/**
 * struct otpc_state - the state of one emulated part
 * @otp: the OTP area; byte n is at OTP offset n
 * @count: the value of the counter
 * @lock_programmed: the lock has been programmed
 * @locked: the part is locked
 * @stat: the value of OTPC_STAT
 * @fault: the injected fault
 * @fault_offset: the offset that the fault applies to
 * @units: number of units that have been programmed
 */
static struct otpc_state {
	u8 otp[OTP_SIZE];
	u32 count;
	bool lock_programmed;
	bool locked;
	u32 stat;
	enum sandbox_adsp_otpc_fault fault;
	unsigned int fault_offset;
	unsigned int units;
} otpc_states[SANDBOX_ADSP_OTPC_PARTS];

static bool otpc_non_secure;

/* Whether @fault is injected at @offset; a fault only occurs once */
static bool take_fault(struct otpc_state *state,
		       enum sandbox_adsp_otpc_fault fault, unsigned int offset)
{
	if (state->fault != fault || state->fault_offset != offset)
		return false;
	state->fault = SANDBOX_ADSP_OTPC_OK;

	return true;
}

/* The registers and the OTP that the driver reads itself */

u32 sandbox_adsp_otpc_read(phys_addr_t addr)
{
	unsigned int i;

	for (i = 0; i < SANDBOX_ADSP_OTPC_PARTS; i++) {
		struct otpc_state *state = &otpc_states[i];

		switch (addr - SANDBOX_ADSP_OTPC_REGS(i)) {
		case OTPC_CTL:
			return state->fault == SANDBOX_ADSP_OTPC_NOT_READ_MODE ?
			       0 : CTL_READMODE;
		case OTPC_STAT:
			return state->stat;
		case OTPC_SECU_STATE:
			return state->locked ? SECU_LOCKED : 0;
		}
	}

	return 0;
}

u32 sandbox_adsp_otpc_read_otp(phys_addr_t regs_addr, unsigned int offset)
{
	struct otpc_state *state;
	unsigned int part = (regs_addr - SANDBOX_ADSP_OTPC_REGS(0)) /
			    (SANDBOX_ADSP_OTPC_REGS(1) -
			     SANDBOX_ADSP_OTPC_REGS(0));

	if (part >= SANDBOX_ADSP_OTPC_PARTS || offset > OTP_SIZE - sizeof(u32))
		return 0;
	state = &otpc_states[part];

	if (take_fault(state, SANDBOX_ADSP_OTPC_READ_ERROR, offset)) {
		state->stat |= STAT_ADDRERR;
		return 0;
	}

	return get_unaligned_le32(state->otp + offset);
}

bool sandbox_adsp_otpc_secure(void)
{
	return !otpc_non_secure;
}

/* The OTP library (include/adsp_otp_lib.h) */

/* The part that a library operates: the one whose registers it was given */
static struct otpc_state *lib_state(const struct adsp_otp_lib_ctx *ctx)
{
	unsigned int i;

	for (i = 0; i < SANDBOX_ADSP_OTPC_PARTS; i++)
		if (ctx->otpc == map_sysmem(SANDBOX_ADSP_OTPC_REGS(i), 0))
			return &otpc_states[i];

	return NULL;
}

static int lib_failure(struct adsp_otp_lib_ctx *ctx, int result,
		       unsigned int offset)
{
	ctx->failure.offset = offset;
	ctx->failure.otpc_stat = STAT_ADDRERR;
	ctx->failure.pmc_stat = 0;

	return result;
}

/* Return the injected OTPC fault for programming at @offset, or 0 if none */
static int lib_program_fault(struct adsp_otp_lib_ctx *ctx,
			     struct otpc_state *state, unsigned int offset)
{
	if (state->fault == SANDBOX_ADSP_OTPC_PMC_BUSY) {
		state->fault = SANDBOX_ADSP_OTPC_OK;
		return lib_failure(ctx, ADSP_OTP_LIB_ERR_BUSY, offset);
	}
	if (take_fault(state, SANDBOX_ADSP_OTPC_PMC_FAIL, offset))
		return lib_failure(ctx, ADSP_OTP_LIB_ERR_IO, offset);
	if (take_fault(state, SANDBOX_ADSP_OTPC_PMC_HANG, offset)) {
		/* A real library polls the caller's time while it waits */
		ctx->time_ms();
		return lib_failure(ctx, ADSP_OTP_LIB_ERR_TIMEOUT, offset);
	}

	return ADSP_OTP_LIB_OK;
}

static int lib_read(struct adsp_otp_lib_ctx *ctx, u32 offset, u32 *data,
		    u32 words)
{
	struct otpc_state *state = lib_state(ctx);
	unsigned int i;

	if (offset % sizeof(u32) || words > OTP_SIZE / sizeof(u32) ||
	    offset > OTP_SIZE - words * sizeof(u32))
		return ADSP_OTP_LIB_ERR_RANGE;

	for (i = 0; i < words; i++) {
		unsigned int pos = offset + i * sizeof(u32);

		if (take_fault(state, SANDBOX_ADSP_OTPC_READ_ERROR, pos))
			return lib_failure(ctx, ADSP_OTP_LIB_ERR_IO, pos);
		data[i] = get_unaligned_le32(state->otp + pos);
	}

	return ADSP_OTP_LIB_OK;
}

static int lib_program(struct adsp_otp_lib_ctx *ctx, u32 offset,
		       const u32 *data, u32 words)
{
	struct otpc_state *state = lib_state(ctx);
	unsigned int i;
	int ret;

	if (offset % sizeof(u32) || words > OTP_SIZE / sizeof(u32) ||
	    offset > OTP_SIZE - words * sizeof(u32))
		return ADSP_OTP_LIB_ERR_RANGE;

	if (ctx->idle)
		ctx->idle();

	for (i = 0; i < 2 * words; i++) {
		unsigned int pos = offset + i * sizeof(u16);
		u16 val = data[i / 2] >> (i % 2 * 16);

		if (!val)
			continue;

		ret = lib_program_fault(ctx, state, pos);
		if (ret)
			return ret;
		/* A unit can only be programmed once */
		if (get_unaligned_le16(state->otp + pos))
			return lib_failure(ctx, ADSP_OTP_LIB_ERR_IO, pos);

		state->units++;
		if (!take_fault(state, SANDBOX_ADSP_OTPC_LEAKY, pos))
			put_unaligned_le16(val, state->otp + pos);
	}

	return ADSP_OTP_LIB_OK;
}

static int lib_counter_read(struct adsp_otp_lib_ctx *ctx, u32 *count)
{
	struct otpc_state *state = lib_state(ctx);

	if (take_fault(state, SANDBOX_ADSP_OTPC_READ_ERROR,
		       SANDBOX_ADSP_OTPC_AT_COUNTER))
		return lib_failure(ctx, ADSP_OTP_LIB_ERR_IO, 0);
	*count = state->count;

	return ADSP_OTP_LIB_OK;
}

static int lib_counter_program(struct adsp_otp_lib_ctx *ctx, u32 count)
{
	struct otpc_state *state = lib_state(ctx);
	int ret;

	if (count < state->count || count > SANDBOX_ADSP_OTPC_COUNTER_MAX)
		return ADSP_OTP_LIB_ERR_RANGE;

	ret = lib_program_fault(ctx, state, SANDBOX_ADSP_OTPC_AT_COUNTER);
	if (ret)
		return ret;

	state->units += count - state->count;
	if (!take_fault(state, SANDBOX_ADSP_OTPC_LEAKY,
			SANDBOX_ADSP_OTPC_AT_COUNTER))
		state->count = count;

	return ADSP_OTP_LIB_OK;
}

static int lib_lock(struct adsp_otp_lib_ctx *ctx)
{
	struct otpc_state *state = lib_state(ctx);
	int ret;

	ret = lib_program_fault(ctx, state, SANDBOX_ADSP_OTPC_AT_LOCK);
	if (ret)
		return ret;
	if (state->lock_programmed)
		return lib_failure(ctx, ADSP_OTP_LIB_ERR_IO, 0);

	state->units++;
	if (!take_fault(state, SANDBOX_ADSP_OTPC_LEAKY,
			SANDBOX_ADSP_OTPC_AT_LOCK))
		state->lock_programmed = true;

	return ADSP_OTP_LIB_OK;
}

static int lib_lock_state(struct adsp_otp_lib_ctx *ctx, u32 *lock_state)
{
	struct otpc_state *state = lib_state(ctx);

	if (take_fault(state, SANDBOX_ADSP_OTPC_READ_ERROR,
		       SANDBOX_ADSP_OTPC_AT_LOCK))
		return lib_failure(ctx, ADSP_OTP_LIB_ERR_IO, 0);

	if (state->locked)
		*lock_state = ADSP_OTP_LIB_LOCKED;
	else if (state->lock_programmed)
		*lock_state = ADSP_OTP_LIB_LOCK_PENDING;
	else
		*lock_state = ADSP_OTP_LIB_OPEN;

	return ADSP_OTP_LIB_OK;
}

int sandbox_adsp_otp_lib_init(struct adsp_otp_lib_ctx *ctx,
			      struct adsp_otp_lib_ops *ops,
			      struct adsp_otp_lib_info *info)
{
	struct otpc_state *state;

	if (!ctx || !ops || !info)
		return ADSP_OTP_LIB_ERR_INVAL;
	if (ctx->abi_major != ADSP_OTP_LIB_ABI_MAJOR)
		return ADSP_OTP_LIB_ERR_ABI;
	state = lib_state(ctx);
	if (!state || !ctx->otp || !ctx->time_ms)
		return ADSP_OTP_LIB_ERR_INVAL;
	if (state->fault == SANDBOX_ADSP_OTPC_LIB_REFUSES) {
		state->fault = SANDBOX_ADSP_OTPC_OK;
		return ADSP_OTP_LIB_ERR_ABI;
	}

	ops->read = lib_read;
	ops->program = lib_program;
	ops->counter_read = lib_counter_read;
	ops->counter_program = lib_counter_program;
	ops->lock = lib_lock;
	if (state->fault == SANDBOX_ADSP_OTPC_LIB_INCOMPLETE)
		state->fault = SANDBOX_ADSP_OTPC_OK;
	else
		ops->lock_state = lib_lock_state;

	info->counter_max = SANDBOX_ADSP_OTPC_COUNTER_MAX;

	return ADSP_OTP_LIB_OK;
}

/* Functions for the tests (asm/test.h) */

unsigned int sandbox_adsp_otpc_library(enum sandbox_adsp_otpc_part part,
				       void *lib)
{
	struct adsp_otp_lib_header hdr = {
		.magic = cpu_to_le32(ADSP_OTP_LIB_MAGIC),
		.abi_major = cpu_to_le16(ADSP_OTP_LIB_ABI_MAJOR),
		.abi_minor = cpu_to_le16(ADSP_OTP_LIB_ABI_MINOR),
		.soc_id = cpu_to_le32(otpc_soc_ids[part]),
		.arch = cpu_to_le32(SANDBOX_ADSP_OTP_LIB_ARCH),
		.version = cpu_to_le32(LIB_VERSION),
		.size = cpu_to_le32(SANDBOX_ADSP_OTPC_LIB_SIZE),
		.info_offset = cpu_to_le32(SANDBOX_ADSP_OTPC_LIB_SIZE -
					   LIB_INFO_SIZE),
	};

	memset(lib, LIB_FILLER, SANDBOX_ADSP_OTPC_LIB_SIZE);
	memcpy(lib, &hdr, sizeof(hdr));
	memcpy(lib + SANDBOX_ADSP_OTPC_LIB_SIZE - LIB_INFO_SIZE, LIB_INFO,
	       LIB_INFO_SIZE);

	return SANDBOX_ADSP_OTPC_LIB_SIZE;
}

/* Emulate a reset: the part is locked if its lock has been programmed */
void sandbox_adsp_otpc_reset(enum sandbox_adsp_otpc_part part)
{
	struct otpc_state *state = &otpc_states[part];

	state->stat = 0;
	state->locked = state->lock_programmed;
}

void sandbox_adsp_otpc_init(enum sandbox_adsp_otpc_part part)
{
	memset(&otpc_states[part], 0, sizeof(otpc_states[part]));
	otpc_non_secure = false;
}

void sandbox_adsp_otpc_inject(enum sandbox_adsp_otpc_part part,
			      enum sandbox_adsp_otpc_fault fault,
			      unsigned int offset)
{
	struct otpc_state *state = &otpc_states[part];

	state->fault = fault;
	state->fault_offset = offset;
	if (fault == SANDBOX_ADSP_OTPC_STALE_ERROR)
		state->stat |= STAT_ADDRERR;
}

u8 *sandbox_adsp_otpc_otp(enum sandbox_adsp_otpc_part part)
{
	return otpc_states[part].otp;
}

u32 sandbox_adsp_otpc_count(enum sandbox_adsp_otpc_part part)
{
	return otpc_states[part].count;
}

unsigned int sandbox_adsp_otpc_units(enum sandbox_adsp_otpc_part part)
{
	return otpc_states[part].units;
}

void sandbox_adsp_otpc_set_secure(bool secure)
{
	otpc_non_secure = !secure;
}
