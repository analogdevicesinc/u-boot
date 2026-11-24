// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * ADI ADSP OTP (One-Time Programmable memory) driver.
 *
 * This is the U-Boot driver and the part shared by every SoC family; the
 * family code (adsp-otp-<soc>.c, struct adsp_otp_soc) reads and programs the
 * OTP and adds its own rules. The buffer format and the rules are
 * documented in doc/board/adi/adsp-otp.rst.
 *
 * A request (a "fuse writebuff" buffer or a "fuse prog" word) goes
 * through a fixed sequence, and nothing is programmed unless all of it is
 * valid:
 *  1. Check: the part must be open, and the whole request is checked
 *     against the current OTP content:
 *     - The OTP is programmed in write units of the SoC's write size, and
 *       each unit can be programmed once. Requested units that are 0 or
 *       equal to the current value are skipped; any other must still be
 *       blank (0).
 *     - Only units of writable fields, outside the SoC's guarded bytes,
 *       may be written, value fields only within their mask; counters
 *       only count up, to their maximum.
 *     - Then the SoC's check(), which can only refuse more.
 *  2. Report what would be done; a dry run stops here.
 *  3. The SoC's apply() programs the request.
 *  4. The whole OTP area is read back and compared with the expected
 *     content.
 *  5. If requested, the part is locked, and the lock read back.
 *
 * A device whose device tree node has the "read-only" property of the
 * NVMEM binding is only read: every request is refused, and its buffer is
 * not looked at.
 *
 * For SoC families whose OTP is programmed through an OTP library
 * (include/adsp_otp_lib.h), the buffer carries the library. The library is
 * passed to the SoC code before anything else is done
 * (adsp_otp_take_library()).
 *
 * Copyright 2026 Analog Devices Inc.
 */

#include <dm.h>
#include <errno.h>
#include <log.h>
#include <malloc.h>
#include <misc.h>
#include <asm/unaligned.h>
#include <dm/device-internal.h>
#include <dm/device_compat.h>
#include <linux/string.h>
#include <u-boot/crc.h>
#include <u-boot/schedule.h>

#include "adsp-otp.h"

/**
 * struct adsp_otp_priv - driver state, one per OTP device
 * @soc: the SoC family
 * @soc_priv: the SoC code's state
 * @read_only: the device tree node has the "read-only" property: the OTP
 *	is read, never programmed
 */
struct adsp_otp_priv {
	const struct adsp_otp_soc *soc;
	void *soc_priv;
	bool read_only;
};

const struct adsp_otp_soc *adsp_otp_get_soc(struct udevice *dev)
{
	struct adsp_otp_priv *priv = dev_get_priv(dev);

	return priv->soc;
}

void *adsp_otp_soc_priv(struct udevice *dev)
{
	struct adsp_otp_priv *priv = dev_get_priv(dev);

	return priv->soc_priv;
}

void adsp_otp_set_soc_priv(struct udevice *dev, void *soc_priv)
{
	struct adsp_otp_priv *priv = dev_get_priv(dev);

	priv->soc_priv = soc_priv;
}

/* Fields and images */

const struct adsp_otp_field *adsp_otp_field_at(const struct adsp_otp_soc *soc,
					       unsigned int pos)
{
	unsigned int i;

	for (i = 0; i < soc->nfields; i++) {
		const struct adsp_otp_field *f = &soc->fields[i];

		if (pos >= f->offset && pos < f->offset + adsp_otp_field_bytes(f))
			return f;
	}

	return NULL;
}

static const struct adsp_otp_guard *adsp_otp_guard_at(const struct adsp_otp_soc *soc,
						      unsigned int pos)
{
	unsigned int i;

	for (i = 0; i < soc->nguards; i++) {
		const struct adsp_otp_guard *g = &soc->guards[i];

		if (pos >= g->offset && pos < g->offset + g->bytes)
			return g;
	}

	return NULL;
}

static bool adsp_otp_writable(const struct adsp_otp_field *f)
{
	return f->kind == ADSP_OTP_DATA || f->kind == ADSP_OTP_VALUE;
}

