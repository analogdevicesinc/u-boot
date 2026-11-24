// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * ADI ADSP OTP driver: the ADSP-SC59x, which consists of two families:
 * the 32-bit ADSP-SC594 family (ADSP-SC591/SC592/SC594) and the 64-bit
 * ADSP-SC598 family (ADSP-SC595/SC596/SC598).
 *
 * This file holds the data that is specific to the ADSP-SC59x (a struct
 * adsp_otpc_soc for each family): the OTP layout, the parts of the OTP that
 * are boot configuration, and one rule that applies only to the ADSP-SC594
 * family. adsp-otp-otpc.c reads the OTP, programs it through the OTP library
 * of the family, and applies the other rules. The two families share
 * everything in this file except the layout of boot_info. Each family has
 * its own OTP library.
 *
 * Sources: CCES 3.1.0 cdefSC594_family_rom_otpLayout.h,
 * cdefSC598_family_rom_otpLayout.h, cdefSC59x_rom.h and defSC59x_rom.h;
 * the Hardware Reference Manuals (OTPC, System Security and Boot ROM
 * chapters) and the silicon anomaly lists of the two families; OpenOCD's
 * target/adspsc59x.cfg and target/adspsc59x_a55.cfg.
 *
 * The boot configuration is divided into three groups, each with its own
 * flag (ADSP_OTP_SC59X_FLAG_*_UNCHECKED): boot mode, clocks and DMC. The
 * last two words of boot_info are guarded and are never written. One is
 * reserved. The other is otpTiming, which overrides the timing with which
 * the OTP is read; the OTP service has no function that programs it.
 *
 * Anomalies:
 *  - 20000129 (ADSP-SC594 family): the OTP write functions of the boot ROM
 *    fail on a 16-bit unit that has a leaky bit. They are not used; see
 *    adsp-otp-otpc.c.
 *  - 20000110 (ADSP-SC594 family): a locked part does not authenticate a
 *    boot stream from SPI or OSPI flash if the boot mode detects the flash
 *    device automatically. Automatic detection is the default, unless the
 *    boot command in the OTP disables it. Locking is therefore refused
 *    unless each of the two boot modes is disabled or has a boot command
 *    with ROM_BCMD_NOAUTO, or the request carries
 *    ADSP_OTP_SC594_FLAG_AUTODETECT_UNCHECKED
 *    (adi_sc594_check_autodetect()).
 *  - 20000124 (both families): the boot ROM cannot initialise the DMC from
 *    the OTP. dmcEn and the DMC settings are boot configuration, and are
 *    refused without ADSP_OTP_SC59X_FLAG_DMC_UNCHECKED.
 *  - 20000113 (ADSP-SC594 family) and 20000120 (ADSP-SC598 family) are
 *    worked around with boot commands. Boot commands are boot
 *    configuration, and the driver cannot tell whether a boot command
 *    works.
 *
 * Not supported: the failure analysis enable bit, which is only intended
 * for a locked part that is returned to ADI.
 *
 * Copyright 2026 Analog Devices Inc.
 */

#include <dm.h>
#include <errno.h>
#include <dm/device_compat.h>
#include <linux/bitops.h>
#include <linux/build_bug.h>
#include <linux/kernel.h>

#include "adsp-otp-otpc.h"

/* OTP layout */

/*
 * The byte offset and the size in 32-bit words of each field
 * (ROM_OTP_<name> and ROM_OTP_SZ_<name> in
 * cdefSC594_family_rom_otpLayout.h and cdefSC598_family_rom_otpLayout.h).
 * Only boot_info differs between the two families.
 */
