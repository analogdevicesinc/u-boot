// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * ADI ADSP OTP driver: SoC families whose OTP is programmed through an
 * OTP library, the ADSP-SC59x and the ADSP-SC84x.
 *
 * These parts are programmed through their OTP controller (OTPC), and the
 * programming procedure is not published: the Hardware Reference Manuals
 * refer to the OTP service of Analog Devices' system services (CCES,
 * services/otp), which is distributed as a binary. The boot ROM cannot be
 * used instead: its programming functions are not published for these
 * parts, and on the ADSP-SC594 family they must not be used (anomaly
 * 20000129).
 *
 * The driver therefore does not program these parts itself. Programming
 * is done by an OTP library: a small position-independent binary supplied
 * by Analog Devices. The library is carried in the buffer that is passed
 * to "fuse writebuff" (an ADSP_OTP_ENTRY_LIBRARY entry) and implements the
 * interface in include/adsp_otp_lib.h. While a library is loaded, all OTP
 * access goes through it: reading, programming, the anti-rollback
 * counter, locking, and reporting whether the lock has been programmed.
 * The driver keeps the rules that decide what may be programmed, and
 * verifies the result by reading it back.
 *
 * A library is only used for the buffer that carries it
 * (adsp_otpc_load_library()). The driver checks its header (magic, SoC
 * family, instruction set, ABI version, library version and size),
 * copies it out of the buffer into memory of its own, and calls its
 * init() function, which is located directly after the header and
 * returns the library's other functions. The library is unloaded when
 * the buffer has been processed. The driver does not authenticate the
 * library, which runs with the same privileges as U-Boot, so only
 * libraries supplied by Analog Devices should be used.
 *
 * Without a library (for example for "fuse read"), the OTP is read where
 * it is memory-mapped. This requires the OTPC to be in read mode
 * (OTPC_CTL.READMODE); otherwise the driver does not read. Nothing can be
 * programmed without a library, so "fuse prog" is not supported on these
 * parts.
 *
 * Sources: the registers used here are defined in the CCES device headers
 * (sys/ADSP-SC594.h, sys/ADSP-SC598.h, sys/ADSP-SC84x.h). OTPC_STAT and
 * OTPC_SECU_STATE are also described in the Hardware Reference Manuals.
 *
 * The rules (adsp_otpc_check()):
 *  - Boot configuration. The boot ROM applies it on every boot, and the
 *    driver cannot tell whether a setting works. Each group of settings
 *    (struct adsp_otpc_boot_cfg) is therefore refused unless the request
 *    carries the flag that allows the group to be programmed.
 *  - Locking requires the key that secure boot will authenticate with:
 *    the first public key that has not been invalidated must be
 *    programmed, unless a flag states that secure boot does not use one.
 *  - Locking requires a debug key: the secure emulation key that the boot
 *    ROM would load must not be blank, unless a flag allows it. A blank
 *    key is a debug key of all zeros, which is what debuggers present by
 *    default.
 *  - The anti-rollback counter cannot be set higher than the maximum that
 *    the library reports.
 *
 * Copyright 2026 Analog Devices Inc.
 */

#include <cpu_func.h>
#include <dm.h>
#include <errno.h>
#include <malloc.h>
#include <time.h>
#include <asm/cache.h>
#include <asm/io.h>
#include <dm/device_compat.h>
#include <dm/devres.h>
#include <dm/read.h>
#include <linux/bitfield.h>
#include <linux/bitops.h>
#include <linux/build_bug.h>
#include <linux/kernel.h>
#include <linux/string.h>
#include <u-boot/schedule.h>
#if IS_ENABLED(CONFIG_ARM64)
#include <asm/system.h>
#endif

#include "adsp-otp-otpc.h"

/* The OTPC and the OTP */

/* Registers, by their names in the CCES device headers (OTPC_<NAME>) */
#define OTPC_CTL		0x00
#define OTPC_CTL_READMODE	BIT(0)
#define OTPC_STAT		0x04
#define OTPC_STAT_ADDRERR	GENMASK(14, 13)
#define OTPC_SECU_STATE		0x2c
#define OTPC_SECU_PARTLOCK	GENMASK(1, 0)
#define OTPC_SECU_OPEN		0
#define OTPC_SECU_LOCKED	1