/*
 * Images hold the OTP area in OTP byte order: byte n is at byte offset n.
 * A write unit is @size (1, 2 or 4) bytes at byte @pos, a multiple of
 * @size, taken as a little-endian value.
 */
static u32 adsp_otp_unit(const u32 *image, unsigned int pos, unsigned int size)
{
	const u8 *b = (const u8 *)image + pos;
	u32 val = 0;

	while (size--)
		val = (val << BITS_PER_BYTE) | b[size];

	return val;
}

static void adsp_otp_set_unit(u32 *image, unsigned int pos, unsigned int size,
			      u32 val)
{
	u8 *b = (u8 *)image + pos;

	for (; size; size--, val >>= BITS_PER_BYTE)
		*b++ = val;
}

/* Read field @f into its place in @image */
static int adsp_otp_read_field(struct udevice *dev,
			       const struct adsp_otp_field *f, u32 *image)
{
	struct adsp_otp_priv *priv = dev_get_priv(dev);

	return priv->soc->ops->read(dev, f->offset,
				    image + f->offset / sizeof(u32), f->words);
}

/* Read every field into @image (reserved gaps read as 0) */
static int adsp_otp_read_image(struct udevice *dev, u32 *image)
{
	struct adsp_otp_priv *priv = dev_get_priv(dev);
	const struct adsp_otp_soc *soc = priv->soc;
	unsigned int i;
	int ret = 0;

	memset(image, 0, soc->size);
	for (i = 0; i < soc->nfields && !ret; i++)
		ret = adsp_otp_read_field(dev, &soc->fields[i], image);

	return ret;
}

/* Building a request */

static void adsp_otp_request_free(struct udevice *dev,
				  struct adsp_otp_request *req)
{
	struct adsp_otp_priv *priv = dev_get_priv(dev);
	unsigned int size = priv->soc->size;
	u32 *images[] = {
		req->cur, req->want, req->merged, req->delta, req->readback,
	};
	unsigned int i;

	/* The images may hold key material */
	for (i = 0; i < ARRAY_SIZE(images); i++) {
		if (images[i])
			memset(images[i], 0, size);
		free(images[i]);
	}
	memset(req, 0, sizeof(*req));
}

static int adsp_otp_request_init(struct udevice *dev,
				 struct adsp_otp_request *req, u32 flags)
{
	struct adsp_otp_priv *priv = dev_get_priv(dev);
	unsigned int size = priv->soc->size;

	memset(req, 0, sizeof(*req));
	req->flags = flags;
	req->cur = malloc(size);
	req->want = malloc(size);
	req->merged = malloc(size);
	req->delta = malloc(size);
	req->readback = malloc(size);
	if (!req->cur || !req->want || !req->merged || !req->delta ||
	    !req->readback) {
		adsp_otp_request_free(dev, req);
		return -ENOMEM;
	}

	/*
	 * Each image is initialised where its content comes from: @cur in
	 * adsp_otp_read_image(), @delta and @merged in
	 * adsp_otp_request_finalize(), and @readback, field by field, in
	 * adsp_otp_verify_field(). @want starts here, as an empty request.
	 */
	memset(req->want, 0, size);

	return adsp_otp_read_image(dev, req->cur);
}

