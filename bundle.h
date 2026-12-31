/* SPDX-License-Identifier: BSD-2-Clause */
/* The pieboot bundle: the kernels, and what goes with them, in one file (mkbundle.py). */
#ifndef PIEBOOT_BUNDLE_H
#define PIEBOOT_BUNDLE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define MAX_KERNELS     16

/* A part of a bundle, as it is stored. */
struct blob {
	const uint8_t *data;
	size_t stored;                  /* bytes at data */
	size_t size;                    /* bytes unpacked */
	bool lz4;
	bool has_crc;                   /* crc is that of the stored bytes: version 3 */
	uint32_t crc;
};

struct payload {
	struct blob kernel;             /* the only one, or the one that was selected */
	struct blob ramdisk;
	const char *bootargs;
	size_t bootargs_size;
	/* From version 2 on: the kernels by name, and their table. */
	struct {
		char name[17];
		struct blob image;
	} kernels[MAX_KERNELS];
	unsigned nkernels, dropped;     /* dropped: more than fit here */
	const char *table;
	size_t table_size;
	uint32_t version;               /* 0: a bare kernel */
};

/*
 * Opens the size bytes at p, a bundle or a bare Mach-O kernel. NULL, or what
 * is wrong. Nothing in the bundle has to be aligned but uncompressed kernels.
 */
const char *bundle_open(const void *p, size_t size, struct payload *out);

/* Checks the checksums of every part of an open bundle: NULL, or what is damaged. Reads it all. */
const char *bundle_check(const struct payload *pl);

/* Unpacks a part into the room bytes at dst, or only its start; false if it is damaged. words and renew: see lz4.h. */
bool blob_unpack(const struct blob *b, void *dst, size_t room, bool words, void (*renew)(void));

/* Whether the stored bytes are what the bundle says. renew: see lz4.h. */
bool blob_good(const struct blob *b, void (*renew)(void));

#endif
