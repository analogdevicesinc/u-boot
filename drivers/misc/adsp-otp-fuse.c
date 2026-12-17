// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * ADI ADSP OTP driver: the "fuse" command API.
 *
 * Bank n is the n-th ADSP OTP device (bank 0 on parts with one OTP), and a
 * word is a 32-bit word of its OTP area: word = byte offset / 4, with the
 * offsets of the SoC's OTP layout (doc/board/adi/adsp-otp.rst). Reserved
 * words read as 0. Programming, by "fuse prog" or "fuse writebuff",
 * follows the rules of the writebuff buffer; there are no shadow
 * registers, so "fuse sense" reads the OTP like "fuse read", and "fuse
 * override" is not supported.
 *
 * Copyright 2026 Analog Devices Inc.
 */

#include <dm.h>
#include <errno.h>
#include <fuse.h>
#include <mapmem.h>
#include <stdio.h>

#include "adsp-otp.h"

/* The device of fuse bank @bank */
static int adsp_otp_fuse_device(u32 bank, struct udevice **devp)
{
	int ret = adsp_otp_get_device(bank, devp);

	/* A device that does not probe has said why */
	if (ret == -ENODEV)
		printf("No ADSP OTP device for fuse bank %u\n", bank);

	return ret;
}

int fuse_read(u32 bank, u32 word, u32 *val)
{
	struct udevice *dev;
	int ret;

	ret = adsp_otp_fuse_device(bank, &dev);
	if (ret)
		return ret;

	return adsp_otp_read_word(dev, word, val);
}

int fuse_sense(u32 bank, u32 word, u32 *val)
{
	return fuse_read(bank, word, val);
}

int fuse_prog(u32 bank, u32 word, u32 val)
{
	struct udevice *dev;
	int ret;

	ret = adsp_otp_fuse_device(bank, &dev);
	if (ret)
		return ret;

	return adsp_otp_program_word(dev, word, val);
}

int fuse_override(u32 bank, u32 word, u32 val)
{
	printf("The ADSP OTP has no shadow registers to override\n");

	return -EPERM;
}

#ifdef CONFIG_CMD_FUSE_WRITEBUFF
/* The buffer names its SoC; it is handed to the first ADSP OTP device */
int fuse_writebuff(ulong addr)
{
	struct udevice *dev;
	const void *buf;
	int ret;

	ret = adsp_otp_fuse_device(0, &dev);
	if (ret)
		return ret;

	/* The largest buffer; the driver checks the header, and so the size */
	buf = map_sysmem(addr, ADSP_OTP_BUF_MAX_SIZE);
	ret = adsp_otp_write_buffer(dev, buf);
	unmap_sysmem(buf);

	return ret;
}
#endif