int adsp_otp_request_add(struct udevice *dev, struct adsp_otp_request *req,
			 unsigned int offset, const void *data,
			 unsigned int len)
{
	struct adsp_otp_priv *priv = dev_get_priv(dev);
	const struct adsp_otp_soc *soc = priv->soc;
	unsigned int ws = soc->write_size;
	const u8 *bytes = data;
	unsigned int i, j;

	if (!len || len % ws || offset % ws || offset > soc->size ||
	    len > soc->size - offset) {
		dev_err(dev, "bad data range 0x%x+0x%x (multiples of %u bytes, within 0x%x)\n",
			offset, len, ws, soc->size);
		return -EINVAL;
	}

	for (i = 0; i < len; i += ws) {
		unsigned int pos = offset + i;
		const struct adsp_otp_field *f;
		const struct adsp_otp_guard *g;
		u32 val = 0, old;

		for (j = ws; j; j--)
			val = (val << BITS_PER_BYTE) | bytes[i + j - 1];
		if (!val)
			continue;

		f = adsp_otp_field_at(soc, pos);
		if (!f || !adsp_otp_writable(f)) {
			dev_err(dev, "0x%03x (%s) is not writable%s\n", pos,
				f ? f->name : "reserved",
				f && f->kind == ADSP_OTP_COUNTER ?
				": use a COUNTER entry" : "");
			return -EACCES;
		}

		g = adsp_otp_guard_at(soc, pos);
		if (g) {
			dev_err(dev, "0x%03x (%s) is protected: %s\n", pos,
				f->name, g->reason);
			return -EACCES;
		}

		old = adsp_otp_unit(req->want, pos, ws);
		if (old && old != val) {
			dev_err(dev, "0x%03x (%s) is requested twice with different values\n",
				pos, f->name);
			return -EINVAL;
		}
		adsp_otp_set_unit(req->want, pos, ws, val);
	}

	return 0;
}

/* Request a counter value */
static int adsp_otp_request_counter(struct udevice *dev,
				    struct adsp_otp_request *req,
				    unsigned int offset, u32 new_count)
{
	struct adsp_otp_priv *priv = dev_get_priv(dev);
	const struct adsp_otp_field *f = adsp_otp_field_at(priv->soc, offset);
	u32 count;
	int ret;

	if (!f || f->offset != offset || f->kind != ADSP_OTP_COUNTER) {
		dev_err(dev, "0x%03x is not a counter\n", offset);
		return -EINVAL;
	}
	if (req->counter && (req->counter != f || req->new_count != new_count)) {
		dev_err(dev, "%s is requested twice\n", f->name);
		return -EINVAL;
	}

	ret = priv->soc->ops->read_counter(dev, f, &count);
	if (ret)
		return ret;

	if (new_count < count) {
		dev_err(dev, "%s: cannot be set from %u to %u (a counter cannot count down)\n",
			f->name, count, new_count);
		return -EINVAL;
	}
	if (f->counter_max && new_count > f->counter_max) {
		dev_err(dev, "%s: cannot be set to %u (the maximum is %u)\n",
			f->name, new_count, f->counter_max);
		return -EINVAL;
	}

	req->counter = f;
	req->count = count;
	req->new_count = new_count;
	return 0;
}

bool adsp_otp_request_programs(const struct adsp_otp_request *req,
			       unsigned int offset, unsigned int bytes)
{
	return memchr_inv((const u8 *)req->delta + offset, 0, bytes);
}

/*
 * Compare the request with the current content: compute the write units
 * to program and the resulting content, and check value fields.
 */
static int adsp_otp_request_finalize(struct udevice *dev,
				     struct adsp_otp_request *req)
{
	struct adsp_otp_priv *priv = dev_get_priv(dev);
	const struct adsp_otp_soc *soc = priv->soc;
	unsigned int ws = soc->write_size;
	unsigned int pos, i;

	req->units = 0;
	memset(req->delta, 0, soc->size);
	for (pos = 0; pos < soc->size; pos += ws) {
		u32 want = adsp_otp_unit(req->want, pos, ws);
		u32 cur = adsp_otp_unit(req->cur, pos, ws);

		if (!want || want == cur)
			continue;
		if (cur) {
			const struct adsp_otp_field *f = adsp_otp_field_at(soc, pos);

			/* No values: the field may hold key material */
			dev_err(dev, "0x%03x (%s byte %u) is already programmed with a different value\n",
				pos, f->name, pos - f->offset);
			return -EEXIST;
		}
		adsp_otp_set_unit(req->delta, pos, ws, want);
		req->units++;
	}

	for (i = 0; i < soc->size / sizeof(u32); i++)
		req->merged[i] = req->cur[i] | req->delta[i];

	for (i = 0; i < soc->nfields; i++) {
		const struct adsp_otp_field *f = &soc->fields[i];

		if (f->kind != ADSP_OTP_VALUE ||
		    !adsp_otp_request_programs(req, f->offset, sizeof(u32)))
			continue;
		if (adsp_otp_word(req->merged, f->offset) & ~f->val_mask) {
			dev_err(dev, "%s: value out of range (mask 0x%x)\n",
				f->name, f->val_mask);
			return -EINVAL;
		}
	}