#define OTPC_REGS_SIZE		0x100
/*
 * Size of the memory-mapped OTP: the OTP area and the space for its copies
 * (ROM_OTP_offset1 to ROM_OTP_offset3)
 */
#define OTPC_OTP_SIZE		0x2000

/* The fields that disable a key: any non-zero value in the half-word */
#define OTPC_KEY0_DISABLE	GENMASK(15, 0)
#define OTPC_KEY1_DISABLE	GENMASK(31, 16)

/* The instruction set that an OTP library must be built for to run here */
#if IS_ENABLED(CONFIG_SANDBOX)
#define OTPC_LIB_ARCH		SANDBOX_ADSP_OTP_LIB_ARCH
#elif IS_ENABLED(CONFIG_ARM64)
#define OTPC_LIB_ARCH		ADSP_OTP_LIB_ARCH_ARM64
#else
#define OTPC_LIB_ARCH		ADSP_OTP_LIB_ARCH_ARM
#endif

/**
 * struct adsp_otpc_lib - a loaded OTP library
 * @code: the copy of the library that is executed
 * @ops: the functions of the library
 * @info: the information returned by its init()
 * @ctx: the context that is passed to its functions
 */
struct adsp_otpc_lib {
	void *code;
	struct adsp_otp_lib_ops ops;
	struct adsp_otp_lib_info info;
	struct adsp_otp_lib_ctx ctx;
};

/**
 * struct adsp_otpc - state
 * @regs: OTPC registers
 * @regs_addr: their address
 * @otp: the OTP, where it is memory-mapped
 * @lib: the OTP library of the buffer being processed, or NULL
 */
struct adsp_otpc {
	void __iomem *regs;
	phys_addr_t regs_addr;
	void __iomem *otp;
	struct adsp_otpc_lib *lib;
};

static const struct adsp_otpc_soc *to_otpc_soc(struct udevice *dev)
{
	return container_of(adsp_otp_get_soc(dev), struct adsp_otpc_soc, soc);
}

static u32 adsp_otpc_readl(const struct adsp_otpc *otpc, unsigned int reg)
{
	if (IS_ENABLED(CONFIG_SANDBOX))
		return sandbox_adsp_otpc_read(otpc->regs_addr + reg);

	return readl(otpc->regs + reg);
}

/* The word of the OTP at byte @offset */
static u32 adsp_otpc_read_otp(const struct adsp_otpc *otpc, unsigned int offset)
{
	if (IS_ENABLED(CONFIG_SANDBOX))
		return sandbox_adsp_otpc_read_otp(otpc->regs_addr, offset);

	return readl(otpc->otp + offset);
}

/* The OTP library */

/* Callbacks for struct adsp_otp_lib_ctx: the time, and watchdog servicing */
static u32 adsp_otpc_lib_time_ms(void)
{
	return get_timer(0);
}

static void adsp_otpc_lib_idle(void)
{
	schedule();
}

/*
 * Convert the result of a library function to an errno, and report a
 * failure: @action and @target name what the function was doing. For a
 * failure of the OTPC, the library reports the offset and the status
 * registers, which are printed here.
 */
static int adsp_otpc_lib_result(struct udevice *dev, const char *action,
				const char *target, int result)
{
	const struct adsp_otpc *otpc = adsp_otp_soc_priv(dev);
	const struct adsp_otp_lib_failure *failure = &otpc->lib->ctx.failure;
	int ret;

	switch (result) {
	case ADSP_OTP_LIB_OK:
		return 0;
	case ADSP_OTP_LIB_ERR_BUSY:
		ret = -EBUSY;
		break;
	case ADSP_OTP_LIB_ERR_TIMEOUT:
		ret = -ETIMEDOUT;
		break;
	case ADSP_OTP_LIB_ERR_IO:
		ret = -EIO;
		break;
	case ADSP_OTP_LIB_ERR_RANGE:
		dev_err(dev, "%s %s: an offset or a value is out of range for the OTP library, or the OTP holds a value that the library cannot work with\n",
			action, target);
		return -ERANGE;
	case ADSP_OTP_LIB_ERR_ABI:
		dev_err(dev, "%s %s: the OTP library does not support the ABI of this driver\n",
			action, target);
		return -EINVAL;
	default:
		dev_err(dev, "%s %s: the OTP library returned error %d\n",
			action, target, result);
		return -EINVAL;
	}

	dev_err(dev, "%s %s: the OTP controller %s at 0x%03x (OTPC_STAT 0x%x, OTPC_PMC_STAT 0x%x)\n",
		action, target,
		ret == -EBUSY ? "is busy" :
		ret == -ETIMEDOUT ? "does not finish" : "reports an error",
		failure->offset, failure->otpc_stat, failure->pmc_stat);

	return ret;
}

