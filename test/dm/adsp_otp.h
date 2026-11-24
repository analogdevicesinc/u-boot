/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Tests for the ADI ADSP OTP driver: building "fuse writebuff" buffers
 * (include/adsp_otp.h).
 *
 * Copyright 2026 Analog Devices Inc.
 */
#ifndef __TEST_DM_ADSP_OTP_H
#define __TEST_DM_ADSP_OTP_H

#include <adsp_otp.h>
#include <linux/kernel.h>
#include <linux/string.h>
#include <u-boot/crc.h>

/**
 * struct otp_buf - a buffer being built
 * @data: the buffer: header, then entries
 * @len: its length so far
 * @count: number of entries so far
 */
struct otp_buf {
	u8 data[768];
	u32 len;
	u32 count;
};

static inline void buf_init(struct otp_buf *b)
{
	memset(b, 0, sizeof(*b));
	b->len = sizeof(struct adsp_otp_buf_hdr);
}

static inline void buf_entry(struct otp_buf *b, u16 type, u32 offset,
			     const void *data, u32 len)
{
	struct adsp_otp_buf_entry e = {
		.type = cpu_to_le16(type),
		.offset = cpu_to_le32(offset),
		.length = cpu_to_le32(len),
	};

	memcpy(b->data + b->len, &e, sizeof(e));
	b->len += sizeof(e);
	memcpy(b->data + b->len, data, len);
	b->len += ALIGN(len, ADSP_OTP_BUF_ALIGN);
	b->count++;
}

static inline void buf_data(struct otp_buf *b, u32 offset, const void *data,
			    u32 len)
{
	buf_entry(b, ADSP_OTP_ENTRY_DATA, offset, data, len);
}

static inline void buf_word(struct otp_buf *b, u32 offset, u32 val)
{
	__le32 v = cpu_to_le32(val);

	buf_data(b, offset, &v, sizeof(v));
}

static inline void buf_counter(struct otp_buf *b, u32 offset, u32 count)
{
	__le32 v = cpu_to_le32(count);

	buf_entry(b, ADSP_OTP_ENTRY_COUNTER, offset, &v, sizeof(v));
}

static inline void buf_crc(struct otp_buf *b)
{
	struct adsp_otp_buf_hdr *hdr = (void *)b->data;

	hdr->crc32 = 0;
	hdr->crc32 = cpu_to_le32(crc32(0, b->data, b->len));
}

/* Write the header of a buffer for the SoC @soc_id, and return the buffer */
static inline const void *buf_finish_soc(struct otp_buf *b, u32 soc_id,
					 u32 flags)
{
	struct adsp_otp_buf_hdr *hdr = (void *)b->data;

	hdr->magic = cpu_to_le32(ADSP_OTP_BUF_MAGIC);
	hdr->version = cpu_to_le16(ADSP_OTP_BUF_VERSION);
	hdr->hdr_size = cpu_to_le16(sizeof(*hdr));
	hdr->soc_id = cpu_to_le32(soc_id);
	hdr->flags = cpu_to_le32(flags);
	hdr->total_size = cpu_to_le32(b->len);
	hdr->num_entries = cpu_to_le32(b->count);
	buf_crc(b);

	return b->data;
}

#endif /* __TEST_DM_ADSP_OTP_H */