	return 0;
}

/* Carrying out a request */

/* A device that its device tree node marks read-only is never programmed */
static int adsp_otp_check_read_only(struct udevice *dev)
{
	struct adsp_otp_priv *priv = dev_get_priv(dev);

	if (!priv->read_only)
		return 0;

	dev_err(dev, "the OTP cannot be programmed: its device tree node is read-only\n");
	return -EROFS;
}

static int adsp_otp_check_open(struct udevice *dev)
{
	static const char * const reasons[] = {
		[ADSP_OTP_LOCK_PENDING] = "its lock is programmed (effective at the next reset)",
		[ADSP_OTP_LOCKED] = "it is locked",
		[ADSP_OTP_UNLOCKED] = "it is in the unlocked state",
	};
	struct adsp_otp_priv *priv = dev_get_priv(dev);
	int state = priv->soc->ops->lock_state(dev);

	if (state < 0)
		return state;
	if (state == ADSP_OTP_OPEN)
		return 0;

	dev_err(dev, "the OTP cannot be programmed: %s\n",
		(unsigned int)state < ARRAY_SIZE(reasons) && reasons[state] ?
		reasons[state] : "unknown state");
	return -EROFS;
}

static void adsp_otp_report(struct udevice *dev,
			    const struct adsp_otp_request *req)
{
	struct adsp_otp_priv *priv = dev_get_priv(dev);
	const struct adsp_otp_soc *soc = priv->soc;
	unsigned int ws = soc->write_size;
	unsigned int i, pos, n;

	printf("%s OTP: %u byte(s) to program, in %u-byte units\n", soc->name,
	       req->units * ws, ws);
	for (i = 0; i < soc->nfields; i++) {
		const struct adsp_otp_field *f = &soc->fields[i];

		for (n = 0, pos = f->offset;
		     pos < f->offset + adsp_otp_field_bytes(f); pos += ws)
			n += !!adsp_otp_unit(req->delta, pos, ws);
		if (n)
			printf("  %-17s %3u byte(s)\n", f->name, n * ws);
	}
	if (req->counter && req->new_count != req->count)
		printf("  %-17s %u -> %u\n", req->counter->name, req->count,
		       req->new_count);
	if (req->flags & ADSP_OTP_BUF_FLAG_LOCK)
		printf("  lock the part\n");
}

int adsp_otp_verify_field(struct udevice *dev,
			  const struct adsp_otp_request *req,
			  const struct adsp_otp_field *f)
{
	struct adsp_otp_priv *priv = dev_get_priv(dev);
	unsigned int ws = priv->soc->write_size;
	const u32 *want = req->merged + f->offset / sizeof(u32);
	const u32 *got = req->readback + f->offset / sizeof(u32);
	unsigned int pos;
	u32 count;
	int ret;

	if (f == req->counter) {
		ret = priv->soc->ops->read_counter(dev, f, &count);
		if (!ret && count != req->new_count) {
			dev_err(dev, "%s reads %u, not %u\n", f->name, count,
				req->new_count);
			ret = -EIO;
		}
		return ret;
	}

	ret = adsp_otp_read_field(dev, f, req->readback);
	if (!ret && memcmp(got, want, adsp_otp_field_bytes(f))) {
		for (pos = 0; pos < adsp_otp_field_bytes(f); pos += ws)
			if (adsp_otp_unit(want, pos, ws) !=
			    adsp_otp_unit(got, pos, ws))
				dev_err(dev, "%s bytes %u-%u do not read back as expected\n",
					f->name, pos, pos + ws - 1);
		ret = -EIO;
	}

	return ret;
}