/* init() is the first code after the header */
static_assert(sizeof(struct adsp_otp_lib_header) == ADSP_OTP_LIB_INIT_OFFSET);

/* Check that @lib (@size bytes) is an OTP library that this driver can use */
static int adsp_otpc_check_library(struct udevice *dev, const u8 *lib,
				   unsigned int size)
{
	const struct adsp_otpc_soc *soc = to_otpc_soc(dev);
	struct adsp_otp_lib_header hdr;
	u32 version, info_offset;

	if (size <= sizeof(hdr) || size % sizeof(u32)) {
		dev_err(dev, "bad OTP library size %u\n", size);
		return -EINVAL;
	}
	memcpy(&hdr, lib, sizeof(hdr));
	version = le32_to_cpu(hdr.version);
	info_offset = le32_to_cpu(hdr.info_offset);

	if (le32_to_cpu(hdr.magic) != ADSP_OTP_LIB_MAGIC) {
		dev_err(dev, "not an OTP library (bad magic)\n");
		return -EINVAL;
	}
	if (le16_to_cpu(hdr.abi_major) != ADSP_OTP_LIB_ABI_MAJOR) {
		dev_err(dev, "the OTP library has ABI %u.%u, not %u.x\n",
			le16_to_cpu(hdr.abi_major), le16_to_cpu(hdr.abi_minor),
			ADSP_OTP_LIB_ABI_MAJOR);
		return -EINVAL;
	}
	if (le32_to_cpu(hdr.soc_id) != soc->soc.id) {
		dev_err(dev, "the OTP library is for SoC id 0x%08x, not the %s (0x%08x)\n",
			le32_to_cpu(hdr.soc_id), soc->soc.name, soc->soc.id);
		return -EINVAL;
	}
	if (le32_to_cpu(hdr.arch) != OTPC_LIB_ARCH) {
		dev_err(dev, "the OTP library is built for another instruction set (%u, not %u)\n",
			le32_to_cpu(hdr.arch), OTPC_LIB_ARCH);
		return -EINVAL;
	}
	if (le32_to_cpu(hdr.size) != size) {
		dev_err(dev, "the OTP library is %u bytes, but its header says %u\n",
			size, le32_to_cpu(hdr.size));
		return -EINVAL;
	}
	/*
	 * The build information is only checked to lie within the library,
	 * after code
	 */
	if (info_offset <= sizeof(hdr) || info_offset > size ||
	    info_offset % sizeof(u32)) {
		dev_err(dev, "the OTP library has its build information at a bad offset (%u)\n",
			info_offset);
		return -EINVAL;
	}
	if (version < soc->lib_min_version) {
		dev_err(dev, "OTP library %u.%u.%u is older than %u.%u.%u, the minimum for the %s\n",
			version >> 16, (version >> 8) & 0xff, version & 0xff,
			soc->lib_min_version >> 16,
			(soc->lib_min_version >> 8) & 0xff,
			soc->lib_min_version & 0xff, soc->soc.name);
		return -EINVAL;
	}

	return 0;
}

void adsp_otpc_unload_library(struct udevice *dev)
{
	struct adsp_otpc *otpc = adsp_otp_soc_priv(dev);

	if (!otpc->lib)
		return;

	free(otpc->lib->code);
	free(otpc->lib);
	otpc->lib = NULL;
}

/*
 * Load the OTP library carried by a buffer: check it, copy it to memory
 * that it can be executed from, and call its init() to obtain its
 * functions. The library is not executed in place, because the alignment
 * of the buffer, and therefore of the library within it, is not known.
 * The copy is aligned to a cache line, which meets the 8-byte alignment
 * that a library requires.
 */