#define SC59X_HUK			0x05c
#define SC59X_HUK_WORDS			8
#define SC59X_RKEK			0x07c
#define SC59X_RKEK_WORDS		4
#define SC59X_DEK			0x08c
#define SC59X_DEK_WORDS			4
#define SC59X_OEM_PUBLIC_KEY		0x09c
#define SC59X_OEM_PUBLIC_KEY_WORDS	16
#define SC59X_PVT_128KEY0		0x0dc
#define SC59X_PVT_128KEY0_WORDS		4
#define SC59X_PVT_128KEY1		0x0ec
#define SC59X_PVT_128KEY1_WORDS		4
#define SC59X_PVT_128KEY2		0x0fc
#define SC59X_PVT_128KEY2_WORDS		4
#define SC59X_PVT_128KEY3		0x10c
#define SC59X_PVT_128KEY3_WORDS		4
#define SC59X_EK			0x11c
#define SC59X_EK_WORDS			8
#define SC59X_SECURE_EMU_KEY0		0x13c
#define SC59X_SECURE_EMU_KEY0_WORDS	4
#define SC59X_SECURE_EMU_KEY1		0x14c
#define SC59X_SECURE_EMU_KEY1_WORDS	4
/* emu_key0_disable and emu_key1_disable, one word */
#define SC59X_EMU_KEY_DISABLE		0x1d4
#define SC59X_EMU_KEY_DISABLE_WORDS	1
#define SC59X_PUBLIC_KEY0		0x1d8
#define SC59X_PUBLIC_KEY0_WORDS		16
#define SC59X_PUBLIC_KEY1		0x218
#define SC59X_PUBLIC_KEY1_WORDS		16
#define SC594_BOOT_INFO			0x278
#define SC594_BOOT_INFO_WORDS		18
#define SC598_BOOT_INFO			0x268
#define SC598_BOOT_INFO_WORDS		22
#define SC59X_ANTIROLL			0x2c0
#define SC59X_ANTIROLL_WORDS		16
#define SC59X_GP1			0x300
#define SC59X_GP1_WORDS			16
#define SC59X_BOOTMODEDISABLE		0x340
#define SC59X_BOOTMODEDISABLE_WORDS	1
#define SC59X_PREBOOT_DDR_CFG		0x344
#define SC59X_PREBOOT_DDR_CFG_WORDS	12
#define SC59X_STAGEID			0x374
#define SC59X_STAGEID_WORDS		2
/* The factory serial number (HRM OTP layout) */
#define SC59X_FSN			0x380
#define SC59X_FSN_WORDS			4

#define SC59X_BYTES(words)		((unsigned int)((words) * sizeof(u32)))
/* The OTP area that the driver covers ends after the serial number */
#define SC59X_OTP_SIZE	(SC59X_FSN + SC59X_BYTES(SC59X_FSN_WORDS))

/*
 * bootModeDisable is 8 bits wide and is stored in the top byte of its word
 * (HRM OTP layout). Bit n - 1 disables boot mode n (SYS_BMODE).
 */
#define SC59X_BOOTMODEDISABLE_MASK	GENMASK(31, 24)
#define SC59X_BOOTMODEDISABLE_BMODE(n)	BIT(24 + (n) - 1)
/* stageID is 48 bits wide; the rest of its second word is reserved */
#define SC59X_STAGEID_BYTES		6
/* The last two words of boot_info: a reserved word, then otpTiming */
#define SC59X_BOOT_INFO_END		SC59X_ANTIROLL
#define SC59X_BOOT_INFO_END_WORDS	2

/*
 * The words of boot_info (ADI_ROM_OTP_BOOT_INFO in cdefSC59x_rom.h). Their
 * positions differ between the two families.
 */
#define SC594_BI(word)			(SC594_BOOT_INFO + SC59X_BYTES(word))
#define SC598_BI(word)			(SC598_BOOT_INFO + SC59X_BYTES(word))
#define BI_CGU				0	/* cgu: four words */
#define BI_CGU_WORDS			4
/* flashStartAddress, the boot commands, ospi_read_data_capture */
#define BI_BOOT				4
#define SC594_BI_BOOT_WORDS		7
#define SC598_BI_BOOT_WORDS		10
#define SC594_BI_SPI_MASTER_CMD		5	/* spiMasterBootCmd */
#define SC594_BI_OSPI_MASTER_CMD	9	/* ospiMasterBootCmd */
#define SC594_BI_LOCK_MONITOR		11	/* lockMonitor */
#define SC594_BI_PUBKEY_INV		12	/* pubkey0Inv, pubkey1Inv */
#define SC594_BI_DMC			15	/* dmcEn, dmcInv */
#define SC594_BI_DMC_WORDS		1
#define SC598_BI_LOCK_MONITOR		14	/* lockMonitor, dstCompare */
#define SC598_BI_PUBKEY_INV		15	/* pubkey0Inv, pubkey1Inv */
#define SC598_BI_DMC			18	/* dmcEn, dmcInv, dmcDecDis */
#define SC598_BI_DMC_WORDS		2

/* ROM_BCMD_NOAUTO in a boot command disables automatic device detection */
#define SC59X_BCMD_NOAUTO		BIT(6)
/* The SYS_BMODE values of the boot modes that boot from flash */
#define SC59X_BMODE_SPI_MASTER		1
#define SC59X_BMODE_OSPI_MASTER		5