/* Lock the part and check that the lock reads back */
static int adsp_otp_lock(struct udevice *dev)
{
	struct adsp_otp_priv *priv = dev_get_priv(dev);
	const struct adsp_otp_soc_ops *ops = priv->soc->ops;
	int ret;

	schedule();
	ret = ops->lock(dev);
	if (!ret) {
		ret = ops->lock_state(dev);
		if (ret == ADSP_OTP_LOCK_PENDING) {
			printf("Lock programmed: the part is locked from the next reset on\n");
			ret = 0;
		} else if (ret == ADSP_OTP_LOCKED) {
			printf("The part is locked\n");
			ret = 0;
		} else if (ret >= 0) {
			dev_err(dev, "the lock does not read back as programmed\n");
			ret = -EIO;
		}
	}
	if (ret)
		dev_err(dev, "locking the part failed\n");

	return ret;
}

/* Check a whole request, then carry it out */
static int adsp_otp_run(struct udevice *dev, struct adsp_otp_request *req)
{
	struct adsp_otp_priv *priv = dev_get_priv(dev);
	const struct adsp_otp_soc *soc = priv->soc;
	bool lock = req->flags & ADSP_OTP_BUF_FLAG_LOCK;
	unsigned int i;
	int ret;

	/* 1. Check */
	if (soc->ops->prepare) {
		ret = soc->ops->prepare(dev, req);
		if (ret)
			return ret;
	}

	ret = adsp_otp_request_finalize(dev, req);
	if (ret)
		return ret;

	if (soc->ops->check) {
		ret = soc->ops->check(dev, req);
		if (ret)
			return ret;
	}

	/* 2. Report */
	adsp_otp_report(dev, req);
	if (!req->units && !lock &&
	    (!req->counter || req->new_count == req->count)) {
		printf("Nothing to program\n");
		return 0;
	}
	if (req->flags & ADSP_OTP_BUF_FLAG_DRY_RUN) {
		printf("Dry run: nothing programmed\n");
		return 0;
	}

	/* 3. Apply */
	ret = soc->ops->apply(dev, req);
	if (ret) {
		dev_err(dev, "programming the OTP failed\n");
		return ret;
	}

	/* 4. Verify all of it: the request, and nothing else changed */
	for (i = 0; i < soc->nfields; i++) {
		schedule();
		ret = adsp_otp_verify_field(dev, req, &soc->fields[i]);
		if (ret) {
			dev_err(dev, "verifying the OTP failed%s\n",
				lock ? "; the lock is not programmed" : "");
			return ret;
		}
	}

	/* 5. Lock */
	if (lock) {
		ret = adsp_otp_lock(dev);
		if (ret)
			return ret;
	}

	printf("OTP programmed and verified\n");
	return 0;
}

/* writebuff buffers */

static int adsp_otp_parse_header(struct udevice *dev,
				 const struct adsp_otp_buf_hdr *hdr, u32 *size)
{
	struct adsp_otp_priv *priv = dev_get_priv(dev);
	const struct adsp_otp_soc *soc = priv->soc;
	u32 flags = le32_to_cpu(hdr->flags);

	if (le32_to_cpu(hdr->magic) != ADSP_OTP_BUF_MAGIC) {
		dev_err(dev, "not an ADSP OTP buffer (bad magic)\n");
		return -EINVAL;
	}
	if (le16_to_cpu(hdr->version) != ADSP_OTP_BUF_VERSION ||
	    le16_to_cpu(hdr->hdr_size) != sizeof(*hdr) || hdr->reserved) {
		dev_err(dev, "unsupported buffer version %u (header size %u)\n",
			le16_to_cpu(hdr->version), le16_to_cpu(hdr->hdr_size));
		return -EINVAL;
	}
	if (le32_to_cpu(hdr->soc_id) != soc->id) {
		dev_err(dev, "buffer is for SoC id 0x%08x, not %s (0x%08x)\n",
			le32_to_cpu(hdr->soc_id), soc->name, soc->id);
		return -EINVAL;
	}
	if ((flags & ADSP_OTP_BUF_FLAGS_CORE &
	     ~(ADSP_OTP_BUF_FLAG_LOCK | ADSP_OTP_BUF_FLAG_DRY_RUN)) ||
	    (flags & ADSP_OTP_BUF_FLAGS_SOC & ~soc->flags)) {
		dev_err(dev, "unknown buffer flags 0x%08x\n", flags);
		return -EINVAL;
	}

	*size = le32_to_cpu(hdr->total_size);
	if (*size < sizeof(*hdr) || *size > ADSP_OTP_BUF_MAX_SIZE ||
	    *size % ADSP_OTP_BUF_ALIGN) {
		dev_err(dev, "bad buffer size %u\n", *size);
		return -EINVAL;
	}

	return 0;
}

