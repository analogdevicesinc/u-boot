// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Tests for the ADI ADSP OTP driver: SoC families whose OTP is programmed
 * through an OTP library (adsp-otp-otpc.c, adsp-otp-sc59x.c,
 * adsp-otp-sc84x.c). The tests run on the emulated parts and the emulated
 * OTP library in drivers/misc/adsp-otpc-sandbox.c. Each test runs on the
 * ADSP-SC594 family, the ADSP-SC598 family and the ADSP-SC84x.
 *
 * The tests cover reading, the checks on the library that a buffer
 * carries, programming through the library and reading back, the counter,
 * the boot configuration that requires a flag, the lock rules, failures of
 * the controller, and a U-Boot that does not run in the secure state.
 *
 * test/dm/adsp_otp.c covers the buffer format and the generic rules, and
 * checks the SoC data of every device.
 *
 * Copyright 2026 Analog Devices Inc.
 */

#include <adsp_otp.h>
#include <adsp_otp_lib.h>
#include <dm.h>
#include <misc.h>
#include <asm/test.h>
#include <asm/unaligned.h>
#include <dm/test.h>
#include <linux/string.h>
#include <test/test.h>
#include <test/ut.h>

#include "../../drivers/misc/adsp-otp.h"
#include "adsp_otp.h"

/* The OTP word index of an offset, as "fuse read" and "fuse prog" use it */
#define WORD(offset)	((offset) / sizeof(u32))

/* A word of boot_info, which starts at @base */
#define BI(base, word)	((base) + (word) * sizeof(u32))

/* The fields that disable a key: any non-zero value in the half-word */
#define KEY0_DISABLE	BIT(0)
#define KEY1_DISABLE	BIT(16)

/* bootModeDisable: top byte of its word; bit n - 1 disables boot mode n */
#define BMD_BMODE(n)		BIT(24 + (n) - 1)
#define BMD_OUT_OF_RANGE	BIT(0)

/* ROM_BCMD_NOAUTO in a boot command */
#define BCMD_NOAUTO	BIT(6)

/* An ADSP-SC58x flag that these parts do not accept */
#define SC58X_ONLY_FLAG	ADSP_OTP_SC58X_FLAG_FSN_COPY

/* A boot configuration setting: its offset, a value, and its flag */
struct boot_cfg {
	u32 offset;
	u32 val;
	u32 flag;
};

/* ADSP-SC84x: boot_info at 0x25c */
#define SC84X_BI(word)	BI(0x25c, word)
static const struct boot_cfg sc84x_boot_cfg[] = {
	{ 0x34c, BMD_BMODE(1), ADSP_OTP_SC84X_FLAG_BOOT_MODE_UNCHECKED },
	{ SC84X_BI(8), 0x1000, ADSP_OTP_SC84X_FLAG_BOOT_MODE_UNCHECKED },
	{ SC84X_BI(10), 1, ADSP_OTP_SC84X_FLAG_BOOT_MODE_UNCHECKED },
	{ SC84X_BI(29), 1, ADSP_OTP_SC84X_FLAG_BOOT_MODE_UNCHECKED },
	{ SC84X_BI(31), BIT(0), ADSP_OTP_SC84X_FLAG_BOOT_MODE_UNCHECKED },
	{ SC84X_BI(32), BIT(16), ADSP_OTP_SC84X_FLAG_BOOT_MODE_UNCHECKED },
	{ SC84X_BI(0), 1, ADSP_OTP_SC84X_FLAG_CGU_UNCHECKED },
	{ SC84X_BI(6), 1, ADSP_OTP_SC84X_FLAG_CGU_UNCHECKED },
	{ SC84X_BI(31), BIT(16), ADSP_OTP_SC84X_FLAG_CGU_UNCHECKED },
	{ SC84X_BI(26), 1, ADSP_OTP_SC84X_FLAG_DMC_UNCHECKED },
	{ SC84X_BI(32), BIT(0), ADSP_OTP_SC84X_FLAG_DMC_UNCHECKED },
	{ 0x03c, 1, ADSP_OTP_SC84X_FLAG_XSPI_UNCHECKED },
	{ 0x1cc, 1, ADSP_OTP_SC84X_FLAG_XSPI_UNCHECKED },
	{ 0x350, 1, ADSP_OTP_SC84X_FLAG_XSPI_UNCHECKED },
	{ SC84X_BI(27), 1, ADSP_OTP_SC84X_FLAG_XSPI_UNCHECKED },
	{ 0x254, 100, ADSP_OTP_SC84X_FLAG_WDT_UNCHECKED },
	{ SC84X_BI(28), 1, ADSP_OTP_SC84X_FLAG_WDT_UNCHECKED },
};

/* ADSP-SC594 family: boot_info at 0x278 */
#define SC594_BI(word)	BI(0x278, word)
static const struct boot_cfg sc594_boot_cfg[] = {
	{ 0x340, BMD_BMODE(1), ADSP_OTP_SC59X_FLAG_BOOT_MODE_UNCHECKED },
	{ SC594_BI(4), 0x1000, ADSP_OTP_SC59X_FLAG_BOOT_MODE_UNCHECKED },
	{ SC594_BI(6), 1, ADSP_OTP_SC59X_FLAG_BOOT_MODE_UNCHECKED },
	{ SC594_BI(10), 1, ADSP_OTP_SC59X_FLAG_BOOT_MODE_UNCHECKED },
	{ SC594_BI(11), 1, ADSP_OTP_SC59X_FLAG_BOOT_MODE_UNCHECKED },
	{ SC594_BI(0), 1, ADSP_OTP_SC59X_FLAG_CGU_UNCHECKED },
	{ SC594_BI(3), 1, ADSP_OTP_SC59X_FLAG_CGU_UNCHECKED },
	{ SC594_BI(15), 1, ADSP_OTP_SC59X_FLAG_DMC_UNCHECKED },
	{ 0x344, 1, ADSP_OTP_SC59X_FLAG_DMC_UNCHECKED },
	{ 0x370, 1, ADSP_OTP_SC59X_FLAG_DMC_UNCHECKED },
};

