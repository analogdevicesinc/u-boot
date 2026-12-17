/* SPDX-License-Identifier: GPL-2.0-or-later OR BSD-3-Clause */
/*
 * ADI ADSP OTP library: the interface between the ADSP OTP driver in U-Boot
 * and the library that operates the OTP controller of an ADSP SoC family.
 *
 * The library is a position-independent binary that is carried in the
 * buffer passed to "fuse writebuff". It starts with a struct
 * adsp_otp_lib_header. Its first function, located directly after the
 * header at ADSP_OTP_LIB_INIT_OFFSET, is its init() function (an
 * adsp_otp_lib_init_fn). It ends with its build information.
 *
 * The caller checks the header, copies the binary to executable memory at
 * an address that is a multiple of 8, and calls init(). init() fills in a
 * struct adsp_otp_lib_ops with the other functions of the library.
 *
 * Build information. The bytes from @info_offset of the header to the end
 * of the binary describe how the binary was built. They are lines of text
 * of the form "key=value", each terminated by a newline, followed by zero
 * bytes up to a multiple of 4 bytes. The caller does not interpret them.
 * Every value is determined by the source and the toolchain, so that the
 * same source and toolchain produce the same binary:
 *  - git: the full hash of the commit that the library was built from, or
 *    "unknown" if the source is not in a git repository
 *  - dirty: 0 if the source is exactly that commit, 1 if it has been
 *    modified or if the commit is unknown
 *  - cc: the first line of the output of the compiler's --version
 *  - ld: the first line of the output of the linker's --version
 * A later library may add keys.
 *
 * The library has no writable data of its own. Everything it needs from
 * the caller, and everything it reports about a failure, is passed in the
 * struct adsp_otp_lib_ctx that every function takes.
 *
 * The library follows the procedure call standard of its instruction set
 * (ADSP_OTP_LIB_ARCH_*). In addition, it never modifies r9 (A32) or x18
 * (AArch64): U-Boot keeps its global data pointer in that register, and
 * relies on it in the callbacks and after every call.
 *
 * Versions. A library and a caller with different ABI major versions are
 * not compatible. A new minor version only adds functions at the end of
 * struct adsp_otp_lib_ops. The caller clears the structure and passes its
 * own minor version in struct adsp_otp_lib_ctx. init() then fills in the
 * functions of that minor version and of earlier ones, as far as the
 * library provides them. A function is therefore available if its pointer
 * is not NULL, and a library never writes beyond the structure of an
 * older caller. The library version (ADSP_OTP_LIB_VERSION()) identifies a
 * build; a caller may refuse a version older than the one it requires.
 *
 * All values are little-endian.
 *
 * Copyright 2026 Analog Devices Inc.
 */
#ifndef __ADSP_OTP_LIB_H
#define __ADSP_OTP_LIB_H

#define ADSP_OTP_LIB_MAGIC		0x424c4f41	/* "AOLB" */
#define ADSP_OTP_LIB_ABI_MAJOR		1
#define ADSP_OTP_LIB_ABI_MINOR		0

#define ADSP_OTP_LIB_VERSION(major, minor, patch) \
	(((major) << 16) | ((minor) << 8) | (patch))

/* The SoC family that a library is for: the SoC ids of the buffer format */
#define ADSP_OTP_LIB_SOC_SC594		0x34393553	/* "S594" */
#define ADSP_OTP_LIB_SOC_SC598		0x38393553	/* "S598" */
#define ADSP_OTP_LIB_SOC_SC84X		0x34384353	/* "SC84" */

/* The instruction set and calling convention that a library is built for */
#define ADSP_OTP_LIB_ARCH_ARM		1	/* ARMv7-A, A32, AAPCS */
#define ADSP_OTP_LIB_ARCH_ARM64		2	/* AArch64, AAPCS64 */

/*
 * Byte offset of init() from the start of the binary, which is the size of
 * struct adsp_otp_lib_header
 */
#define ADSP_OTP_LIB_INIT_OFFSET	28

#ifndef __ASSEMBLY__

#ifdef __UBOOT__
#include <linux/types.h>
#else
#include <stdint.h>
#endif

/**
 * struct adsp_otp_lib_header - the header at the start of a library
 * @magic: ADSP_OTP_LIB_MAGIC
 * @abi_major: the major version of the interface that the library
 *	implements (ADSP_OTP_LIB_ABI_MAJOR)
 * @abi_minor: the minor version of the interface that the library
 *	implements (ADSP_OTP_LIB_ABI_MINOR)
 * @soc_id: the SoC family that the library is for (ADSP_OTP_LIB_SOC_*)
 * @arch: the instruction set that the library is built for
 *	(ADSP_OTP_LIB_ARCH_*)
 * @version: the version of the library (ADSP_OTP_LIB_VERSION())
 * @size: size of the whole binary in bytes, including this header and the
 *	build information
 * @info_offset: byte offset of the build information from the start of the
 *	binary; the build information extends to the end of the binary
 */