/**
 * struct adsp_otp_entry - an entry of a buffer, after its format has been
 * checked
 * @type: ADSP_OTP_ENTRY_*
 * @offset: the offset field of the entry
 * @len: number of data bytes
 * @data: the data of the entry, in the buffer
 */
struct adsp_otp_entry {
	unsigned int type;
	u32 offset;
	u32 len;
	const u8 *data;
};

/*
 * Parse entry @i of a buffer of @size bytes. The entry starts at byte
 * *@pos of the buffer. On return, *@pos is the position of the next entry.
 */
static int adsp_otp_next_entry(struct udevice *dev, const u8 *buf, u32 size,
			       unsigned int i, u32 *pos,
			       struct adsp_otp_entry *entry)
{
	const struct adsp_otp_buf_entry *e;
	u32 len, padded;

	if (size - *pos < sizeof(*e)) {
		dev_err(dev, "entry %u: the buffer ends in its header\n", i);
		return -EINVAL;
	}
	e = (const void *)(buf + *pos);
	*pos += sizeof(*e);
	len = le32_to_cpu(e->length);
	padded = ALIGN(len, ADSP_OTP_BUF_ALIGN);
	if (e->reserved) {
		dev_err(dev, "entry %u: its reserved field is not 0\n", i);
		return -EINVAL;
	}
	if (padded < len || size - *pos < padded) {
		dev_err(dev, "entry %u: its %u bytes of data do not fit in the buffer\n",
			i, len);
		return -EINVAL;
	}

	entry->type = le16_to_cpu(e->type);
	entry->offset = le32_to_cpu(e->offset);
	entry->len = len;
	entry->data = buf + *pos;

	/* Padding must be zero */
	for (; len < padded; len++) {
		if (entry->data[len]) {
			dev_err(dev, "entry %u: non-zero padding\n", i);
			return -EINVAL;
		}
	}
	*pos += padded;

	return 0;
}

/*
 * If the buffer carries an OTP library, pass it to the SoC code. This is
 * done first, because the SoC code may need the library for everything
 * that follows, including reading.
 */
static int adsp_otp_take_library(struct udevice *dev, const u8 *buf, u32 size,
				 u32 count)
{
	struct adsp_otp_priv *priv = dev_get_priv(dev);
	const struct adsp_otp_soc *soc = priv->soc;
	u32 pos = sizeof(struct adsp_otp_buf_hdr);
	struct adsp_otp_entry entry, lib = { 0 };
	unsigned int i;
	int ret;

	for (i = 0; i < count; i++) {
		ret = adsp_otp_next_entry(dev, buf, size, i, &pos, &entry);
		if (ret)
			return ret;
		if (entry.type != ADSP_OTP_ENTRY_LIBRARY)
			continue;
		if (lib.data) {
			dev_err(dev, "entry %u: the buffer has more than one OTP library\n",
				i);
			return -EINVAL;
		}
		if (entry.offset) {
			dev_err(dev, "entry %u: the offset of an OTP library entry must be 0\n",
				i);
			return -EINVAL;
		}
		lib = entry;
	}
	if (!lib.data)
		return 0;

	if (!soc->ops->load_library) {
		dev_err(dev, "the buffer contains an OTP library, but the %s does not use one\n",
			soc->name);
		return -EINVAL;
	}

	return soc->ops->load_library(dev, lib.data, lib.len);
}

