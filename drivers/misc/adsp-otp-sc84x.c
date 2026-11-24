// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * ADI ADSP OTP driver: the ADSP-SC84x family.
 *
 * This file holds the data that is specific to the ADSP-SC84x (a struct
 * adsp_otpc_soc): its OTP layout, and the parts of its OTP that are boot
 * configuration. adsp-otp-otpc.c reads the OTP, programs it through the
 * OTP library of the family, and applies the rules.
 *
 * Sources: CCES 3.1.0 cdefSC84x_rom_otpLayout.h and cdefSC84x_rom.h; the
 * ADSP-2184x/ADSP-SC84x Hardware Reference Manual (OTPC and System
 * Security chapters), data sheet and silicon anomaly list, which has no
 * OTP anomalies; OpenOCD's target/adspsc84x.cfg.
 *
 * The boot configuration (adi_sc84x_boot_cfg[]) is divided into five
 * groups, each with its own flag (ADSP_OTP_SC84X_FLAG_*_UNCHECKED): boot
 * mode, clocks, DMC, xSPI and watchdog. otpTiming, the OTP read timing
 * override, is guarded and is never written, because a wrong value makes
 * the OTP unreadable and prevents the part from booting.
 *
 * Locking without a public key (ADSP_OTP_SC84X_FLAG_PUBLIC_KEY_BLANK) is
 * intended for decrypt-only boot streams and for HSM-assisted secure boot.
 * The keys for HSM-assisted secure boot are stored in the HSM's own OTP,
 * which this driver cannot access.
 *
 * Not supported: the HSM's OTP, and the failure analysis enable bit, which
 * is only intended for a locked part that is returned to ADI.
 *
 * Copyright 2026 Analog Devices Inc.
 */

#include <linux/bitops.h>
#include <linux/build_bug.h>
#include <linux/kernel.h>

#include "adsp-otp-otpc.h"

/* OTP layout */

/*
 * The byte offset and the size in 32-bit words of each field
 * (ROM_OTP_<name> and ROM_OTP_SZ_<name> in cdefSC84x_rom_otpLayout.h)
 */
#define SC84X_XSPI_PHY_CFG		0x03c
#define SC84X_XSPI_PHY_CFG_WORDS	4
#define SC84X_XSPI1_PHY_CFG		0x04c
#define SC84X_XSPI1_PHY_CFG_WORDS	4
#define SC84X_HUK			0x05c
#define SC84X_HUK_WORDS			8
#define SC84X_RKEK			0x07c
#define SC84X_RKEK_WORDS		4
#define SC84X_DEK			0x08c
#define SC84X_DEK_WORDS			4
#define SC84X_OEM_PUBLIC_KEY		0x09c
#define SC84X_OEM_PUBLIC_KEY_WORDS	16
#define SC84X_PVT_128KEY0		0x0dc
#define SC84X_PVT_128KEY0_WORDS		4
#define SC84X_PVT_128KEY1		0x0ec
#define SC84X_PVT_128KEY1_WORDS		4
#define SC84X_PVT_128KEY2		0x0fc
#define SC84X_PVT_128KEY2_WORDS		4
#define SC84X_PVT_128KEY3		0x10c
#define SC84X_PVT_128KEY3_WORDS		4
#define SC84X_EK			0x11c
#define SC84X_EK_WORDS			8
#define SC84X_SECURE_EMU_KEY0		0x13c
#define SC84X_SECURE_EMU_KEY0_WORDS	8
#define SC84X_SECURE_EMU_KEY1		0x15c
#define SC84X_SECURE_EMU_KEY1_WORDS	8
#define SC84X_XSPI_SRAM_PHYTRAIN_CFG	0x1cc
#define SC84X_XSPI_SRAM_PHYTRAIN_CFG_WORDS 1
/* emu_key0_disable and emu_key1_disable, one word */
#define SC84X_EMU_KEY_DISABLE		0x1d0
#define SC84X_EMU_KEY_DISABLE_WORDS	1
#define SC84X_PUBLIC_KEY0		0x1d4
#define SC84X_PUBLIC_KEY0_WORDS		16
#define SC84X_PUBLIC_KEY1		0x214
#define SC84X_PUBLIC_KEY1_WORDS		16
#define SC84X_WATCHDOG_COUNT		0x254
#define SC84X_WATCHDOG_COUNT_WORDS	1
#define SC84X_BOOT_INFO			0x25c
#define SC84X_BOOT_INFO_WORDS		34
#define SC84X_ANTIROLL			0x2e4
#define SC84X_ANTIROLL_WORDS		16
#define SC84X_GP1			0x324
#define SC84X_GP1_WORDS			10
#define SC84X_BOOTMODEDISABLE		0x34c
#define SC84X_BOOTMODEDISABLE_WORDS	1
#define SC84X_XSPI_SRAM_CONFIG		0x350
#define SC84X_XSPI_SRAM_CONFIG_WORDS	8
#define SC84X_STAGEID			0x370
#define SC84X_STAGEID_WORDS		2