/* ADSP-SC598 family: boot_info at 0x268 */
#define SC598_BI(word)	BI(0x268, word)
static const struct boot_cfg sc598_boot_cfg[] = {
	{ 0x340, BMD_BMODE(1), ADSP_OTP_SC59X_FLAG_BOOT_MODE_UNCHECKED },
	{ SC598_BI(4), 0x1000, ADSP_OTP_SC59X_FLAG_BOOT_MODE_UNCHECKED },
	{ SC598_BI(6), 1, ADSP_OTP_SC59X_FLAG_BOOT_MODE_UNCHECKED },
	{ SC598_BI(12), 1, ADSP_OTP_SC59X_FLAG_BOOT_MODE_UNCHECKED },
	{ SC598_BI(13), 1, ADSP_OTP_SC59X_FLAG_BOOT_MODE_UNCHECKED },
	{ SC598_BI(14), BIT(0), ADSP_OTP_SC59X_FLAG_BOOT_MODE_UNCHECKED },
	{ SC598_BI(14), BIT(16), ADSP_OTP_SC59X_FLAG_BOOT_MODE_UNCHECKED },
	{ SC598_BI(0), 1, ADSP_OTP_SC59X_FLAG_CGU_UNCHECKED },
	{ SC598_BI(3), 1, ADSP_OTP_SC59X_FLAG_CGU_UNCHECKED },
	{ SC598_BI(18), 1, ADSP_OTP_SC59X_FLAG_DMC_UNCHECKED },
	{ SC598_BI(19), 1, ADSP_OTP_SC59X_FLAG_DMC_UNCHECKED },
	{ 0x344, 1, ADSP_OTP_SC59X_FLAG_DMC_UNCHECKED },
	{ 0x370, 1, ADSP_OTP_SC59X_FLAG_DMC_UNCHECKED },
};

/**
 * struct part - the properties of a part that the tests use
 * @id: the emulated part
 * @node: its device tree node (arch/sandbox/dts/test.dts)
 * @soc_id: its buffer SoC id
 * @huk: offset of huk, a field of at least 16 bytes
 * @gp1: offset of gp1, a field of at least 40 bytes
 * @antiroll: offset of the counter
 * @counter_max: the highest value that the counter can be set to
 * @reserved: offset of a reserved word
 * @emu_key: offsets of the two debug keys
 * @emu_key_disable: offset of the word that disables them
 * @public_key: offsets of the two public keys
 * @public_key_inv: offset of the word that invalidates them
 * @bmd: offset of bootModeDisable
 * @otp_timing: offset of otpTiming
 * @emu_key_blank: the flag that allows locking with a blank debug key
 * @public_key_blank: the flag that allows locking without a public key
 * @all_boot_cfg: all the boot configuration flags
 * @lock_flags: any further flags that are required to lock a part that
 *	has only keys programmed
 * @boot_cfg: boot configuration settings
 * @nboot_cfg: number of entries in @boot_cfg
 */
struct part {
	enum sandbox_adsp_otpc_part id;
	const char *node;
	u32 soc_id;
	unsigned int huk;
	unsigned int gp1;
	unsigned int antiroll;
	u32 counter_max;
	unsigned int reserved;
	unsigned int emu_key[2];
	unsigned int emu_key_disable;
	unsigned int public_key[2];
	unsigned int public_key_inv;
	unsigned int bmd;
	unsigned int otp_timing;
	u32 emu_key_blank;
	u32 public_key_blank;
	u32 all_boot_cfg;
	u32 lock_flags;
	const struct boot_cfg *boot_cfg;
	unsigned int nboot_cfg;
};

#define SC59X_PART							\
	.huk = 0x05c,							\
	.gp1 = 0x300,							\
	.antiroll = 0x2c0,						\
	/* The highest rollback ID (HRM) */				\
	.counter_max = 31,						\
	.reserved = 0x15c,						\
	.emu_key = { 0x13c, 0x14c },					\
	.emu_key_disable = 0x1d4,					\
	.public_key = { 0x1d8, 0x218 },					\
	.bmd = 0x340,							\
	.otp_timing = 0x2bc,						\
	.emu_key_blank = ADSP_OTP_SC59X_FLAG_EMU_KEY_BLANK,		\
	.public_key_blank = ADSP_OTP_SC59X_FLAG_PUBLIC_KEY_BLANK,	\
	.all_boot_cfg = ADSP_OTP_SC59X_FLAG_BOOT_MODE_UNCHECKED |	\
			ADSP_OTP_SC59X_FLAG_CGU_UNCHECKED |		\
			ADSP_OTP_SC59X_FLAG_DMC_UNCHECKED