struct adsp_otp_lib_header {
	uint32_t magic;
	uint16_t abi_major;
	uint16_t abi_minor;
	uint32_t soc_id;
	uint32_t arch;
	uint32_t version;
	uint32_t size;
	uint32_t info_offset;
};

/**
 * enum adsp_otp_lib_result - the values that the functions return
 * @ADSP_OTP_LIB_OK: success
 * @ADSP_OTP_LIB_ERR_ABI: the caller's ABI is not supported
 * @ADSP_OTP_LIB_ERR_INVAL: a required argument is missing
 * @ADSP_OTP_LIB_ERR_RANGE: an offset or a value is out of range, or the OTP
 *	holds a value that the function cannot work with
 * @ADSP_OTP_LIB_ERR_BUSY: the OTP controller is busy
 * @ADSP_OTP_LIB_ERR_TIMEOUT: the OTP controller does not finish
 * @ADSP_OTP_LIB_ERR_IO: the OTP controller reports an error
 */
enum adsp_otp_lib_result {
	ADSP_OTP_LIB_OK,
	ADSP_OTP_LIB_ERR_ABI,
	ADSP_OTP_LIB_ERR_INVAL,
	ADSP_OTP_LIB_ERR_RANGE,
	ADSP_OTP_LIB_ERR_BUSY,
	ADSP_OTP_LIB_ERR_TIMEOUT,
	ADSP_OTP_LIB_ERR_IO,
};

/**
 * enum adsp_otp_lib_lock_state - the lock state of a part
 * @ADSP_OTP_LIB_OPEN: not locked
 * @ADSP_OTP_LIB_LOCK_PENDING: the lock is programmed and takes effect at the
 *	next reset
 * @ADSP_OTP_LIB_LOCKED: locked
 */
enum adsp_otp_lib_lock_state {
	ADSP_OTP_LIB_OPEN,
	ADSP_OTP_LIB_LOCK_PENDING,
	ADSP_OTP_LIB_LOCKED,
};

/**
 * struct adsp_otp_lib_failure - details of a failure of the OTP controller
 * @offset: OTP byte offset of the access that failed
 * @otpc_stat: value of OTPC_STAT when the failure was detected
 * @pmc_stat: value of OTPC_PMC_STAT when the failure was detected, or 0 if
 *	the failure did not occur while programming
 */
struct adsp_otp_lib_failure {
	uint32_t offset;
	uint32_t otpc_stat;
	uint32_t pmc_stat;
};

/**
 * struct adsp_otp_lib_ctx - the context that is passed to every function
 * @abi_major: the ABI major version of the caller (ADSP_OTP_LIB_ABI_MAJOR)
 * @abi_minor: the ABI minor version of the caller (ADSP_OTP_LIB_ABI_MINOR),
 *	which tells init() how many members the caller's struct
 *	adsp_otp_lib_ops has
 * @otpc: the mapped registers of the OTP controller
 * @otp: the whole memory-mapped OTP, mapped
 * @time_ms: returns a time in milliseconds, which may wrap around
 * @idle: called periodically while the library is busy, at least before
 *	each 16-bit unit that it programs, so that the caller can service a
 *	watchdog; may be NULL
 * @failure: filled in by a function that returns ADSP_OTP_LIB_ERR_BUSY,
 *	ADSP_OTP_LIB_ERR_TIMEOUT or ADSP_OTP_LIB_ERR_IO
 *
 * The caller sets every member except @failure before it calls init(),
 * and does not change them afterwards.
 */
struct adsp_otp_lib_ctx {
	uint16_t abi_major;
	uint16_t abi_minor;
	void *otpc;
	void *otp;
	uint32_t (*time_ms)(void);
	void (*idle)(void);
	struct adsp_otp_lib_failure failure;
};

/**
 * struct adsp_otp_lib_info - information about the library, set by init()
 * @counter_max: the highest value of the anti-rollback counter
 */
struct adsp_otp_lib_info {
	uint32_t counter_max;
};

/*
 * The functions. Each returns an enum adsp_otp_lib_result. An offset is a
 * byte offset into the OTP area of the SoC family (the fields of its OTP
 * layout) and must be a multiple of 4. Data is passed as 32-bit words; a
 * word is the 4 bytes at its offset, interpreted as a little-endian
 * number.
 */

/**
 * typedef adsp_otp_lib_read_fn - read words from the OTP area
 * @ctx: the context
 * @offset: byte offset of the first word
 * @data: buffer for the words
 * @words: number of words
 *
 * Return: an enum adsp_otp_lib_result.
 */
typedef int adsp_otp_lib_read_fn(struct adsp_otp_lib_ctx *ctx, uint32_t offset,
				 uint32_t *data, uint32_t words);

/**
 * typedef adsp_otp_lib_program_fn - program words of the OTP area
 * @ctx: the context
 * @offset: byte offset of the first word
 * @data: the words; a 16-bit half of a word that is 0 is not programmed
 * @words: number of words
 *
 * The OTP is programmed in 16-bit units, and each unit can only be
 * programmed once. The function does not read back what it programmed;
 * the caller is expected to verify it. A unit may be programmed in more
 * than one place in the OTP. If the function fails, it stops at the unit
 * that failed: the units before it may then be programmed only in part,
 * and may read as blank. As a unit can only be programmed once, such a
 * unit cannot be completed by programming it again.
 *
 * Return: an enum adsp_otp_lib_result.
 */