#define SC84X_BYTES(words)		((unsigned int)((words) * sizeof(u32)))
/* The OTP area that the driver covers ends after stageID */
#define SC84X_OTP_SIZE	(SC84X_STAGEID + SC84X_BYTES(SC84X_STAGEID_WORDS))

/* bootModeDisable is 8 bits wide and is stored in the top byte of its word */
#define SC84X_BOOTMODEDISABLE_MASK	GENMASK(31, 24)
/* stageID is 48 bits wide; the rest of its second word is reserved */
#define SC84X_STAGEID_BYTES		6

/* The words of boot_info, from the ROM_OTP_<name> offsets of its members */
#define SC84X_BI(word)			(SC84X_BOOT_INFO + SC84X_BYTES(word))
#define BI_CGU0				0	/* cgu0: words 0-2 */
#define BI_CGU_WORDS			8	/* cgu0, cgu1 and cdu */
#define BI_FLASH_START			8	/* flashStartAddress, alt... */
#define BI_FLASH_START_WORDS		2
#define BI_BOOT_CMD			10	/* spiMasterBootCmd, ... */
#define BI_BOOT_CMD_WORDS		13
#define BI_PUBKEY_INV			23	/* pubkey0Inv, pubkey1Inv */
#define BI_DMC				26	/* dmcDis, dmcInv */
#define BI_XSPI_SRAM			27	/* xspisramEn, xspisramInv */
#define BI_WDT				28	/* wdtDis, wdtResetEn */
#define BI_ALT_BOOT			29	/* alternate boot bits */
#define BI_ALT_BOOT_WORDS		2
#define BI_BENCHMARK_FASTCGU		31	/* low and high half-word */
#define BI_DMCDEC_HSM			32	/* low and high half-word */
#define BI_OTP_TIMING			33