static const struct part parts[] = {
	[SANDBOX_ADSP_OTPC_SC84X] = {
		.id = SANDBOX_ADSP_OTPC_SC84X,
		.node = "adi-sc84x-otp@7010000",
		.soc_id = ADSP_OTP_SC84X_ID,
		.huk = 0x05c,
		.gp1 = 0x324,
		.antiroll = 0x2e4,
		/* No rollback limit is documented for the family */
		.counter_max = SANDBOX_ADSP_OTPC_COUNTER_MAX,
		.reserved = 0x17c,
		.emu_key = { 0x13c, 0x15c },
		.emu_key_disable = 0x1d0,
		.public_key = { 0x1d4, 0x214 },
		.public_key_inv = SC84X_BI(23),
		.bmd = 0x34c,
		.otp_timing = SC84X_BI(33),
		.emu_key_blank = ADSP_OTP_SC84X_FLAG_EMU_KEY_BLANK,
		.public_key_blank = ADSP_OTP_SC84X_FLAG_PUBLIC_KEY_BLANK,
		.all_boot_cfg = ADSP_OTP_SC84X_FLAG_BOOT_MODE_UNCHECKED |
				ADSP_OTP_SC84X_FLAG_CGU_UNCHECKED |
				ADSP_OTP_SC84X_FLAG_DMC_UNCHECKED |
				ADSP_OTP_SC84X_FLAG_XSPI_UNCHECKED |
				ADSP_OTP_SC84X_FLAG_WDT_UNCHECKED,
		.boot_cfg = sc84x_boot_cfg,
		.nboot_cfg = ARRAY_SIZE(sc84x_boot_cfg),
	},
	[SANDBOX_ADSP_OTPC_SC594] = {
		SC59X_PART,
		.id = SANDBOX_ADSP_OTPC_SC594,
		.node = "adi-sc594-otp@7020000",
		.soc_id = ADSP_OTP_SC594_ID,
		.public_key_inv = SC594_BI(12),
		/* Flash boot detects its device; see the autodetect test */
		.lock_flags = ADSP_OTP_SC594_FLAG_AUTODETECT_UNCHECKED,
		.boot_cfg = sc594_boot_cfg,
		.nboot_cfg = ARRAY_SIZE(sc594_boot_cfg),
	},
	[SANDBOX_ADSP_OTPC_SC598] = {
		SC59X_PART,
		.id = SANDBOX_ADSP_OTPC_SC598,
		.node = "adi-sc598-otp@7030000",
		.soc_id = ADSP_OTP_SC598_ID,
		.public_key_inv = SC598_BI(15),
		.boot_cfg = sc598_boot_cfg,
		.nboot_cfg = ARRAY_SIZE(sc598_boot_cfg),
	},
};

static const u8 test_key[16] = {
	0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08,
	0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f, 0x10,
};

static const void *buf_finish(const struct part *part, struct otp_buf *b,
			      u32 flags)
{
	return buf_finish_soc(b, part->soc_id, flags);
}

/* Start a buffer for a part, with the OTP library of the part as an entry */
static void buf_start(const struct part *part, struct otp_buf *b)
{
	u8 lib[SANDBOX_ADSP_OTPC_LIB_SIZE];

	buf_init(b);
	buf_entry(b, ADSP_OTP_ENTRY_LIBRARY, 0, lib,
		  sandbox_adsp_otpc_library(part->id, lib));
}

/* Set up a blank, open part and get its OTP device */
static int setup(struct unit_test_state *uts, const struct part *part,
		 struct udevice **devp)
{
	sandbox_adsp_otpc_init(part->id);
	ut_assertok(uclass_get_device_by_name(UCLASS_MISC, part->node, devp));
	ut_asserteq(part->soc_id, adsp_otp_get_soc(*devp)->id);

	return 0;
}

/* A test on one part */
typedef int (*part_test)(struct unit_test_state *uts, const struct part *part);

/* Run a test on every part */
static int run_on_every_part(struct unit_test_state *uts, part_test test)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(parts); i++)
		ut_assertok(test(uts, &parts[i]));

	return 0;
}

/* Whether the OTP of the part holds @data at @offset */
static bool holds(const struct part *part, unsigned int offset,
		  const void *data, unsigned int len)
{
	return !memcmp(sandbox_adsp_otpc_otp(part->id) + offset, data, len);
}

/* A valid buffer is programmed through its library and reads back */
static int test_write(struct unit_test_state *uts, const struct part *part)
{
	static const u8 blank[sizeof(test_key)];
	static const u8 half_word[] = { 0x01, 0x00 };
	struct udevice *dev;
	struct otp_buf b;
	unsigned int units;
	u8 rd[16];
	u32 val;

	ut_assertok(setup(uts, part, &dev));

	/* A blank part reads as blank */
	ut_asserteq(sizeof(rd), misc_read(dev, part->gp1, rd, sizeof(rd)));
	ut_asserteq_mem(blank, rd, sizeof(rd));

	buf_start(part, &b);
	buf_data(&b, part->huk, test_key, sizeof(test_key));
	buf_data(&b, part->gp1, test_key, sizeof(test_key));
	buf_counter(&b, part->antiroll, 3);
	ut_assertok(adsp_otp_write_buffer(dev, buf_finish(part, &b, 0)));

	ut_assert(holds(part, part->huk, test_key, sizeof(test_key)));
	ut_assert(holds(part, part->gp1, test_key, sizeof(test_key)));
	ut_asserteq(3, sandbox_adsp_otpc_count(part->id));
	/* Every 16-bit unit of the two keys was programmed, and three counts */
	ut_asserteq(2 * sizeof(test_key) / sizeof(u16) + 3,
		    sandbox_adsp_otpc_units(part->id));

	/* Reading needs no library: the OTP is read where it is mapped */
	ut_asserteq(sizeof(rd), misc_read(dev, part->gp1, rd, sizeof(rd)));
	ut_asserteq_mem(test_key, rd, sizeof(rd));
	ut_assertok(adsp_otp_read_word(dev, WORD(part->gp1), &val));
	ut_asserteq(get_unaligned_le32(test_key), val);
	ut_assertok(adsp_otp_read_word(dev, WORD(part->reserved), &val));
	ut_asserteq(0, val);
	/* ... and this also works after a reset */
	sandbox_adsp_otpc_reset(part->id);
	ut_asserteq(sizeof(rd), misc_read(dev, part->huk, rd, sizeof(rd)));
	ut_asserteq_mem(test_key, rd, sizeof(rd));

	/* Processing the same buffer again changes and programs nothing */
	units = sandbox_adsp_otpc_units(part->id);
	ut_assertok(adsp_otp_write_buffer(dev, buf_finish(part, &b, 0)));
	ut_asserteq(units, sandbox_adsp_otpc_units(part->id));

	/* A half-word can be added to a field later: one unit is programmed */
	buf_start(part, &b);
	buf_data(&b, part->gp1 + 0x12, half_word, sizeof(half_word));
	ut_assertok(adsp_otp_write_buffer(dev, buf_finish(part, &b, 0)));
	ut_assert(holds(part, part->gp1 + 0x12, half_word, sizeof(half_word)));
	ut_asserteq(units + 1, sandbox_adsp_otpc_units(part->id));

	/* A unit that is already programmed cannot be programmed again */
	buf_start(part, &b);
	buf_word(&b, part->gp1, 0xdead);
	ut_asserteq(-EEXIST,
		    adsp_otp_write_buffer(dev, buf_finish(part, &b, 0)));

	/* The counter only counts up, to the maximum the library reports */
	units = sandbox_adsp_otpc_units(part->id);
	buf_start(part, &b);
	buf_counter(&b, part->antiroll, 5);
	ut_assertok(adsp_otp_write_buffer(dev, buf_finish(part, &b, 0)));
	ut_asserteq(5, sandbox_adsp_otpc_count(part->id));
	ut_asserteq(units + 2, sandbox_adsp_otpc_units(part->id));
	buf_start(part, &b);
	buf_counter(&b, part->antiroll, 4);
	ut_asserteq(-EINVAL,
		    adsp_otp_write_buffer(dev, buf_finish(part, &b, 0)));
	buf_start(part, &b);
	buf_counter(&b, part->antiroll, part->counter_max + 1);
	ut_asserteq(-EINVAL,
		    adsp_otp_write_buffer(dev, buf_finish(part, &b, 0)));
	buf_start(part, &b);
	buf_counter(&b, part->antiroll, part->counter_max);
	ut_assertok(adsp_otp_write_buffer(dev, buf_finish(part, &b, 0)));
	ut_asserteq(part->counter_max, sandbox_adsp_otpc_count(part->id));

	/*
	 * A library is only used for the buffer that carries it. A single
	 * word, as "fuse prog" would program it, comes without a library
	 * and is therefore not programmed.
	 */
	units = sandbox_adsp_otpc_units(part->id);
	ut_asserteq(-ENOPKG,
		    adsp_otp_program_word(dev, WORD(part->gp1) + 8, 0xbeef));
	ut_asserteq(units, sandbox_adsp_otpc_units(part->id));
	ut_assertok(adsp_otp_read_word(dev, WORD(part->gp1) + 8, &val));
	ut_asserteq(0, val);

	return 0;
}

