/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * ADI ADSP OTP driver: SoC families whose OTP is programmed through an
 * OTP library, the ADSP-SC59x and the ADSP-SC84x.
 *
 * adsp-otp-otpc.c reads the OTP, loads the OTP library carried by a buffer
 * and uses it to program the OTP, and implements the rules that these
 * families share. Each family has a file (adsp-otp-sc59x.c,
 * adsp-otp-sc84x.c) that holds its data, a struct adsp_otpc_soc, and any
 * rule that is specific to it.
 *
 * Copyright 2026 Analog Devices Inc.
 */
#ifndef __ADSP_OTP_OTPC_H
#define __ADSP_OTP_OTPC_H

#include <adsp_otp_lib.h>
#include <linux/types.h>

#include "adsp-otp.h"

/**
 * struct adsp_otpc_boot_cfg - settings that the boot ROM applies on every boot
 * @offset: OTP byte offset
 * @bytes: size in bytes
 * @flag: the buffer flag that allows these settings to be programmed
 * @settings: a description of the settings, for diagnostics
 */
struct adsp_otpc_boot_cfg {
	u16 offset;
	u16 bytes;
	u32 flag;
	const char *settings;
};

/**
 * struct adsp_otpc_keys - two alternative keys, each of which can be
 * disabled by a 16-bit field
 * @offset: OTP byte offsets of the first and the second key
 * @bytes: size of a key in bytes
 * @disable_offset: OTP byte offset of the word that holds the two disable
 *	fields: the low half-word for the first key, the high half-word for
 *	the second
 * @blank_flag: the buffer flag that allows locking with a blank key
 */
struct adsp_otpc_keys {
	u16 offset[2];
	u16 bytes;
	u16 disable_offset;
	u32 blank_flag;
};

/**
 * struct adsp_otpc_soc - a SoC family whose OTP is programmed through an
 * OTP library
 * @soc: the part that adsp-otp.c uses. It must be the first member: the
 *	compatible table of adsp-otp.c points to the whole structure and
 *	uses that pointer as a pointer to @soc. Its id is also the SoC
 *	family that the library must be built for (struct
 *	adsp_otp_lib_header).
 * @otp_addr: address at which the OTP is memory-mapped (ROM_OTP_BASE_ADDR)
 * @lib_min_version: the oldest OTP library version that is accepted for
 *	the family (ADSP_OTP_LIB_VERSION())
 * @boot_cfg: the boot configuration, grouped by the flag that allows each
 *	group to be programmed
 * @nboot_cfg: number of entries in @boot_cfg
 * @public_keys: the keys that secure boot authenticates with; for these
 *	keys, "disabled" means "invalidated"
 * @emu_keys: the secure debug keys
 * @rollback_max: the highest rollback ID of a boot stream, if the family
 *	documents one, or 0. The anti-rollback counter is limited to it,
 *	because with a higher count no boot stream boots. The OTP library
 *	may limit the counter further.
 */
struct adsp_otpc_soc {
	struct adsp_otp_soc soc;
	u32 otp_addr;
	u32 lib_min_version;
	const struct adsp_otpc_boot_cfg *boot_cfg;
	unsigned int nboot_cfg;
	struct adsp_otpc_keys public_keys;
	struct adsp_otpc_keys emu_keys;
	u32 rollback_max;
};

/*
 * The operations of these families (struct adsp_otp_soc_ops). A family
 * that has a rule of its own provides its own check(), which calls
 * adsp_otpc_check() first.
 */

/**
 * adsp_otpc_probe() - the probe() operation of struct adsp_otp_soc_ops
 * @dev: the OTP device
 *
 * Return: 0, -EPERM if U-Boot does not run in the secure state, or -errno.
 */
int adsp_otpc_probe(struct udevice *dev);

/**
 * adsp_otpc_lock_state() - the lock_state() operation of struct
 * adsp_otp_soc_ops
 * @dev: the OTP device
 *
 * Return: an enum adsp_otp_lock_state, or -errno.
 */