#define SC84X_FIELD(_name, _NAME, _kind)				\
	{ .name = #_name, .offset = SC84X_##_NAME,			\
	  .words = SC84X_##_NAME##_WORDS, .kind = _kind }
#define SC84X_DATA(_name, _NAME)					\
	SC84X_FIELD(_name, _NAME, ADSP_OTP_DATA)

/* The customer OTP area (0x03c-0x377) */
static const struct adsp_otp_field adi_sc84x_otp_fields[] = {
	SC84X_DATA(xspi_phy_cfg,		XSPI_PHY_CFG),
	SC84X_DATA(xspi1_phy_cfg,		XSPI1_PHY_CFG),
	SC84X_DATA(huk,				HUK),
	SC84X_DATA(rkek,			RKEK),
	SC84X_DATA(dek,				DEK),
	SC84X_DATA(oem_public_key,		OEM_PUBLIC_KEY),
	SC84X_DATA(pvt_128key0,			PVT_128KEY0),
	SC84X_DATA(pvt_128key1,			PVT_128KEY1),
	SC84X_DATA(pvt_128key2,			PVT_128KEY2),
	SC84X_DATA(pvt_128key3,			PVT_128KEY3),
	SC84X_DATA(ek,				EK),
	SC84X_DATA(secure_emu_key0,		SECURE_EMU_KEY0),
	SC84X_DATA(secure_emu_key1,		SECURE_EMU_KEY1),
	/* 0x17c-0x1cb: reserved */
	SC84X_DATA(xspi_sram_phytrain_cfg,	XSPI_SRAM_PHYTRAIN_CFG),
	SC84X_DATA(emu_key_disable,		EMU_KEY_DISABLE),
	SC84X_DATA(public_key0,			PUBLIC_KEY0),
	SC84X_DATA(public_key1,			PUBLIC_KEY1),
	SC84X_DATA(watchdog_count,		WATCHDOG_COUNT),
	/* 0x258-0x25b: reserved */
	SC84X_DATA(boot_info,			BOOT_INFO),
	/* The maximum of the counter is reported by the OTP library */
	{ .name = "antiroll_nv_cntr", .offset = SC84X_ANTIROLL,
	  .words = SC84X_ANTIROLL_WORDS, .kind = ADSP_OTP_COUNTER },
	SC84X_DATA(gp1,				GP1),
	{ .name = "bootModeDisable", .offset = SC84X_BOOTMODEDISABLE,
	  .words = SC84X_BOOTMODEDISABLE_WORDS, .kind = ADSP_OTP_VALUE,
	  .val_mask = SC84X_BOOTMODEDISABLE_MASK },
	SC84X_DATA(xspi_sram_config,		XSPI_SRAM_CONFIG),
	SC84X_DATA(stageID,			STAGEID),
};

static const struct adsp_otp_guard adi_sc84x_otp_guards[] = {
	/*
	 * The last word of boot_info is otpTiming, the OTP read timing
	 * override (ROM_OTP_otpTiming). A wrong value makes the OTP
	 * unreadable, and the part then fails to boot.
	 */
	{ SC84X_BI(BI_OTP_TIMING), sizeof(u32),
	  "boot_info word 33 holds otpTiming, the OTP read timing override" },
	{ SC84X_STAGEID + SC84X_STAGEID_BYTES, sizeof(u16),
	  "reserved half-word after stageID" },
};

/* Boot configuration */

#define SC84X_BOOT_MODE_CFG(_offset, _bytes)				\
	{ _offset, _bytes, ADSP_OTP_SC84X_FLAG_BOOT_MODE_UNCHECKED,	\
	  "boot mode" }
#define SC84X_CGU_CFG(_offset, _bytes)					\
	{ _offset, _bytes, ADSP_OTP_SC84X_FLAG_CGU_UNCHECKED, "clock" }
#define SC84X_DMC_CFG(_offset, _bytes)					\
	{ _offset, _bytes, ADSP_OTP_SC84X_FLAG_DMC_UNCHECKED, "DMC" }
#define SC84X_XSPI_CFG(_offset, _bytes)					\
	{ _offset, _bytes, ADSP_OTP_SC84X_FLAG_XSPI_UNCHECKED, "xSPI" }
#define SC84X_WDT_CFG(_offset, _bytes)					\
	{ _offset, _bytes, ADSP_OTP_SC84X_FLAG_WDT_UNCHECKED, "watchdog" }

/*
 * The boot configuration: everything in the OTP area except the keys, the
 * key invalidation flags in boot_info, the counter, gp1 and stageID
 */
static const struct adsp_otpc_boot_cfg adi_sc84x_boot_cfg[] = {
	/* Boot mode: the enabled modes, their sources and boot commands */
	SC84X_BOOT_MODE_CFG(SC84X_BOOTMODEDISABLE,
			    SC84X_BYTES(SC84X_BOOTMODEDISABLE_WORDS)),
	SC84X_BOOT_MODE_CFG(SC84X_BI(BI_FLASH_START),
			    SC84X_BYTES(BI_FLASH_START_WORDS)),
	SC84X_BOOT_MODE_CFG(SC84X_BI(BI_BOOT_CMD),
			    SC84X_BYTES(BI_BOOT_CMD_WORDS)),
	SC84X_BOOT_MODE_CFG(SC84X_BI(BI_ALT_BOOT),
			    SC84X_BYTES(BI_ALT_BOOT_WORDS)),
	/* benchmark_En and secBootHSMDis */
	SC84X_BOOT_MODE_CFG(SC84X_BI(BI_BENCHMARK_FASTCGU), sizeof(u16)),
	SC84X_BOOT_MODE_CFG(SC84X_BI(BI_DMCDEC_HSM) + sizeof(u16),
			    sizeof(u16)),
	/* Clocks: cgu0, cgu1, cdu and fastcguDis */
	SC84X_CGU_CFG(SC84X_BI(BI_CGU0), SC84X_BYTES(BI_CGU_WORDS)),
	SC84X_CGU_CFG(SC84X_BI(BI_BENCHMARK_FASTCGU) + sizeof(u16),
		      sizeof(u16)),
	/* DMC: dmcDis, dmcInv and dmcDecDis */
	SC84X_DMC_CFG(SC84X_BI(BI_DMC), sizeof(u32)),
	SC84X_DMC_CFG(SC84X_BI(BI_DMCDEC_HSM), sizeof(u16)),
	/* xSPI: the PHY and SRAM settings */
	SC84X_XSPI_CFG(SC84X_XSPI_PHY_CFG,
		       SC84X_BYTES(SC84X_XSPI_PHY_CFG_WORDS)),
	SC84X_XSPI_CFG(SC84X_XSPI1_PHY_CFG,
		       SC84X_BYTES(SC84X_XSPI1_PHY_CFG_WORDS)),
	SC84X_XSPI_CFG(SC84X_XSPI_SRAM_PHYTRAIN_CFG,
		       SC84X_BYTES(SC84X_XSPI_SRAM_PHYTRAIN_CFG_WORDS)),
	SC84X_XSPI_CFG(SC84X_XSPI_SRAM_CONFIG,
		       SC84X_BYTES(SC84X_XSPI_SRAM_CONFIG_WORDS)),
	SC84X_XSPI_CFG(SC84X_BI(BI_XSPI_SRAM), sizeof(u32)),
	/* Watchdog: the count, wdtDis and wdtResetEn */
	SC84X_WDT_CFG(SC84X_WATCHDOG_COUNT,
		      SC84X_BYTES(SC84X_WATCHDOG_COUNT_WORDS)),
	SC84X_WDT_CFG(SC84X_BI(BI_WDT), sizeof(u32)),
};

/* The family */

/* ROM_OTP_BASE_ADDR: the address at which the OTP is memory-mapped */
#define SC84X_OTP_ADDR			0x24000000
/* The oldest OTP library version that is accepted for the family */
#define SC84X_LIB_MIN_VERSION		ADSP_OTP_LIB_VERSION(0, 1, 0)

static_assert(offsetof(struct adsp_otpc_soc, soc) == 0);

const struct adsp_otpc_soc adi_sc84x_soc = {
	.soc = {
		.name		= "ADSP-SC84x",
		.id		= ADSP_OTP_SC84X_ID,
		.flags		= ADSP_OTP_SC84X_FLAG_EMU_KEY_BLANK |
				  ADSP_OTP_SC84X_FLAG_BOOT_MODE_UNCHECKED |
				  ADSP_OTP_SC84X_FLAG_CGU_UNCHECKED |
				  ADSP_OTP_SC84X_FLAG_DMC_UNCHECKED |
				  ADSP_OTP_SC84X_FLAG_PUBLIC_KEY_BLANK |
				  ADSP_OTP_SC84X_FLAG_XSPI_UNCHECKED |
				  ADSP_OTP_SC84X_FLAG_WDT_UNCHECKED,
		.fields		= adi_sc84x_otp_fields,
		.nfields	= ARRAY_SIZE(adi_sc84x_otp_fields),
		.size		= SC84X_OTP_SIZE,
		/* Each 16-bit half-word has its own ECC (HRM) */
		.write_size	= sizeof(u16),
		.guards		= adi_sc84x_otp_guards,
		.nguards	= ARRAY_SIZE(adi_sc84x_otp_guards),
		.ops		= &adsp_otpc_ops,
	},
	.otp_addr	= SC84X_OTP_ADDR,
	.lib_min_version = SC84X_LIB_MIN_VERSION,
	.boot_cfg	= adi_sc84x_boot_cfg,
	.nboot_cfg	= ARRAY_SIZE(adi_sc84x_boot_cfg),
	.public_keys = {
		.offset		= { SC84X_PUBLIC_KEY0, SC84X_PUBLIC_KEY1 },
		.bytes		= SC84X_BYTES(SC84X_PUBLIC_KEY0_WORDS),
		.disable_offset	= SC84X_BI(BI_PUBKEY_INV),
		.blank_flag	= ADSP_OTP_SC84X_FLAG_PUBLIC_KEY_BLANK,
	},
	.emu_keys = {
		.offset		= { SC84X_SECURE_EMU_KEY0,
				    SC84X_SECURE_EMU_KEY1 },
		.bytes		= SC84X_BYTES(SC84X_SECURE_EMU_KEY0_WORDS),
		.disable_offset	= SC84X_EMU_KEY_DISABLE,
		.blank_flag	= ADSP_OTP_SC84X_FLAG_EMU_KEY_BLANK,
	},
};