int adsp_otpc_load_library(struct udevice *dev, const void *buf,
			   unsigned int size)
{
	struct adsp_otpc *otpc = adsp_otp_soc_priv(dev);
	adsp_otp_lib_init_fn *init;
	struct adsp_otpc_lib *lib;
	int ret;

	adsp_otpc_unload_library(dev);

	ret = adsp_otpc_check_library(dev, buf, size);
	if (ret)
		return ret;

	lib = calloc(1, sizeof(*lib));
	if (!lib)
		return -ENOMEM;
	otpc->lib = lib;

	if (IS_ENABLED(CONFIG_SANDBOX)) {
		init = sandbox_adsp_otp_lib_init;
	} else {
		unsigned int mapped = ALIGN(size, ARCH_DMA_MINALIGN);

		lib->code = memalign(ARCH_DMA_MINALIGN, mapped);
		if (!lib->code) {
			ret = -ENOMEM;
			goto err;
		}
		memcpy(lib->code, buf, size);
		/* Write the copy to memory, and drop stale instructions */
		flush_cache((ulong)lib->code, mapped);
		invalidate_icache_all();
		init = (adsp_otp_lib_init_fn *)(lib->code +
						ADSP_OTP_LIB_INIT_OFFSET);
	}

	lib->ctx.abi_major = ADSP_OTP_LIB_ABI_MAJOR;
	lib->ctx.abi_minor = ADSP_OTP_LIB_ABI_MINOR;
	lib->ctx.otpc = otpc->regs;
	lib->ctx.otp = otpc->otp;
	lib->ctx.time_ms = adsp_otpc_lib_time_ms;
	lib->ctx.idle = adsp_otpc_lib_idle;

	ret = adsp_otpc_lib_result(dev, "initialising", "the OTP library",
				   init(&lib->ctx, &lib->ops, &lib->info));
	if (ret)
		goto err;

	/* All functions of ABI minor version 0 are required */
	if (!lib->ops.read || !lib->ops.program || !lib->ops.counter_read ||
	    !lib->ops.counter_program || !lib->ops.lock ||
	    !lib->ops.lock_state) {
		dev_err(dev, "the OTP library does not provide all required functions\n");
		ret = -ENOSYS;
		goto err;
	}

	return 0;

err:
	adsp_otpc_unload_library(dev);

	return ret;
}

/*
 * Return the loaded library. If there is none, print an error that names
 * @what, the operation that requires it, and return NULL.
 */
static struct adsp_otpc_lib *adsp_otpc_lib(struct udevice *dev,
					   const char *what)
{
	const struct adsp_otpc *otpc = adsp_otp_soc_priv(dev);

	if (!otpc->lib)
		dev_err(dev, "%s requires the OTP library for the %s, which is supplied in a buffer: use fuse writebuff\n",
			what, adsp_otp_get_soc(dev)->name);

	return otpc->lib;
}

/* Reading */

/*
 * Read the OTP where it is memory-mapped. This requires the OTPC to be in
 * read mode; otherwise nothing is read. The OTPC reports an address that
 * it does not accept in OTPC_STAT.ADDRERR.
 */
static int adsp_otpc_read_mapped(struct udevice *dev, unsigned int offset,
				 u32 *data, unsigned int words)
{
	const struct adsp_otpc *otpc = adsp_otp_soc_priv(dev);
	u32 before = adsp_otpc_readl(otpc, OTPC_STAT) & OTPC_STAT_ADDRERR;
	unsigned int i;

	if (!(adsp_otpc_readl(otpc, OTPC_CTL) & OTPC_CTL_READMODE)) {
		dev_err(dev, "reading 0x%03x: the OTP controller is not in read mode\n",
			offset);
		return -EIO;
	}

	for (i = 0; i < words; i++)
		data[i] = adsp_otpc_read_otp(otpc, offset + i * sizeof(u32));

	if (!before && (adsp_otpc_readl(otpc, OTPC_STAT) & OTPC_STAT_ADDRERR)) {
		dev_err(dev, "reading 0x%03x: the OTP controller reports an error (OTPC_STAT 0x%x)\n",
			offset, adsp_otpc_readl(otpc, OTPC_STAT));
		return -EIO;
	}

	return 0;
}