int adsp_otpc_lock_state(struct udevice *dev);

/**
 * adsp_otpc_read() - the read() operation of struct adsp_otp_soc_ops
 * @dev: the OTP device
 * @offset: OTP byte offset
 * @data: buffer for the words
 * @words: number of 32-bit words to read
 *
 * Return: 0 or -errno.
 */
int adsp_otpc_read(struct udevice *dev, unsigned int offset, u32 *data,
		   unsigned int words);

/**
 * adsp_otpc_read_counter() - the read_counter() operation of struct
 * adsp_otp_soc_ops
 * @dev: the OTP device
 * @counter: the counter field
 * @count: set to the value of the counter
 *
 * Return: 0 or -errno.
 */
int adsp_otpc_read_counter(struct udevice *dev,
			   const struct adsp_otp_field *counter, u32 *count);

/**
 * adsp_otpc_check() - the check() operation of struct adsp_otp_soc_ops
 * @dev: the OTP device
 * @req: the request
 *
 * Return: 0, or -errno if a rule of these families refuses the request.
 */
int adsp_otpc_check(struct udevice *dev, const struct adsp_otp_request *req);

/**
 * adsp_otpc_apply() - the apply() operation of struct adsp_otp_soc_ops
 * @dev: the OTP device
 * @req: the request, which has been checked
 *
 * Return: 0 or -errno.
 */
int adsp_otpc_apply(struct udevice *dev, const struct adsp_otp_request *req);

/**
 * adsp_otpc_lock() - the lock() operation of struct adsp_otp_soc_ops
 * @dev: the OTP device
 *
 * Return: 0 or -errno.
 */
int adsp_otpc_lock(struct udevice *dev);

/**
 * adsp_otpc_load_library() - the load_library() operation of struct
 * adsp_otp_soc_ops
 * @dev: the OTP device
 * @lib: the OTP library, as a buffer carries it
 * @size: size of the library in bytes
 *
 * Return: 0 or -errno.
 */
int adsp_otpc_load_library(struct udevice *dev, const void *lib,
			   unsigned int size);

/**
 * adsp_otpc_unload_library() - the unload_library() operation of struct
 * adsp_otp_soc_ops
 * @dev: the OTP device
 */
void adsp_otpc_unload_library(struct udevice *dev);

extern const struct adsp_otp_soc_ops adsp_otpc_ops;

/*
 * Sandbox has no OTPC registers, no OTP memory and cannot execute an OTP
 * library built for a part. It uses emulated parts instead
 * (adsp-otpc-sandbox.c). These functions read an OTPC register by its
 * address, read the OTP of the part whose registers are at @regs_addr,
 * report whether U-Boot is treated as running in the secure state, and
 * provide the init() of the emulated OTP library. The header of an
 * emulated library has SANDBOX_ADSP_OTP_LIB_ARCH as its instruction set.
 */
#define SANDBOX_ADSP_OTP_LIB_ARCH	0x58424e53	/* "SNBX" */

/**
 * sandbox_adsp_otpc_read() - read a register of an emulated OTPC
 * @addr: address of the register
 *
 * Return: the value of the register.
 */
u32 sandbox_adsp_otpc_read(phys_addr_t addr);

/**
 * sandbox_adsp_otpc_read_otp() - read a word of the OTP of an emulated part
 * @regs_addr: address of the OTPC registers of the part
 * @offset: OTP byte offset of the word
 *
 * Return: the word.
 */
u32 sandbox_adsp_otpc_read_otp(phys_addr_t regs_addr, unsigned int offset);

/**
 * sandbox_adsp_otpc_secure() - check whether U-Boot is treated as running in
 * the secure state
 *
 * Return: true if U-Boot is treated as running in the secure state.
 */
bool sandbox_adsp_otpc_secure(void);

/* The init() function of the emulated OTP library */
adsp_otp_lib_init_fn sandbox_adsp_otp_lib_init;

#endif /* __ADSP_OTP_OTPC_H */