#define SC59X_DATA(_name, _NAME)					\
	{ .name = #_name, .offset = SC59X_##_NAME,			\
	  .words = SC59X_##_NAME##_WORDS, .kind = ADSP_OTP_DATA }

/* The customer OTP area up to boot_info (0x05c-0x257) */
#define SC59X_FIELDS_BELOW_BOOT_INFO					\
	SC59X_DATA(huk,			HUK),				\
	SC59X_DATA(rkek,		RKEK),				\
	SC59X_DATA(dek,			DEK),				\
	SC59X_DATA(oem_public_key,	OEM_PUBLIC_KEY),		\
	SC59X_DATA(pvt_128key0,		PVT_128KEY0),			\
	SC59X_DATA(pvt_128key1,		PVT_128KEY1),			\
	SC59X_DATA(pvt_128key2,		PVT_128KEY2),			\
	SC59X_DATA(pvt_128key3,		PVT_128KEY3),			\
	SC59X_DATA(ek,			EK),				\
	SC59X_DATA(secure_emu_key0,	SECURE_EMU_KEY0),		\
	SC59X_DATA(secure_emu_key1,	SECURE_EMU_KEY1),		\
	/* 0x15c-0x1d3: reserved */					\
	SC59X_DATA(emu_key_disable,	EMU_KEY_DISABLE),		\
	SC59X_DATA(public_key0,		PUBLIC_KEY0),			\
	SC59X_DATA(public_key1,		PUBLIC_KEY1)

/* The customer OTP area from boot_info on (0x2c0-0x38f) */
#define SC59X_FIELDS_ABOVE_BOOT_INFO					\
	/* The maximum of the counter is reported by the OTP library */	\
	{ .name = "antiroll_nv_cntr", .offset = SC59X_ANTIROLL,		\
	  .words = SC59X_ANTIROLL_WORDS, .kind = ADSP_OTP_COUNTER },	\
	SC59X_DATA(gp1,			GP1),				\
	{ .name = "bootModeDisable", .offset = SC59X_BOOTMODEDISABLE,	\
	  .words = SC59X_BOOTMODEDISABLE_WORDS, .kind = ADSP_OTP_VALUE,	\
	  .val_mask = SC59X_BOOTMODEDISABLE_MASK },			\
	SC59X_DATA(preboot_ddr_cfg,	PREBOOT_DDR_CFG),		\
	SC59X_DATA(stageID,		STAGEID),			\
	/* 0x37c-0x37f: reserved */					\
	{ .name = "fsn", .offset = SC59X_FSN, .words = SC59X_FSN_WORDS,	\
	  .kind = ADSP_OTP_READ_ONLY }

static const struct adsp_otp_field adi_sc594_otp_fields[] = {
	SC59X_FIELDS_BELOW_BOOT_INFO,
	/* 0x258-0x277: reserved */
	{ .name = "boot_info", .offset = SC594_BOOT_INFO,
	  .words = SC594_BOOT_INFO_WORDS, .kind = ADSP_OTP_DATA },
	SC59X_FIELDS_ABOVE_BOOT_INFO,
};

static const struct adsp_otp_field adi_sc598_otp_fields[] = {
	SC59X_FIELDS_BELOW_BOOT_INFO,
	/* 0x258-0x267: reserved */
	{ .name = "boot_info", .offset = SC598_BOOT_INFO,
	  .words = SC598_BOOT_INFO_WORDS, .kind = ADSP_OTP_DATA },
	SC59X_FIELDS_ABOVE_BOOT_INFO,
};

static const struct adsp_otp_guard adi_sc59x_otp_guards[] = {
	/*
	 * The last word of boot_info is otpTiming, the OTP read timing
	 * override (ROM_OTP_otpTiming), which the OTP service does not
	 * program. The word before it is reserved.
	 */
	{ SC59X_BOOT_INFO_END - SC59X_BYTES(SC59X_BOOT_INFO_END_WORDS),
	  SC59X_BYTES(SC59X_BOOT_INFO_END_WORDS),
	  "boot_info ends with a reserved word and otpTiming, the OTP read timing override" },
	{ SC59X_STAGEID + SC59X_STAGEID_BYTES, sizeof(u16),
	  "reserved half-word after stageID" },
};

/* Boot configuration */

#define SC59X_BOOT_MODE_CFG(_offset, _bytes)				\
	{ _offset, _bytes, ADSP_OTP_SC59X_FLAG_BOOT_MODE_UNCHECKED,	\
	  "boot mode" }
#define SC59X_CGU_CFG(_offset, _bytes)					\
	{ _offset, _bytes, ADSP_OTP_SC59X_FLAG_CGU_UNCHECKED, "clock" }
#define SC59X_DMC_CFG(_offset, _bytes)					\
	{ _offset, _bytes, ADSP_OTP_SC59X_FLAG_DMC_UNCHECKED, "DMC" }

/*
 * The boot configuration: everything in the OTP area except the keys, the
 * key invalidation flags in boot_info, the counter, gp1 and stageID
 */
#define SC59X_BOOT_CFG(_family)						\
	/* Boot mode: the enabled modes, their sources and commands */	\
	SC59X_BOOT_MODE_CFG(SC59X_BOOTMODEDISABLE,			\
			    SC59X_BYTES(SC59X_BOOTMODEDISABLE_WORDS)),	\
	SC59X_BOOT_MODE_CFG(_family##_BI(BI_BOOT),			\
			    SC59X_BYTES(_family##_BI_BOOT_WORDS)),	\
	SC59X_BOOT_MODE_CFG(_family##_BI(_family##_BI_LOCK_MONITOR),	\
			    sizeof(u32)),				\
	/* Clocks */							\
	SC59X_CGU_CFG(_family##_BI(BI_CGU), SC59X_BYTES(BI_CGU_WORDS)),	\
	/* DMC: whether the boot ROM configures it (20000124), and how */ \
	SC59X_DMC_CFG(_family##_BI(_family##_BI_DMC),			\
		      SC59X_BYTES(_family##_BI_DMC_WORDS)),		\
	SC59X_DMC_CFG(SC59X_PREBOOT_DDR_CFG,				\
		      SC59X_BYTES(SC59X_PREBOOT_DDR_CFG_WORDS))

static const struct adsp_otpc_boot_cfg adi_sc594_boot_cfg[] = {
	SC59X_BOOT_CFG(SC594),
};

static const struct adsp_otpc_boot_cfg adi_sc598_boot_cfg[] = {
	SC59X_BOOT_CFG(SC598),
};

/* The rule that applies only to the ADSP-SC594 family */

/*
 * Anomaly 20000110: a locked part does not authenticate what it boots from
 * SPI or OSPI flash if it detects the flash device automatically. Each of
 * the two boot modes must therefore be disabled, or have a boot command
 * that disables the detection.
 */
static int adi_sc594_check_autodetect(struct udevice *dev,
				      const struct adsp_otp_request *req)
{
	static const struct {
		unsigned int bmode;
		unsigned int boot_cmd;
		const char *name;
	} flash_boot[] = {
		{ SC59X_BMODE_SPI_MASTER, SC594_BI_SPI_MASTER_CMD, "SPI" },
		{ SC59X_BMODE_OSPI_MASTER, SC594_BI_OSPI_MASTER_CMD, "OSPI" },
	};
	u32 disabled = adsp_otp_word(req->merged, SC59X_BOOTMODEDISABLE);
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(flash_boot); i++) {
		u32 boot_cmd = adsp_otp_word(req->merged,
					     SC594_BI(flash_boot[i].boot_cmd));

		if ((disabled &
		     SC59X_BOOTMODEDISABLE_BMODE(flash_boot[i].bmode)) ||
		    (boot_cmd & SC59X_BCMD_NOAUTO))
			continue;

		dev_err(dev, "refusing to lock: %s flash boot detects its device automatically, which makes a locked part boot without authentication (anomaly 20000110); disable the boot mode, give it a boot command with ROM_BCMD_NOAUTO, or set the autodetect unchecked flag to lock anyway\n",
			flash_boot[i].name);
		return -EPERM;
	}

	return 0;
}

static int adi_sc594_otp_check(struct udevice *dev,
			       const struct adsp_otp_request *req)
{
	int ret;

	ret = adsp_otpc_check(dev, req);
	if (ret || !(req->flags & ADSP_OTP_BUF_FLAG_LOCK) ||
	    (req->flags & ADSP_OTP_SC594_FLAG_AUTODETECT_UNCHECKED))
		return ret;

	return adi_sc594_check_autodetect(dev, req);
}

static const struct adsp_otp_soc_ops adi_sc594_otp_ops = {
	.probe		= adsp_otpc_probe,
	.lock_state	= adsp_otpc_lock_state,
	.read		= adsp_otpc_read,
	.read_counter	= adsp_otpc_read_counter,
	.check		= adi_sc594_otp_check,
	.apply		= adsp_otpc_apply,
	.lock		= adsp_otpc_lock,
	.load_library	= adsp_otpc_load_library,
	.unload_library	= adsp_otpc_unload_library,
};

/* The families */

/* ROM_OTP_BASE_ADDR: the address at which the OTP is memory-mapped */
#define SC59X_OTP_ADDR			0x24000000
/* The oldest OTP library version that is accepted for the families */
#define SC59X_LIB_MIN_VERSION		ADSP_OTP_LIB_VERSION(0, 1, 0)

/*
 * The highest rollback ID of a boot stream (HRM, "Secure Boot Image
 * Attributes")
 */
#define SC59X_ROLLBACK_MAX		31

/* The flags that both families accept */
#define SC59X_FLAGS	(ADSP_OTP_SC59X_FLAG_EMU_KEY_BLANK |		\
			 ADSP_OTP_SC59X_FLAG_BOOT_MODE_UNCHECKED |	\
			 ADSP_OTP_SC59X_FLAG_CGU_UNCHECKED |		\
			 ADSP_OTP_SC59X_FLAG_DMC_UNCHECKED |		\
			 ADSP_OTP_SC59X_FLAG_PUBLIC_KEY_BLANK)

/* The members of struct adsp_otpc_soc that the two families share */
#define SC59X_OTPC							\
	.otp_addr	= SC59X_OTP_ADDR,				\
	.lib_min_version = SC59X_LIB_MIN_VERSION,			\
	.rollback_max	= SC59X_ROLLBACK_MAX,				\
	.emu_keys = {							\
		.offset		= { SC59X_SECURE_EMU_KEY0,		\
				    SC59X_SECURE_EMU_KEY1 },		\
		.bytes		= SC59X_BYTES(SC59X_SECURE_EMU_KEY0_WORDS), \
		.disable_offset	= SC59X_EMU_KEY_DISABLE,		\
		.blank_flag	= ADSP_OTP_SC59X_FLAG_EMU_KEY_BLANK,	\
	}

/* The public keys; the offset of their invalidation flags is per family */
#define SC59X_PUBLIC_KEYS						\
	.offset		= { SC59X_PUBLIC_KEY0, SC59X_PUBLIC_KEY1 },	\
	.bytes		= SC59X_BYTES(SC59X_PUBLIC_KEY0_WORDS),		\
	.blank_flag	= ADSP_OTP_SC59X_FLAG_PUBLIC_KEY_BLANK

static_assert(offsetof(struct adsp_otpc_soc, soc) == 0);

const struct adsp_otpc_soc adi_sc594_soc = {
	.soc = {
		.name		= "ADSP-SC594",
		.id		= ADSP_OTP_SC594_ID,
		.flags		= SC59X_FLAGS |
				  ADSP_OTP_SC594_FLAG_AUTODETECT_UNCHECKED,
		.fields		= adi_sc594_otp_fields,
		.nfields	= ARRAY_SIZE(adi_sc594_otp_fields),
		.size		= SC59X_OTP_SIZE,
		/* Each 16-bit half-word has its own ECC (HRM) */
		.write_size	= sizeof(u16),
		.guards		= adi_sc59x_otp_guards,
		.nguards	= ARRAY_SIZE(adi_sc59x_otp_guards),
		.ops		= &adi_sc594_otp_ops,
	},
	SC59X_OTPC,
	.boot_cfg	= adi_sc594_boot_cfg,
	.nboot_cfg	= ARRAY_SIZE(adi_sc594_boot_cfg),
	.public_keys = {
		SC59X_PUBLIC_KEYS,
		.disable_offset	= SC594_BI(SC594_BI_PUBKEY_INV),
	},
};

const struct adsp_otpc_soc adi_sc598_soc = {
	.soc = {
		.name		= "ADSP-SC598",
		.id		= ADSP_OTP_SC598_ID,
		.flags		= SC59X_FLAGS,
		.fields		= adi_sc598_otp_fields,
		.nfields	= ARRAY_SIZE(adi_sc598_otp_fields),
		.size		= SC59X_OTP_SIZE,
		/* Each 16-bit half-word has its own ECC (HRM) */
		.write_size	= sizeof(u16),
		.guards		= adi_sc59x_otp_guards,
		.nguards	= ARRAY_SIZE(adi_sc59x_otp_guards),
		.ops		= &adsp_otpc_ops,
	},
	SC59X_OTPC,
	.boot_cfg	= adi_sc598_boot_cfg,
	.nboot_cfg	= ARRAY_SIZE(adi_sc598_boot_cfg),
	.public_keys = {
		SC59X_PUBLIC_KEYS,
		.disable_offset	= SC598_BI(SC598_BI_PUBKEY_INV),
	},
};