int adsp_otpc_read(struct udevice *dev, unsigned int offset, u32 *data,
		   unsigned int words)
{
	const struct adsp_otp_field *f =
		adsp_otp_field_at(adsp_otp_get_soc(dev), offset);
	const struct adsp_otpc *otpc = adsp_otp_soc_priv(dev);
	struct adsp_otpc_lib *lib = otpc->lib;

	if (!lib)
		return adsp_otpc_read_mapped(dev, offset, data, words);

	return adsp_otpc_lib_result(dev, "reading", f ? f->name : "the OTP",
				    lib->ops.read(&lib->ctx, offset, data,
						  words));
}

/* Only the library knows how the counter is encoded */
int adsp_otpc_read_counter(struct udevice *dev,
			   const struct adsp_otp_field *counter, u32 *count)
{
	struct adsp_otpc_lib *lib = adsp_otpc_lib(dev, "reading the counter");

	if (!lib)
		return -ENOPKG;

	return adsp_otpc_lib_result(dev, "reading", counter->name,
				    lib->ops.counter_read(&lib->ctx, count));
}

/*
 * OTPC_SECU_STATE shows whether the part is locked. Only the library can
 * tell whether the lock has been programmed and will take effect at the
 * next reset. This function is called before anything is programmed, and
 * programming requires a library in any case. Without a library, a part
 * that is not locked is therefore not reported as open.
 */
int adsp_otpc_lock_state(struct udevice *dev)
{
	static const int states[] = {
		[ADSP_OTP_LIB_OPEN] = ADSP_OTP_OPEN,
		[ADSP_OTP_LIB_LOCK_PENDING] = ADSP_OTP_LOCK_PENDING,
		[ADSP_OTP_LIB_LOCKED] = ADSP_OTP_LOCKED,
	};
	const struct adsp_otpc *otpc = adsp_otp_soc_priv(dev);
	u32 partlock = FIELD_GET(OTPC_SECU_PARTLOCK,
				 adsp_otpc_readl(otpc, OTPC_SECU_STATE));
	struct adsp_otpc_lib *lib;
	u32 state;
	int ret;

	if (partlock == OTPC_SECU_LOCKED)
		return ADSP_OTP_LOCKED;
	if (partlock != OTPC_SECU_OPEN) {
		dev_err(dev, "unknown PARTLOCK state %u\n", partlock);
		return -EIO;
	}

	lib = adsp_otpc_lib(dev, "programming");
	if (!lib)
		return -ENOPKG;

	ret = adsp_otpc_lib_result(dev, "reading", "the lock",
				   lib->ops.lock_state(&lib->ctx, &state));
	if (ret)
		return ret;
	if (state >= ARRAY_SIZE(states)) {
		dev_err(dev, "unknown lock state %u\n", state);
		return -EIO;
	}

	return states[state];
}

/* Rules: boot configuration, the counter, and the conditions for locking */

static int adsp_otpc_check_boot_cfg(struct udevice *dev,
				    const struct adsp_otp_request *req)
{
	const struct adsp_otpc_soc *soc = to_otpc_soc(dev);
	unsigned int i;

	for (i = 0; i < soc->nboot_cfg; i++) {
		const struct adsp_otpc_boot_cfg *cfg = &soc->boot_cfg[i];

		if ((req->flags & cfg->flag) ||
		    !adsp_otp_request_programs(req, cfg->offset, cfg->bytes))
			continue;

		dev_err(dev, "0x%03x-0x%03x hold %s settings, which the boot ROM applies on every boot and which cannot be validated here: set the %s unchecked flag to program them\n",
			cfg->offset, cfg->offset + cfg->bytes - 1,
			cfg->settings, cfg->settings);
		return -EPERM;
	}

	return 0;
}

/* The counter cannot be set higher than the maximum the library reports */
static int adsp_otpc_check_counter(struct udevice *dev,
				   const struct adsp_otp_request *req)
{
	const struct adsp_otpc *otpc = adsp_otp_soc_priv(dev);
	const struct adsp_otpc_soc *soc = to_otpc_soc(dev);
	u32 counter_max = otpc->lib->info.counter_max;

	if (soc->rollback_max && soc->rollback_max < counter_max)
		counter_max = soc->rollback_max;
	if (!req->counter || req->new_count <= counter_max)
		return 0;

	dev_err(dev, "%s: cannot be set to %u (the maximum is %u)\n",
		req->counter->name, req->new_count, counter_max);

	return -EINVAL;
}

