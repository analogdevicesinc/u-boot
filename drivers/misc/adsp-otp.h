/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * ADI ADSP OTP driver: the interface between the generic part (adsp-otp.c)
 * and the SoC families (adsp-otp-<soc>.c). See doc/board/adi/adsp-otp.rst.
 *
 * adsp-otp.c is the U-Boot driver. It knows no SoC: it parses requests (a
 * "fuse writebuff" buffer or a "fuse prog" word), applies the rules every
 * OTP shares from the SoC's data (struct adsp_otp_soc), and owns the
 * sequence: check, report, apply, verify, lock. A SoC family provides its
 * data and its operations (struct adsp_otp_soc_ops): how the OTP is read,
 * its own rules, and how a checked request is programmed.
 *
 * Adding a SoC family: an adsp-otp-<soc>.c with its data, which starts with
 * its struct adsp_otp_soc and may go on with whatever the SoC code needs,
 * and its compatibles in adsp-otp.c. Families that work in the same way
 * share their code: see adsp-otp-otpc.h.
 *
 * Copyright 2026 Analog Devices Inc.
 */
#ifndef __ADSP_OTP_H
#define __ADSP_OTP_H

#include <adsp_otp.h>
#include <linux/bitops.h>
#include <linux/types.h>

struct udevice;

/* The SoC's data */

/**
 * enum adsp_otp_kind - the kind of a field (struct adsp_otp_field.kind)
 * @ADSP_OTP_DATA: bytes, written with DATA entries
 * @ADSP_OTP_VALUE: a one-word value, written with DATA entries
 * @ADSP_OTP_COUNTER: a counter, advanced with COUNTER entries
 * @ADSP_OTP_READ_ONLY: not written through this driver
 */
enum adsp_otp_kind {
	ADSP_OTP_DATA,
	ADSP_OTP_VALUE,
	ADSP_OTP_COUNTER,
	ADSP_OTP_READ_ONLY,
};

/**
 * struct adsp_otp_field - one field of the OTP area
 * @name: field name, as in the SoC's OTP layout
 * @offset: byte offset in the OTP area, 4-byte aligned
 * @words: size in 32-bit words
 * @kind: what the field holds (ADSP_OTP_*)
 * @val_mask: ADSP_OTP_VALUE: the bits the value may use
 * @counter_max: ADSP_OTP_COUNTER: the largest value, or 0 if the limit is
 *	enforced by the SoC's check()
 * @soc_data: for the SoC code: its own data on the field, in a structure
 *	of its own (e.g. how its boot ROM programs the field), or NULL; not
 *	used by adsp-otp.c
 */
struct adsp_otp_field {
	const char *name;
	u16 offset;
	u8 words;
	u8 kind;
	u32 val_mask;
	u32 counter_max;
	const void *soc_data;
};

/**
 * struct adsp_otp_guard - bytes that must never be written through this
 * driver, although they lie inside a writable field
 * @offset: byte offset, a multiple of the SoC's write size
 * @bytes: size in bytes, a multiple of the SoC's write size
 * @reason: why the bytes are guarded, for diagnostics
 */
struct adsp_otp_guard {
	u16 offset;
	u16 bytes;
	const char *reason;
};

/**
 * enum adsp_otp_lock_state - the lock state that
 * adsp_otp_soc_ops.lock_state() reports
 * @ADSP_OTP_OPEN: not locked
 * @ADSP_OTP_LOCK_PENDING: lock programmed, effective at reset
 * @ADSP_OTP_LOCKED: locked
 * @ADSP_OTP_UNLOCKED: "unlocked" (failure analysis) part
 */
enum adsp_otp_lock_state {
	ADSP_OTP_OPEN,
	ADSP_OTP_LOCK_PENDING,
	ADSP_OTP_LOCKED,
	ADSP_OTP_UNLOCKED,
};

/* A request */