static int dm_test_adsp_otp_otpc_write(struct unit_test_state *uts)
{
	return run_on_every_part(uts, test_write);
}
DM_TEST(dm_test_adsp_otp_otpc_write, UTF_SCAN_FDT);

/* Buffers and flags for another SoC are rejected; a dry run programs nothing */
static int test_format(struct unit_test_state *uts, const struct part *part)
{
	struct udevice *dev;
	struct otp_buf b;

	ut_assertok(setup(uts, part, &dev));

	buf_start(part, &b);
	buf_data(&b, part->gp1, test_key, sizeof(test_key));
	ut_asserteq(-EINVAL,
		    adsp_otp_write_buffer(dev, buf_finish_soc(&b, ADSP_OTP_SC58X_ID,
							      0)));
	/* Neither ADSP-SC59x family accepts a buffer for the other */
	ut_asserteq(-EINVAL,
		    adsp_otp_write_buffer(dev,
					  buf_finish_soc(&b, part->soc_id ==
							 ADSP_OTP_SC598_ID ?
							 ADSP_OTP_SC594_ID :
							 ADSP_OTP_SC598_ID, 0)));
	ut_asserteq(-EINVAL,
		    adsp_otp_write_buffer(dev, buf_finish(part, &b,
							  SC58X_ONLY_FLAG)));

	buf_counter(&b, part->antiroll, 1);
	ut_assertok(adsp_otp_write_buffer(dev,
					  buf_finish(part, &b,
						     ADSP_OTP_BUF_FLAG_DRY_RUN)));
	ut_asserteq(0, sandbox_adsp_otpc_units(part->id));

	return 0;
}

static int dm_test_adsp_otp_otpc_format(struct unit_test_state *uts)
{
	return run_on_every_part(uts, test_format);
}
DM_TEST(dm_test_adsp_otp_otpc_format, UTF_SCAN_FDT);

/* Build a buffer with data for gp1 and @len bytes at @lib as its library */
static const void *buf_with_library(const struct part *part,
				    struct otp_buf *b, const void *lib,
				    unsigned int len)
{
	buf_init(b);
	buf_entry(b, ADSP_OTP_ENTRY_LIBRARY, 0, lib, len);
	buf_data(b, part->gp1, test_key, sizeof(test_key));

	return buf_finish(part, b, 0);
}