static int adsp_otp_parse_entries(struct udevice *dev,
				  struct adsp_otp_request *req, const u8 *buf,
				  u32 size, u32 count)
{
	u32 pos = sizeof(struct adsp_otp_buf_hdr);
	struct adsp_otp_entry entry;
	unsigned int i;
	int ret;

	for (i = 0; i < count; i++) {
		ret = adsp_otp_next_entry(dev, buf, size, i, &pos, &entry);
		if (ret)
			return ret;

		switch (entry.type) {
		case ADSP_OTP_ENTRY_DATA:
			ret = adsp_otp_request_add(dev, req, entry.offset,
						   entry.data, entry.len);
			break;
		case ADSP_OTP_ENTRY_COUNTER:
			if (entry.len != sizeof(__le32)) {
				dev_err(dev, "entry %u: a COUNTER entry has 4 bytes of data, not %u\n",
					i, entry.len);
				return -EINVAL;
			}
			ret = adsp_otp_request_counter(dev, req, entry.offset,
						       get_unaligned_le32(entry.data));
			break;
		case ADSP_OTP_ENTRY_LIBRARY:
			/* Already handled by adsp_otp_take_library() */
			break;
		default:
			dev_err(dev, "entry %u: unknown type %u\n", i,
				entry.type);
			return -EINVAL;
		}
		if (ret) {
			dev_err(dev, "entry %u rejected\n", i);
			return ret;
		}
	}

	if (pos != size) {
		dev_err(dev, "%u stray bytes after the last entry\n",
			size - pos);
		return -EINVAL;
	}

	return 0;
}

/* Interface (include/adsp_otp.h) */

int adsp_otp_write_buffer(struct udevice *dev, const void *buf)
{
	struct adsp_otp_priv *priv = dev_get_priv(dev);
	const struct adsp_otp_soc_ops *ops = priv->soc->ops;
	struct adsp_otp_buf_hdr hdr;
	struct adsp_otp_request req;
	u32 size, crc;
	int ret;

	ret = adsp_otp_check_read_only(dev);
	if (ret)
		return ret;

	/* The buffer is read in place, in 32-bit words */
	if (!IS_ALIGNED((uintptr_t)buf, ADSP_OTP_BUF_ALIGN)) {
		dev_err(dev, "the buffer is not aligned to %u bytes\n",
			ADSP_OTP_BUF_ALIGN);
		return -EINVAL;
	}

	memcpy(&hdr, buf, sizeof(hdr));
	ret = adsp_otp_parse_header(dev, &hdr, &size);
	if (ret)
		return ret;

	/* CRC over the whole buffer with the CRC field as 0 */
	hdr.crc32 = 0;
	crc = crc32(0, (const u8 *)&hdr, sizeof(hdr));
	crc = crc32(crc, (const u8 *)buf + sizeof(hdr), size - sizeof(hdr));
	if (crc != le32_to_cpu(((const struct adsp_otp_buf_hdr *)buf)->crc32)) {
		dev_err(dev, "buffer CRC mismatch\n");
		return -EBADMSG;
	}

	ret = adsp_otp_take_library(dev, buf, size,
				    le32_to_cpu(hdr.num_entries));
	if (!ret)
		ret = adsp_otp_check_open(dev);
	if (!ret) {
		ret = adsp_otp_request_init(dev, &req, le32_to_cpu(hdr.flags));
		if (!ret)
			ret = adsp_otp_parse_entries(dev, &req, buf, size,
						     le32_to_cpu(hdr.num_entries));
		if (!ret)
			ret = adsp_otp_run(dev, &req);
		adsp_otp_request_free(dev, &req);
	}
	if (ops->unload_library)
		ops->unload_library(dev);

	return ret;
}

int adsp_otp_program_word(struct udevice *dev, unsigned int word, u32 val)
{
	struct adsp_otp_priv *priv = dev_get_priv(dev);
	struct adsp_otp_request req;
	/* The word's bytes in OTP address order */
	__le32 data = cpu_to_le32(val);
	int ret;

	ret = adsp_otp_check_read_only(dev);
	if (ret)
		return ret;
	/* Before the word is turned into an offset, which could wrap */
	if (word >= priv->soc->size / sizeof(u32)) {
		dev_err(dev, "word 0x%x is outside the OTP area (0x%zx words)\n",
			word, priv->soc->size / sizeof(u32));
		return -EINVAL;
	}
	ret = adsp_otp_check_open(dev);
	if (ret)
		return ret;

	ret = adsp_otp_request_init(dev, &req, 0);
	if (!ret)
		ret = adsp_otp_request_add(dev, &req, word * sizeof(u32),
					   &data, sizeof(data));
	if (!ret)
		ret = adsp_otp_run(dev, &req);
	adsp_otp_request_free(dev, &req);

	return ret;
}

