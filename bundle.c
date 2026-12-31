/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * Reading bundles (mkbundle.py has the format). Plain data in and out, no
 * hardware: a host test builds it too.
 */
#include "bundle.h"
#include "crc32.h"
#include "lib.h"
#include "lz4.h"

#define BUNDLE_MAGIC    "PIEBUNDL"
#define MACHO_MAGIC     0xfeedfacfU
#define METHOD_STORED   0U
#define METHOD_LZ4      1U
#define SIZE_LIMIT      (1ULL << 32)

/* Versions 1 and 2. */
struct header {
	char magic[8];
	uint32_t version;
	uint32_t count;
};

struct entry {
	char name[16];
	uint64_t offset;
	uint64_t size;
};

/* Version 3: crc is of the header, with 0 in its place, and the entries. */
struct header3 {
	struct header h;
	uint32_t crc;
	uint32_t zero;
};

struct entry3 {
	struct entry e;                 /* its size is what is stored */
	uint64_t unpacked;
	uint32_t method;
	uint32_t crc;                   /* of the stored bytes */
};

static bool
named(const char name[16], const char *want)
{
	return !strncmp(name, want, 16);
}

/* What an entry's name says it is. */
static const char *
place_entry(struct payload *out, const char name[16], struct blob b)
{
	if (named(name, "kernel")) {
		out->kernel = b;
	} else if (!strncmp(name, "kernel.", 7)) {
		if (out->nkernels == MAX_KERNELS) {
			out->dropped++;
			return NULL;
		}
		memset(out->kernels[out->nkernels].name, 0, sizeof(out->kernels[0].name));
		memcpy(out->kernels[out->nkernels].name, name + 7, 9);
		out->kernels[out->nkernels++].image = b;
	} else if (named(name, "ramdisk")) {
		out->ramdisk = b;
	} else if (named(name, "kernels") || named(name, "bootargs")) {
		if (b.lz4) {
			return "its table or boot-args are compressed";
		}
		if (named(name, "kernels")) {
			out->table = (const char *)b.data;
			out->table_size = b.size;
		} else {
			out->bootargs = (const char *)b.data;
			out->bootargs_size = b.size;
		}
	}
	return NULL;
}

const char *
bundle_open(const void *data, size_t size, struct payload *out)
{
	const uint8_t *p = data;
	struct header h;
	uint32_t magic;

	memset(out, 0, sizeof(*out));
	if (size < sizeof(h)) {
		return "it is too short";
	}
	memcpy(&magic, p, sizeof(magic));
	if (magic == MACHO_MAGIC) {
		out->kernel = (struct blob){ .data = p, .stored = size, .size = size };
		return NULL;
	}
	memcpy(&h, p, sizeof(h));
	if (memcmp(h.magic, BUNDLE_MAGIC, 8)) {
		return "it is neither a Mach-O kernel nor a pieboot bundle";
	}
	if (h.version < 1 || h.version > 3) {
		return "it is a bundle of a version this pieboot does not know";
	}
	out->version = h.version;
	size_t first = sizeof(h), each = sizeof(struct entry);
	if (h.version == 3) {
		struct header3 h3;
		first = sizeof(h3);
		each = sizeof(struct entry3);
		if (size < first || h.count > (size - first) / each) {
			return "its list is longer than the file";
		}
		memcpy(&h3, p, sizeof(h3));
		uint32_t want = h3.crc;
		h3.crc = 0;
		if (crc32(crc32(0, (const uint8_t *)&h3, sizeof(h3)), p + first, h.count * each) != want) {
			return "its list has a wrong checksum";
		}
	}
	if (h.count > (size - first) / each) {
		return "its list is longer than the file";
	}
	for (uint32_t i = 0; i < h.count; i++) {
		struct entry3 e;
		memset(&e, 0, sizeof(e));
		memcpy(&e, p + first + i * each, each);
		if (e.e.offset > size || e.e.size > size - e.e.offset) {
			return "a part of it is past the end of the file";
		}
		struct blob b = { .data = p + e.e.offset, .stored = e.e.size, .size = e.e.size };
		if (h.version == 3) {
			if (e.method > METHOD_LZ4 || e.unpacked >= SIZE_LIMIT ||
			    (e.method == METHOD_STORED && e.unpacked != e.e.size)) {
				return "a part of it is packed in a way this pieboot does not know";
			}
			b.size = e.unpacked;
			b.lz4 = e.method == METHOD_LZ4;
			b.has_crc = true;
			b.crc = e.crc;
		}
		const char *why = place_entry(out, e.e.name, b);
		if (why) {
			return why;
		}
		/* Read as text later, so checked here: it is short. */
		if (b.has_crc && (named(e.e.name, "kernels") || named(e.e.name, "bootargs")) && !blob_good(&b, NULL)) {
			return "its table or boot-args have a wrong checksum";
		}
	}
	return out->kernel.data || out->nkernels ? NULL : "it has no kernel";
}

bool
blob_good(const struct blob *b, void (*renew)(void))
{
	uint32_t crc = 0;
	size_t at = 0;
	for (; b->has_crc && renew && b->stored - at > LZ4_RENEW; at += LZ4_RENEW) {
		crc = crc32(crc, b->data + at, LZ4_RENEW);
		renew();
	}
	return !b->has_crc || crc32(crc, b->data + at, b->stored - at) == b->crc;
}

const char *
bundle_check(const struct payload *pl)
{
	for (unsigned i = 0; i < pl->nkernels; i++) {
		if (!blob_good(&pl->kernels[i].image, NULL)) {
			return "a kernel in it has a wrong checksum";
		}
	}
	return blob_good(&pl->kernel, NULL) && blob_good(&pl->ramdisk, NULL) ? NULL : "a part of it has a wrong checksum";
}

bool
blob_unpack(const struct blob *b, void *dst, size_t room, bool words, void (*renew)(void))
{
	room = MIN(room, b->size);
	if (!b->lz4) {
		memcpy(dst, b->data, room);
		return true;
	}
	return !room || lz4_unpack(b->data, b->stored, dst, room, words, renew) == (int64_t)room;
}