/* The OTP library carried by a buffer is checked before it is used */
static int test_library(struct unit_test_state *uts, const struct part *part)
{
	u8 lib[SANDBOX_ADSP_OTPC_LIB_SIZE];
	struct adsp_otp_lib_header *hdr = (void *)lib;
	const unsigned int size = sizeof(lib);
	struct udevice *dev;
	struct otp_buf b;

	ut_assertok(setup(uts, part, &dev));

	/* Without a library, nothing can be programmed */
	buf_init(&b);
	buf_data(&b, part->gp1, test_key, sizeof(test_key));
	ut_asserteq(-ENOPKG,
		    adsp_otp_write_buffer(dev, buf_finish(part, &b, 0)));

	/* Two library entries, and a library entry whose offset is not 0 */
	buf_start(part, &b);
	sandbox_adsp_otpc_library(part->id, lib);
	buf_entry(&b, ADSP_OTP_ENTRY_LIBRARY, 0, lib, size);
	ut_asserteq(-EINVAL,
		    adsp_otp_write_buffer(dev, buf_finish(part, &b, 0)));
	buf_init(&b);
	buf_entry(&b, ADSP_OTP_ENTRY_LIBRARY, sizeof(u32), lib, size);
	ut_asserteq(-EINVAL,
		    adsp_otp_write_buffer(dev, buf_finish(part, &b, 0)));

	/* Data that is not a library, and a truncated library */
	sandbox_adsp_otpc_library(part->id, lib);
	hdr->magic = cpu_to_le32(ADSP_OTP_BUF_MAGIC);
	ut_asserteq(-EINVAL,
		    adsp_otp_write_buffer(dev, buf_with_library(part, &b, lib,
								size)));
	sandbox_adsp_otpc_library(part->id, lib);
	ut_asserteq(-EINVAL,
		    adsp_otp_write_buffer(dev, buf_with_library(part, &b, lib,
								size - 4)));
	ut_asserteq(-EINVAL,
		    adsp_otp_write_buffer(dev, buf_with_library(part, &b, lib,
								sizeof(*hdr))));
	hdr->size = cpu_to_le32(size + 4);
	ut_asserteq(-EINVAL,
		    adsp_otp_write_buffer(dev, buf_with_library(part, &b, lib,
								size)));

	/* Another ABI major version; a later minor version is accepted */
	sandbox_adsp_otpc_library(part->id, lib);
	hdr->abi_major = cpu_to_le16(ADSP_OTP_LIB_ABI_MAJOR + 1);
	ut_asserteq(-EINVAL,
		    adsp_otp_write_buffer(dev, buf_with_library(part, &b, lib,
								size)));
	sandbox_adsp_otpc_library(part->id, lib);
	hdr->abi_minor = cpu_to_le16(ADSP_OTP_LIB_ABI_MINOR + 1);
	ut_assertok(adsp_otp_write_buffer(dev, buf_with_library(part, &b, lib,
								size)));
	ut_assertok(setup(uts, part, &dev));

	/* A library for another SoC family, or for another instruction set */
	sandbox_adsp_otpc_library(part->id, lib);
	hdr->soc_id = cpu_to_le32(ADSP_OTP_SC58X_ID);
	ut_asserteq(-EINVAL,
		    adsp_otp_write_buffer(dev, buf_with_library(part, &b, lib,
								size)));
	sandbox_adsp_otpc_library(part->id, lib);
	hdr->arch = cpu_to_le32(ADSP_OTP_LIB_ARCH_ARM64);
	ut_asserteq(-EINVAL,
		    adsp_otp_write_buffer(dev, buf_with_library(part, &b, lib,
								size)));

	/* A library that is older than the minimum version for the part */
	sandbox_adsp_otpc_library(part->id, lib);
	hdr->version = cpu_to_le32(ADSP_OTP_LIB_VERSION(0, 0, 1));
	ut_asserteq(-EINVAL,
		    adsp_otp_write_buffer(dev, buf_with_library(part, &b, lib,
								size)));

	/*
	 * A library whose build information does not lie within it, or
	 * leaves no room for code
	 */
	sandbox_adsp_otpc_library(part->id, lib);
	hdr->info_offset = cpu_to_le32(size + sizeof(u32));
	ut_asserteq(-EINVAL,
		    adsp_otp_write_buffer(dev, buf_with_library(part, &b, lib,
								size)));
	hdr->info_offset = cpu_to_le32(sizeof(*hdr));
	ut_asserteq(-EINVAL,
		    adsp_otp_write_buffer(dev, buf_with_library(part, &b, lib,
								size)));
	hdr->info_offset = cpu_to_le32(sizeof(*hdr) - sizeof(u32));
	ut_asserteq(-EINVAL,
		    adsp_otp_write_buffer(dev, buf_with_library(part, &b, lib,
								size)));
	hdr->info_offset = cpu_to_le32(size - sizeof(u16));
	ut_asserteq(-EINVAL,
		    adsp_otp_write_buffer(dev, buf_with_library(part, &b, lib,
								size)));

	/* A library whose init() refuses the driver, or omits a function */
	sandbox_adsp_otpc_library(part->id, lib);
	sandbox_adsp_otpc_inject(part->id, SANDBOX_ADSP_OTPC_LIB_REFUSES, 0);
	ut_asserteq(-EINVAL,
		    adsp_otp_write_buffer(dev, buf_with_library(part, &b, lib,
								size)));
	sandbox_adsp_otpc_inject(part->id, SANDBOX_ADSP_OTPC_LIB_INCOMPLETE, 0);
	ut_asserteq(-ENOSYS,
		    adsp_otp_write_buffer(dev, buf_with_library(part, &b, lib,
								size)));

	/* None of these programmed anything; the correct library does */
	ut_asserteq(0, sandbox_adsp_otpc_units(part->id));
	ut_assertok(adsp_otp_write_buffer(dev, buf_with_library(part, &b, lib,
								size)));
	ut_assert(holds(part, part->gp1, test_key, sizeof(test_key)));

	return 0;
}

static int dm_test_adsp_otp_otpc_library(struct unit_test_state *uts)
{
	return run_on_every_part(uts, test_library);
}
DM_TEST(dm_test_adsp_otp_otpc_library, UTF_SCAN_FDT);

/* Boot configuration is only programmed with the flag for its group */
static int test_boot_cfg(struct unit_test_state *uts, const struct part *part)
{
	struct udevice *dev;
	struct otp_buf b;
	unsigned int i, units;
	u32 val;

	ut_assertok(setup(uts, part, &dev));

	for (i = 0; i < part->nboot_cfg; i++) {
		const struct boot_cfg *cfg = &part->boot_cfg[i];

		buf_start(part, &b);
		buf_word(&b, cfg->offset, cfg->val);

		/* With every flag except its own, nothing is programmed */
		units = sandbox_adsp_otpc_units(part->id);
		ut_asserteq(-EPERM,
			    adsp_otp_write_buffer(dev,
						  buf_finish(part, &b,
							     part->all_boot_cfg &
							     ~cfg->flag)));
		ut_asserteq(units, sandbox_adsp_otpc_units(part->id));

		/* With its own flag, the setting is programmed */
		ut_assertok(adsp_otp_write_buffer(dev, buf_finish(part, &b,
								  cfg->flag)));
		ut_assertok(adsp_otp_read_word(dev, WORD(cfg->offset), &val));
		ut_asserteq(cfg->val, val & cfg->val);
	}

	/* Invalidating a key is not boot configuration */
	buf_start(part, &b);
	buf_word(&b, part->public_key_inv, KEY1_DISABLE);
	ut_assertok(adsp_otp_write_buffer(dev, buf_finish(part, &b, 0)));

	/* otpTiming is never written, and bootModeDisable is only one byte */
	buf_start(part, &b);
	buf_word(&b, part->otp_timing, 1);
	ut_asserteq(-EACCES,
		    adsp_otp_write_buffer(dev, buf_finish(part, &b,
							  part->all_boot_cfg)));
	buf_start(part, &b);
	buf_word(&b, part->bmd, BMD_OUT_OF_RANGE);
	ut_asserteq(-EINVAL,
		    adsp_otp_write_buffer(dev, buf_finish(part, &b,
							  part->all_boot_cfg)));

	return 0;
}