/* Whether every byte of key @key (0 or 1) of @keys equals @byte */
static bool adsp_otpc_key_is(const struct adsp_otp_request *req,
			     const struct adsp_otpc_keys *keys,
			     unsigned int key, u8 byte)
{
	return !memchr_inv((const u8 *)req->merged + keys->offset[key], byte,
			   keys->bytes);
}

/* Secure boot uses the first public key that has not been invalidated */
static int adsp_otpc_check_public_key(struct udevice *dev,
				      const struct adsp_otp_request *req)
{
	const struct adsp_otpc_keys *keys = &to_otpc_soc(dev)->public_keys;
	u32 invalid = adsp_otp_word(req->merged, keys->disable_offset);
	unsigned int key;

	if (req->flags & keys->blank_flag)
		return 0;

	if (!(invalid & OTPC_KEY0_DISABLE)) {
		key = 0;
	} else if (!(invalid & OTPC_KEY1_DISABLE)) {
		key = 1;
	} else {
		dev_err(dev, "refusing to lock: both public keys are invalidated (set the blank public key flag to lock anyway, for secure boot without one)\n");
		return -EPERM;
	}

	if (adsp_otpc_key_is(req, keys, key, 0)) {
		dev_err(dev, "refusing to lock: public_key%u, the key secure boot would use, is blank (set the blank public key flag to lock anyway, for secure boot without one)\n",
			key);
		return -EPERM;
	}

	return 0;
}

/*
 * The debug key of a locked part, which the boot ROM loads into the
 * TAPC_SDBGKEYn registers. The ADSP-SC59x manuals ("Secure Debug Key
 * Processing") state that it is secure_emu_key0, or secure_emu_key1 if
 * emu_key0_disable is not 0, and that no key is loaded if both disable
 * fields are not 0 or if both keys are all ones. The table in that section
 * lists both keys as valid if both disable fields are not 0; the driver
 * follows the caution in the same section instead. A disable field that is
 * not 0 disables its key, as the manuals state; the OTP service only tests
 * bit 0. The ADSP-SC84x manual does not describe the debug keys. The OTP
 * service of both families programs secure_emu_key1 only once
 * emu_key0_disable is set (adi_otp_DebugKeyProg()), which is the same
 * order, so the same rules are applied to the ADSP-SC84x.
 *
 * A blank key is a debug key of all zeros, which is the debuggers' default
 * (OpenOCD's USERKEYn default to 0).
 */
static int adsp_otpc_check_emu_key(struct udevice *dev,
				   const struct adsp_otp_request *req)
{
	const struct adsp_otpc_keys *keys = &to_otpc_soc(dev)->emu_keys;
	u32 disable = adsp_otp_word(req->merged, keys->disable_offset);
	unsigned int key = disable & OTPC_KEY0_DISABLE ? 1 : 0;

	if (((disable & OTPC_KEY0_DISABLE) && (disable & OTPC_KEY1_DISABLE)) ||
	    (adsp_otpc_key_is(req, keys, 0, 0xff) &&
	     adsp_otpc_key_is(req, keys, 1, 0xff))) {
		printf("  Warning: the boot ROM loads no debug key, so the locked part has no debug access unless the application loads one\n");
		return 0;
	}

	if (!adsp_otpc_key_is(req, keys, key, 0))
		return 0;

	if (!(req->flags & keys->blank_flag)) {
		dev_err(dev, "refusing to lock: secure_emu_key%u is blank, so the debug key is all zeros, a debugger's default: anyone could debug the locked part; program a key, or set the blank debug key flag to lock anyway\n",
			key);
		return -EPERM;
	}
	printf("  Warning: secure_emu_key%u is blank: the debug key is all zeros, a debugger's default, so anyone can debug the locked part\n",
	       key);

	return 0;
}

int adsp_otpc_check(struct udevice *dev, const struct adsp_otp_request *req)
{
	int ret;

	ret = adsp_otpc_check_boot_cfg(dev, req);
	if (!ret)
		ret = adsp_otpc_check_counter(dev, req);
	if (ret || !(req->flags & ADSP_OTP_BUF_FLAG_LOCK))
		return ret;

	ret = adsp_otpc_check_public_key(dev, req);
	if (ret)
		return ret;

	return adsp_otpc_check_emu_key(dev, req);
}