/**
 * struct adsp_otp_request - one write request: the OTP before, the data
 * asked for and the result, built and checked before anything is
 * programmed
 * @flags: buffer flags (ADSP_OTP_BUF_FLAG_* and SoC flags)
 * @cur: current OTP content, an image of the OTP area in OTP byte order
 *	(byte n at offset n)
 * @want: requested content; write units that are 0 are not requested
 * @merged: the content after the request: @cur plus @delta
 * @delta: the write units to program: requested and blank in @cur
 * @readback: what the OTP reads back once programmed, filled in by
 *	adsp_otp_verify_field()
 * @units: number of write units in @delta
 * @counter: the counter field a COUNTER entry advances, or NULL
 * @count: current value of @counter
 * @new_count: requested value of @counter
 *
 * The SoC's prepare() sees @cur, @want and @flags and may add data with
 * adsp_otp_request_add(); its check() and apply() see the whole request,
 * read-only. @merged, @delta and @units are valid from check() on.
 */
struct adsp_otp_request {
	u32 flags;
	u32 *cur;
	u32 *want;
	u32 *merged;
	u32 *delta;
	u32 *readback;
	unsigned int units;
	const struct adsp_otp_field *counter;
	u32 count;
	u32 new_count;
};

/* The SoC's operations */

/**
 * struct adsp_otp_soc_ops - what a SoC family does
 * @probe: set up the SoC's state (adsp_otp_set_soc_priv())
 * @lock_state: an enum adsp_otp_lock_state, or -errno
 * @read: read @words 32-bit words at byte @offset, a range within one
 *	field, into @data (anywhere, e.g. on the stack), in OTP byte order;
 *	whatever cannot be read in the current state reads as 0
 * @read_counter: read the value of the counter @field
 * @prepare: optional: add data to a request, before the generic check,
 *	e.g. copies requested by SoC flags
 * @check: optional: the SoC's own rules for a request, after the generic
 *	ones, e.g. that the part still boots and the conditions for locking.
 *	It can only refuse a request, never relax the generic rules.
 * @apply: program a checked request: the write units of @req->delta and,
 *	if @req->counter, the counter to @req->new_count, in the order the
 *	SoC needs, with whatever must surround it (e.g. stopping other
 *	cores). It may verify as it goes (adsp_otp_verify_field()); the
 *	generic code verifies the whole request afterwards. Never locks.
 * @lock: lock the part; called by the generic code once the request has
 *	been applied and verified
 * @load_library: NULL unless the OTP of the SoC family is programmed
 *	through an OTP library (include/adsp_otp_lib.h). Load the library
 *	carried by a buffer (@size bytes at @lib) for the request that
 *	follows. @lib points into the buffer and is not used after the
 *	function returns.
 * @unload_library: required if @load_library is set: unload the library
 *	once the request has been processed
 */
struct adsp_otp_soc_ops {
	int (*probe)(struct udevice *dev);
	int (*lock_state)(struct udevice *dev);
	int (*read)(struct udevice *dev, unsigned int offset, u32 *data,
		    unsigned int words);
	int (*read_counter)(struct udevice *dev,
			    const struct adsp_otp_field *field, u32 *count);
	int (*prepare)(struct udevice *dev, struct adsp_otp_request *req);
	int (*check)(struct udevice *dev, const struct adsp_otp_request *req);
	int (*apply)(struct udevice *dev, const struct adsp_otp_request *req);
	int (*lock)(struct udevice *dev);
	int (*load_library)(struct udevice *dev, const void *lib,
			    unsigned int size);
	void (*unload_library)(struct udevice *dev);
};

/**
 * struct adsp_otp_soc - a SoC family
 * @name: SoC family name, for messages
 * @id: SoC family identifier of writebuff buffers
 * @flags: the SoC flags (bits 16-31) it accepts
 * @fields: OTP fields, sorted by offset, not overlapping
 * @nfields: number of @fields
 * @size: size of the OTP area: end of the last field
 * @write_size: the OTP's write unit in bytes (1, 2 or 4): buffer data
 *	must be aligned to it and a multiple of it, and each unit can be
 *	programmed once
 * @guards: bytes never to be written
 * @nguards: number of @guards
 * @ops: the SoC's operations
 */