static int dm_test_adsp_otp_otpc_boot_cfg(struct unit_test_state *uts)
{
	return run_on_every_part(uts, test_boot_cfg);
}
DM_TEST(dm_test_adsp_otp_otpc_boot_cfg, UTF_SCAN_FDT);

/* The conditions for locking; once locked, nothing more is programmed */
static int test_lock(struct unit_test_state *uts, const struct part *part)
{
	const u32 lock = ADSP_OTP_BUF_FLAG_LOCK | part->lock_flags;
	const u32 dry_lock = lock | ADSP_OTP_BUF_FLAG_DRY_RUN;
	struct udevice *dev;
	struct otp_buf b;
	unsigned int units;

	ut_assertok(setup(uts, part, &dev));

	/* Locking requires a public key, unless the flag says none is used */
	buf_start(part, &b);
	buf_data(&b, part->emu_key[0], test_key, sizeof(test_key));
	ut_asserteq(-EPERM,
		    adsp_otp_write_buffer(dev, buf_finish(part, &b, lock)));
	ut_assertok(adsp_otp_write_buffer(dev,
					  buf_finish(part, &b, dry_lock |
						     part->public_key_blank)));

	/* A blank debug key is only accepted with its flag */
	buf_start(part, &b);
	buf_data(&b, part->public_key[0], test_key, sizeof(test_key));
	ut_asserteq(-EPERM,
		    adsp_otp_write_buffer(dev, buf_finish(part, &b, lock)));
	ut_assertok(adsp_otp_write_buffer(dev,
					  buf_finish(part, &b, dry_lock |
						     part->emu_key_blank)));

	/* If only the second debug key is disabled, the first is loaded */
	buf_word(&b, part->emu_key_disable, KEY1_DISABLE);
	ut_asserteq(-EPERM,
		    adsp_otp_write_buffer(dev, buf_finish(part, &b, lock)));

	/* If the first debug key is disabled, the second is the debug key */
	buf_start(part, &b);
	buf_data(&b, part->public_key[0], test_key, sizeof(test_key));
	buf_data(&b, part->emu_key[0], test_key, sizeof(test_key));
	buf_word(&b, part->emu_key_disable, KEY0_DISABLE);
	ut_asserteq(-EPERM,
		    adsp_otp_write_buffer(dev, buf_finish(part, &b, lock)));
	buf_data(&b, part->emu_key[1], test_key, sizeof(test_key));
	ut_assertok(adsp_otp_write_buffer(dev, buf_finish(part, &b, dry_lock)));

	/* If both are disabled, no debug key is loaded, so none can be blank */
	buf_start(part, &b);
	buf_data(&b, part->public_key[0], test_key, sizeof(test_key));
	buf_word(&b, part->emu_key_disable, KEY0_DISABLE | KEY1_DISABLE);
	ut_assertok(adsp_otp_write_buffer(dev, buf_finish(part, &b, dry_lock)));

	/* If the first public key is invalidated, the second is used */
	buf_start(part, &b);
	buf_data(&b, part->public_key[0], test_key, sizeof(test_key));
	buf_data(&b, part->emu_key[0], test_key, sizeof(test_key));
	buf_word(&b, part->public_key_inv, KEY0_DISABLE);
	ut_asserteq(-EPERM,
		    adsp_otp_write_buffer(dev, buf_finish(part, &b, lock)));
	buf_data(&b, part->public_key[1], test_key, sizeof(test_key));
	ut_assertok(adsp_otp_write_buffer(dev, buf_finish(part, &b, dry_lock)));
	buf_word(&b, part->public_key_inv, KEY0_DISABLE | KEY1_DISABLE);
	ut_asserteq(-EPERM,
		    adsp_otp_write_buffer(dev, buf_finish(part, &b, lock)));

	ut_asserteq(0, sandbox_adsp_otpc_units(part->id));

	/* A public key and a debug key are programmed, then the lock */
	buf_start(part, &b);
	buf_data(&b, part->public_key[0], test_key, sizeof(test_key));
	buf_data(&b, part->emu_key[0], test_key, sizeof(test_key));
	ut_assertok(adsp_otp_write_buffer(dev, buf_finish(part, &b, lock)));
	ut_assert(holds(part, part->public_key[0], test_key,
			sizeof(test_key)));
	units = sandbox_adsp_otpc_units(part->id);
	ut_asserteq(2 * sizeof(test_key) / sizeof(u16) + 1, units);

	/* While the lock is pending, nothing more can be programmed */
	buf_start(part, &b);
	buf_word(&b, part->gp1, 1);
	ut_asserteq(-EROFS,
		    adsp_otp_write_buffer(dev, buf_finish(part, &b, 0)));

	/* After a reset the part is locked; detecting this needs no library */
	sandbox_adsp_otpc_reset(part->id);
	ut_asserteq(-EROFS,
		    adsp_otp_write_buffer(dev, buf_finish(part, &b, 0)));
	ut_asserteq(-EROFS, adsp_otp_program_word(dev, WORD(part->gp1), 1));
	ut_asserteq(units, sandbox_adsp_otpc_units(part->id));

	/* A lock that is programmed but does not read back is an error */
	ut_assertok(setup(uts, part, &dev));
	sandbox_adsp_otpc_inject(part->id, SANDBOX_ADSP_OTPC_LEAKY,
				 SANDBOX_ADSP_OTPC_AT_LOCK);
	buf_start(part, &b);
	buf_data(&b, part->public_key[0], test_key, sizeof(test_key));
	buf_data(&b, part->emu_key[0], test_key, sizeof(test_key));
	ut_asserteq(-EIO, adsp_otp_write_buffer(dev, buf_finish(part, &b, lock)));

	return 0;
}