typedef int adsp_otp_lib_program_fn(struct adsp_otp_lib_ctx *ctx,
				    uint32_t offset, const uint32_t *data,
				    uint32_t words);

/**
 * typedef adsp_otp_lib_counter_read_fn - read the anti-rollback counter
 * @ctx: the context
 * @count: set to the value of the counter
 *
 * If the counter holds something that its encoding does not produce, for
 * example because a unit did not take, and the value would therefore read
 * lower than the units that are programmed, the function returns
 * ADSP_OTP_LIB_ERR_RANGE.
 *
 * Return: an enum adsp_otp_lib_result.
 */
typedef int adsp_otp_lib_counter_read_fn(struct adsp_otp_lib_ctx *ctx,
					 uint32_t *count);

/**
 * typedef adsp_otp_lib_counter_program_fn - advance the anti-rollback counter
 * @ctx: the context
 * @count: the new value, which must not be lower than the current value
 *	or higher than counter_max in struct adsp_otp_lib_info
 *
 * The function returns ADSP_OTP_LIB_ERR_RANGE, and programs nothing, if
 * the counter holds a programmed unit that a counter of @count does not
 * have. Such a counter cannot be set to @count. The function does not
 * read back what it programmed; the caller is expected to verify the new
 * value with counter_read().
 *
 * Return: an enum adsp_otp_lib_result.
 */
typedef int adsp_otp_lib_counter_program_fn(struct adsp_otp_lib_ctx *ctx,
					    uint32_t count);

/**
 * typedef adsp_otp_lib_lock_fn - lock the part
 * @ctx: the context
 *
 * The lock takes effect at the next reset of the part. The function does
 * not read back what it programmed; the caller is expected to verify that
 * lock_state() then reports ADSP_OTP_LIB_LOCK_PENDING. If the part is
 * locked, or its lock is programmed (lock_state()), the function programs
 * nothing and returns ADSP_OTP_LIB_OK. If the part of the lock word that
 * the lock is programmed into already holds another value, it programs
 * nothing and returns ADSP_OTP_LIB_ERR_RANGE.
 *
 * Return: an enum adsp_otp_lib_result.
 */
typedef int adsp_otp_lib_lock_fn(struct adsp_otp_lib_ctx *ctx);

/**
 * typedef adsp_otp_lib_lock_state_fn - report whether the part is locked
 * @ctx: the context
 * @state: set to an enum adsp_otp_lib_lock_state
 *
 * The state is decided from the lock word as it reads. If it reads as only
 * part of the lock value, the lock is neither open nor pending, and the
 * function returns ADSP_OTP_LIB_ERR_RANGE. A lock that was only partly
 * programmed because lock() failed may also read as blank, and is then
 * reported as open; lock() cannot detect this either. After a failed
 * lock(), ADSP_OTP_LIB_OPEN therefore does not mean that lock() can safely
 * be called again.
 *
 * Return: an enum adsp_otp_lib_result.
 */
typedef int adsp_otp_lib_lock_state_fn(struct adsp_otp_lib_ctx *ctx,
				       uint32_t *state);

/**
 * struct adsp_otp_lib_ops - the functions of a library, filled in by its
 * init()
 * @read: read words from the OTP area
 * @program: program words of the OTP area
 * @counter_read: read the anti-rollback counter
 * @counter_program: advance the anti-rollback counter
 * @lock: lock the part
 * @lock_state: report whether the part is locked
 *
 * A pointer is NULL if the library does not provide the function. All of
 * these functions belong to ABI minor version 0. A later minor version
 * adds its functions after them.
 */
struct adsp_otp_lib_ops {
	adsp_otp_lib_read_fn *read;
	adsp_otp_lib_program_fn *program;
	adsp_otp_lib_counter_read_fn *counter_read;
	adsp_otp_lib_counter_program_fn *counter_program;
	adsp_otp_lib_lock_fn *lock;
	adsp_otp_lib_lock_state_fn *lock_state;
};

/**
 * typedef adsp_otp_lib_init_fn - the function at ADSP_OTP_LIB_INIT_OFFSET:
 * check that the library and the caller are compatible, and return the
 * functions of the library
 * @ctx: the context, with every member except @failure set
 * @ops: filled in with the functions; the caller must clear it first
 * @info: filled in with information about the library
 *
 * If the function fails, it does not write to @ops or @info.
 *
 * Return: an enum adsp_otp_lib_result.
 */
typedef int adsp_otp_lib_init_fn(struct adsp_otp_lib_ctx *ctx,
				 struct adsp_otp_lib_ops *ops,
				 struct adsp_otp_lib_info *info);

#endif /* __ASSEMBLY__ */

#endif /* __ADSP_OTP_LIB_H */