/* Programming and locking */

/*
 * Program a request field by field, in OTP order. Each field is read back
 * before the next one is programmed. The counter is programmed last.
 */
int adsp_otpc_apply(struct udevice *dev, const struct adsp_otp_request *req)
{
	const struct adsp_otp_soc *soc = adsp_otp_get_soc(dev);
	const struct adsp_otpc *otpc = adsp_otp_soc_priv(dev);
	struct adsp_otpc_lib *lib = otpc->lib;
	unsigned int i;
	int ret;

	for (i = 0; i < soc->nfields; i++) {
		const struct adsp_otp_field *f = &soc->fields[i];

		if (!adsp_otp_request_programs(req, f->offset,
					       adsp_otp_field_bytes(f)))
			continue;

		ret = adsp_otpc_lib_result(dev, "programming", f->name,
					   lib->ops.program(&lib->ctx,
							    f->offset,
							    req->delta +
							    f->offset /
							    sizeof(u32),
							    f->words));
		if (!ret)
			ret = adsp_otp_verify_field(dev, req, f);
		if (ret)
			return ret;
	}

	if (req->counter && req->new_count != req->count) {
		ret = adsp_otpc_lib_result(dev, "programming",
					   req->counter->name,
					   lib->ops.counter_program(&lib->ctx,
								    req->new_count));
		if (ret)
			return ret;
	}

	return 0;
}

int adsp_otpc_lock(struct udevice *dev)
{
	const struct adsp_otpc *otpc = adsp_otp_soc_priv(dev);
	struct adsp_otpc_lib *lib = otpc->lib;

	return adsp_otpc_lib_result(dev, "programming", "the lock",
				    lib->ops.lock(&lib->ctx));
}

/* Probe */

/*
 * The OTP and the OTPC are secure resources: an access from the non-secure
 * state causes a bus error. On the 32-bit parts U-Boot runs in the secure
 * state. A 64-bit U-Boot may run in the non-secure state, below EL3, under
 * other firmware.
 */
static bool adsp_otpc_secure(void)
{
	if (IS_ENABLED(CONFIG_SANDBOX))
		return sandbox_adsp_otpc_secure();

#if IS_ENABLED(CONFIG_ARM64)
	return current_el() == 3;
#else
	return true;
#endif
}

int adsp_otpc_probe(struct udevice *dev)
{
	const struct adsp_otpc_soc *soc = to_otpc_soc(dev);
	struct adsp_otpc *otpc;

	if (!adsp_otpc_secure()) {
		dev_err(dev, "the OTP can only be accessed from the secure state: U-Boot must run at EL3\n");
		return -EPERM;
	}

	otpc = devm_kzalloc(dev, sizeof(*otpc), GFP_KERNEL);
	if (!otpc)
		return -ENOMEM;

	otpc->regs_addr = dev_read_addr(dev);
	if (otpc->regs_addr == FDT_ADDR_T_NONE) {
		dev_err(dev, "missing reg, the address of the OTPC registers\n");
		return -EINVAL;
	}
	otpc->regs = map_physmem(otpc->regs_addr, OTPC_REGS_SIZE, MAP_NOCACHE);
	/*
	 * Sandbox emulates the OTP and has nothing at the address where the
	 * part has it. The register mapping identifies the part instead.
	 */
	if (IS_ENABLED(CONFIG_SANDBOX))
		otpc->otp = otpc->regs;
	else
		otpc->otp = map_physmem(soc->otp_addr, OTPC_OTP_SIZE,
					MAP_NOCACHE);
	adsp_otp_set_soc_priv(dev, otpc);

	return 0;
}

const struct adsp_otp_soc_ops adsp_otpc_ops = {
	.probe		= adsp_otpc_probe,
	.lock_state	= adsp_otpc_lock_state,
	.read		= adsp_otpc_read,
	.read_counter	= adsp_otpc_read_counter,
	.check		= adsp_otpc_check,
	.apply		= adsp_otpc_apply,
	.lock		= adsp_otpc_lock,
	.load_library	= adsp_otpc_load_library,
	.unload_library	= adsp_otpc_unload_library,
};