static int dm_test_adsp_otp_otpc_lock(struct unit_test_state *uts)
{
	return run_on_every_part(uts, test_lock);
}
DM_TEST(dm_test_adsp_otp_otpc_lock, UTF_SCAN_FDT);

/*
 * ADSP-SC594 family, anomaly 20000110: a locked part must not detect its
 * flash device automatically. The ADSP-SC598 family has no such rule.
 */
static int dm_test_adsp_otp_otpc_autodetect(struct unit_test_state *uts)
{
	const u32 boot_mode = ADSP_OTP_SC59X_FLAG_BOOT_MODE_UNCHECKED;
	const u32 dry_lock = ADSP_OTP_BUF_FLAG_LOCK | ADSP_OTP_BUF_FLAG_DRY_RUN;
	const struct part *sc594 = &parts[SANDBOX_ADSP_OTPC_SC594];
	const struct part *sc598 = &parts[SANDBOX_ADSP_OTPC_SC598];
	struct udevice *dev;
	struct otp_buf b;

	ut_assertok(setup(uts, sc594, &dev));

	buf_start(sc594, &b);
	buf_data(&b, sc594->public_key[0], test_key, sizeof(test_key));
	buf_data(&b, sc594->emu_key[0], test_key, sizeof(test_key));
	ut_asserteq(-EPERM,
		    adsp_otp_write_buffer(dev, buf_finish(sc594, &b, dry_lock)));
	ut_assertok(adsp_otp_write_buffer(dev,
					  buf_finish(sc594, &b, dry_lock |
						     ADSP_OTP_SC594_FLAG_AUTODETECT_UNCHECKED)));

	/* Detection is disabled for SPI flash boot only */
	buf_word(&b, SC594_BI(5), BCMD_NOAUTO);
	ut_asserteq(-EPERM,
		    adsp_otp_write_buffer(dev, buf_finish(sc594, &b, dry_lock |
							  boot_mode)));
	/* OSPI flash boot is disabled */
	buf_word(&b, sc594->bmd, BMD_BMODE(5));
	ut_assertok(adsp_otp_write_buffer(dev, buf_finish(sc594, &b, dry_lock |
							  boot_mode)));

	/* The same with the two boot modes exchanged */
	buf_start(sc594, &b);
	buf_data(&b, sc594->public_key[0], test_key, sizeof(test_key));
	buf_data(&b, sc594->emu_key[0], test_key, sizeof(test_key));
	buf_word(&b, sc594->bmd, BMD_BMODE(1));
	ut_asserteq(-EPERM,
		    adsp_otp_write_buffer(dev, buf_finish(sc594, &b, dry_lock |
							  boot_mode)));
	buf_word(&b, SC594_BI(9), BCMD_NOAUTO);
	ut_assertok(adsp_otp_write_buffer(dev, buf_finish(sc594, &b, dry_lock |
							  boot_mode)));

	/* The rule only applies to locking */
	buf_start(sc594, &b);
	buf_word(&b, sc594->gp1, 1);
	ut_assertok(adsp_otp_write_buffer(dev, buf_finish(sc594, &b, 0)));

	ut_assertok(setup(uts, sc598, &dev));
	buf_start(sc598, &b);
	buf_data(&b, sc598->public_key[0], test_key, sizeof(test_key));
	buf_data(&b, sc598->emu_key[0], test_key, sizeof(test_key));
	ut_assertok(adsp_otp_write_buffer(dev, buf_finish(sc598, &b, dry_lock)));
	ut_asserteq(-EINVAL,
		    adsp_otp_write_buffer(dev,
					  buf_finish(sc598, &b, dry_lock |
						     ADSP_OTP_SC594_FLAG_AUTODETECT_UNCHECKED)));

	return 0;
}
DM_TEST(dm_test_adsp_otp_otpc_autodetect, UTF_SCAN_FDT);