int adsp_otp_read_word(struct udevice *dev, unsigned int word, u32 *val)
{
	struct adsp_otp_priv *priv = dev_get_priv(dev);
	unsigned int offset = word * sizeof(u32);

	if (word >= priv->soc->size / sizeof(u32)) {
		dev_err(dev, "word 0x%x is outside the OTP area (0x%zx words)\n",
			word, priv->soc->size / sizeof(u32));
		return -EINVAL;
	}

	*val = 0;
	if (!adsp_otp_field_at(priv->soc, offset))
		return 0;

	return priv->soc->ops->read(dev, offset, val, 1);
}

/* misc_read(): bytes of the OTP area */
static int adsp_otp_misc_read(struct udevice *dev, int offset, void *buf,
			      int size)
{
	struct adsp_otp_priv *priv = dev_get_priv(dev);
	u32 *image;
	int ret;

	if (offset < 0 || size < 0 || offset > priv->soc->size ||
	    size > priv->soc->size - offset) {
		dev_err(dev, "reading %d bytes at offset %d: outside the OTP area (0x%x bytes)\n",
			size, offset, priv->soc->size);
		return -EINVAL;
	}

	image = malloc(priv->soc->size);
	if (!image)
		return -ENOMEM;

	ret = adsp_otp_read_image(dev, image);
	if (!ret)
		memcpy(buf, (u8 *)image + offset, size);

	/* May hold key material */
	memset(image, 0, priv->soc->size);
	free(image);

	return ret ? ret : size;
}

static const struct misc_ops adsp_otp_misc_ops = {
	.read = adsp_otp_misc_read,
};

int adsp_otp_get_device(unsigned int index, struct udevice **devp)
{
	struct udevice *dev;
	struct uclass *uc;
	int ret;

	/* Only the device that is returned is probed */
	uclass_id_foreach_dev(UCLASS_MISC, dev, uc) {
		if (dev->driver != DM_DRIVER_GET(adsp_otp))
			continue;
		if (index--)
			continue;

		ret = device_probe(dev);
		if (ret)
			return ret;
		*devp = dev;
		return 0;
	}

	return -ENODEV;
}

/* Driver */

/*
 * The SoC data is checked by the unit tests (test/dm/adsp_otp.c), not
 * here: it is the driver's own, constant
 */
static int adsp_otp_probe(struct udevice *dev)
{
	struct adsp_otp_priv *priv = dev_get_priv(dev);
	const struct adsp_otp_soc *soc;

	soc = (const struct adsp_otp_soc *)dev_get_driver_data(dev);
	if (!soc)
		return -ENODEV;	/* bound without a compatible */

	priv->soc = soc;
	priv->read_only = dev_read_bool(dev, "read-only");

	return soc->ops->probe(dev);
}

static const struct udevice_id adsp_otp_ids[] = {
#if IS_ENABLED(CONFIG_ADSP_OTP_SC58X)
	{ .compatible = "adi,adsp-sc589-otp", .data = (ulong)&adi_sc58x_soc },
#endif
#if IS_ENABLED(CONFIG_ADSP_OTP_SC59X)
	{ .compatible = "adi,adsp-sc594-otp", .data = (ulong)&adi_sc594_soc },
	{ .compatible = "adi,adsp-sc598-otp", .data = (ulong)&adi_sc598_soc },
#endif
#if IS_ENABLED(CONFIG_ADSP_OTP_SC84X)
	{ .compatible = "adi,adsp-sc846-otp", .data = (ulong)&adi_sc84x_soc },
#endif
	{ }
};

U_BOOT_DRIVER(adsp_otp) = {
	.name = "adsp-otp",
	.id = UCLASS_MISC,
	.of_match = adsp_otp_ids,
	.probe = adsp_otp_probe,
	.priv_auto = sizeof(struct adsp_otp_priv),
	.ops = &adsp_otp_misc_ops,
};