struct adsp_otp_soc {
	const char *name;
	u32 id;
	u32 flags;
	const struct adsp_otp_field *fields;
	unsigned int nfields;
	unsigned int size;
	unsigned int write_size;
	const struct adsp_otp_guard *guards;
	unsigned int nguards;
	const struct adsp_otp_soc_ops *ops;
};

/* Helpers for the SoC code, provided by adsp-otp.c */

/**
 * adsp_otp_field_bytes() - get the size of a field in bytes
 * @f: the field
 *
 * Return: the size of the field in bytes.
 */
static inline unsigned int adsp_otp_field_bytes(const struct adsp_otp_field *f)
{
	return f->words * sizeof(u32);
}

/**
 * adsp_otp_word() - get a word of an image of the OTP area
 * @image: the image, which is indexed like the OTP area
 * @offset: OTP byte offset of the word
 *
 * Return: the word.
 */
static inline u32 adsp_otp_word(const u32 *image, unsigned int offset)
{
	return image[offset / 4];
}

/**
 * adsp_otp_get_soc() - get the SoC family of an OTP device
 * @dev: the OTP device
 *
 * Return: the SoC family.
 */
const struct adsp_otp_soc *adsp_otp_get_soc(struct udevice *dev);

/**
 * adsp_otp_soc_priv() - get the private data of the SoC code
 * @dev: the OTP device
 *
 * Return: the pointer that was set with adsp_otp_set_soc_priv().
 */
void *adsp_otp_soc_priv(struct udevice *dev);

/**
 * adsp_otp_set_soc_priv() - set the private data of the SoC code
 * @dev: the OTP device
 * @soc_priv: the private data
 */
void adsp_otp_set_soc_priv(struct udevice *dev, void *soc_priv);

/**
 * adsp_otp_field_at() - find the field that contains a byte of the OTP area
 * @soc: the SoC family
 * @pos: OTP byte offset
 *
 * Return: the field, or NULL if the byte is in a reserved gap.
 */
const struct adsp_otp_field *adsp_otp_field_at(const struct adsp_otp_soc *soc,
					       unsigned int pos);

/**
 * adsp_otp_request_add() - request bytes at an OTP offset
 * @dev: the OTP device
 * @req: the request
 * @offset: OTP byte offset, a multiple of the SoC's write size
 * @data: the bytes, in OTP address order (lowest address first)
 * @len: number of bytes, a non-zero multiple of the SoC's write size
 *
 * Write units that are 0 are not requested. The others must lie in
 * writable fields, outside the guarded bytes, and agree with whatever the
 * request already holds for them.
 *
 * Return: 0 or -errno.
 */
int adsp_otp_request_add(struct udevice *dev, struct adsp_otp_request *req,
			 unsigned int offset, const void *data,
			 unsigned int len);

/**
 * adsp_otp_request_programs() - whether a request programs any byte of a
 * range
 * @req: a request, from the SoC's check() on
 * @offset: OTP byte offset
 * @bytes: size of the range in bytes
 *
 * Return: true if a byte in the range will be programmed.
 */
bool adsp_otp_request_programs(const struct adsp_otp_request *req,
			       unsigned int offset, unsigned int bytes);

/**
 * adsp_otp_verify_field() - check that a field reads back as a request
 * expects
 * @dev: the OTP device
 * @req: the request, applied
 * @field: the field
 *
 * A field reads back (into @req->readback) as @req->merged, except the
 * counter that @req advances, which must read @req->new_count. Mismatches
 * are reported by position, not value: the field may hold key material.
 *
 * Return: 0, -EIO on a mismatch, or -errno.
 */
int adsp_otp_verify_field(struct udevice *dev,
			  const struct adsp_otp_request *req,
			  const struct adsp_otp_field *field);

/* SoC families: their data, each starting with its struct adsp_otp_soc */
struct adi_sc58x_soc;
extern const struct adi_sc58x_soc adi_sc58x_soc;
struct adsp_otpc_soc;
extern const struct adsp_otpc_soc adi_sc594_soc;
extern const struct adsp_otpc_soc adi_sc598_soc;
extern const struct adsp_otpc_soc adi_sc84x_soc;

#endif /* __ADSP_OTP_H */