/* Failures of the controller are always reported */
static int test_faults(struct unit_test_state *uts, const struct part *part)
{
	struct udevice *dev;
	struct otp_buf b;
	u8 rd[16];
	u32 val;

	ut_assertok(setup(uts, part, &dev));

	/*
	 * A unit that is programmed but reads as blank: the field does not
	 * read back correctly, and programming stops before the next field
	 */
	sandbox_adsp_otpc_inject(part->id, SANDBOX_ADSP_OTPC_LEAKY,
				 part->huk + 2);
	buf_start(part, &b);
	buf_data(&b, part->huk, test_key, sizeof(test_key));
	buf_data(&b, part->gp1, test_key, sizeof(test_key));
	ut_asserteq(-EIO, adsp_otp_write_buffer(dev, buf_finish(part, &b, 0)));
	ut_assertok(adsp_otp_read_word(dev, WORD(part->gp1), &val));
	ut_asserteq(0, val);
	/* The same applies to a counter that does not advance */
	ut_assertok(setup(uts, part, &dev));
	sandbox_adsp_otpc_inject(part->id, SANDBOX_ADSP_OTPC_LEAKY,
				 SANDBOX_ADSP_OTPC_AT_COUNTER);
	buf_start(part, &b);
	buf_counter(&b, part->antiroll, 1);
	ut_asserteq(-EIO, adsp_otp_write_buffer(dev, buf_finish(part, &b, 0)));

	/* The library reports a failure of the controller */
	ut_assertok(setup(uts, part, &dev));
	sandbox_adsp_otpc_inject(part->id, SANDBOX_ADSP_OTPC_PMC_FAIL, part->gp1);
	buf_start(part, &b);
	buf_data(&b, part->gp1, test_key, sizeof(test_key));
	ut_asserteq(-EIO, adsp_otp_write_buffer(dev, buf_finish(part, &b, 0)));
	/* Reading and programming still work afterwards */
	ut_assertok(adsp_otp_read_word(dev, WORD(part->gp1), &val));
	ut_asserteq(0, val);
	ut_assertok(adsp_otp_write_buffer(dev, buf_finish(part, &b, 0)));
	ut_asserteq(sizeof(rd), misc_read(dev, part->gp1, rd, sizeof(rd)));
	ut_asserteq_mem(test_key, rd, sizeof(rd));

	/* The library reports a timeout, for the counter and for the lock */
	ut_assertok(setup(uts, part, &dev));
	sandbox_adsp_otpc_inject(part->id, SANDBOX_ADSP_OTPC_PMC_HANG,
				 SANDBOX_ADSP_OTPC_AT_COUNTER);
	buf_start(part, &b);
	buf_counter(&b, part->antiroll, 1);
	ut_asserteq(-ETIMEDOUT,
		    adsp_otp_write_buffer(dev, buf_finish(part, &b, 0)));
	sandbox_adsp_otpc_inject(part->id, SANDBOX_ADSP_OTPC_PMC_HANG,
				 SANDBOX_ADSP_OTPC_AT_LOCK);
	buf_start(part, &b);
	ut_asserteq(-ETIMEDOUT,
		    adsp_otp_write_buffer(dev,
					  buf_finish(part, &b,
						     ADSP_OTP_BUF_FLAG_LOCK |
						     part->lock_flags |
						     part->emu_key_blank |
						     part->public_key_blank)));

	/* The library reports a busy controller: nothing is programmed */
	ut_assertok(setup(uts, part, &dev));
	sandbox_adsp_otpc_inject(part->id, SANDBOX_ADSP_OTPC_PMC_BUSY, 0);
	buf_start(part, &b);
	buf_data(&b, part->gp1, test_key, sizeof(test_key));
	ut_asserteq(-EBUSY, adsp_otp_write_buffer(dev, buf_finish(part, &b, 0)));
	ut_asserteq(0, sandbox_adsp_otpc_units(part->id));

	/*
	 * An error while reading, without and with a library, does not
	 * affect the next read
	 */
	ut_assertok(setup(uts, part, &dev));
	sandbox_adsp_otpc_inject(part->id, SANDBOX_ADSP_OTPC_READ_ERROR,
				 part->gp1);
	ut_asserteq(-EIO, adsp_otp_read_word(dev, WORD(part->gp1), &val));
	ut_assertok(adsp_otp_read_word(dev, WORD(part->gp1), &val));
	ut_assertok(setup(uts, part, &dev));
	sandbox_adsp_otpc_inject(part->id, SANDBOX_ADSP_OTPC_READ_ERROR,
				 part->gp1);
	ut_asserteq(-EIO, adsp_otp_write_buffer(dev, buf_finish(part, &b, 0)));
	ut_assertok(adsp_otp_write_buffer(dev, buf_finish(part, &b, 0)));
	/* ... and the same applies when the lock or the counter is read */
	ut_assertok(setup(uts, part, &dev));
	sandbox_adsp_otpc_inject(part->id, SANDBOX_ADSP_OTPC_READ_ERROR,
				 SANDBOX_ADSP_OTPC_AT_LOCK);
	ut_asserteq(-EIO, adsp_otp_write_buffer(dev, buf_finish(part, &b, 0)));
	sandbox_adsp_otpc_inject(part->id, SANDBOX_ADSP_OTPC_READ_ERROR,
				 SANDBOX_ADSP_OTPC_AT_COUNTER);
	buf_start(part, &b);
	buf_counter(&b, part->antiroll, 1);
	ut_asserteq(-EIO, adsp_otp_write_buffer(dev, buf_finish(part, &b, 0)));
	ut_asserteq(0, sandbox_adsp_otpc_units(part->id));

	/* An error left by an earlier access is not reported either */
	sandbox_adsp_otpc_inject(part->id, SANDBOX_ADSP_OTPC_STALE_ERROR, 0);
	ut_assertok(adsp_otp_read_word(dev, WORD(part->gp1), &val));

	/* The OTP is not read while the controller is not in read mode */
	sandbox_adsp_otpc_inject(part->id, SANDBOX_ADSP_OTPC_NOT_READ_MODE, 0);
	ut_asserteq(-EIO, adsp_otp_read_word(dev, WORD(part->gp1), &val));

	return 0;
}

static int dm_test_adsp_otp_otpc_faults(struct unit_test_state *uts)
{
	return run_on_every_part(uts, test_faults);
}
DM_TEST(dm_test_adsp_otp_otpc_faults, UTF_SCAN_FDT);

/* If the OTP cannot be accessed, the OTP device does not probe */
static int test_non_secure(struct unit_test_state *uts,
			   const struct part *part)
{
	struct udevice *dev;
	int ret;

	sandbox_adsp_otpc_init(part->id);

	sandbox_adsp_otpc_set_secure(false);
	ret = uclass_get_device_by_name(UCLASS_MISC, part->node, &dev);
	sandbox_adsp_otpc_set_secure(true);
	ut_asserteq(-EPERM, ret);

	ut_assertok(uclass_get_device_by_name(UCLASS_MISC, part->node, &dev));

	return 0;
}

static int dm_test_adsp_otp_otpc_non_secure(struct unit_test_state *uts)
{
	return run_on_every_part(uts, test_non_secure);
}
DM_TEST(dm_test_adsp_otp_otpc_non_secure, UTF_SCAN_FDT);
