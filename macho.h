/* SPDX-License-Identifier: BSD-2-Clause */
/* Loading the xnu kernel Mach-O. */
#ifndef PIEBOOT_MACHO_H
#define PIEBOOT_MACHO_H
#include "bundle.h"
#include "lib.h"

/* As much of a kernel as has its load commands. */
#define MACHO_HEAD       0x10000

struct kernel_image {
	const uint8_t *data;
	size_t size;
	uint64_t vbase;          /* lowest vmaddr of a non-empty segment */
	uint64_t vend;           /* end of the highest non-empty segment */
	uint64_t entry;          /* LC_UNIXTHREAD pc (virtual) */
};

/*
 * Validate a 64-bit arm64 MH_EXECUTE kernel of size bytes and compute its
 * layout. have is how many of them are at data; the load commands must be
 * in them. NULL, or what is wrong.
 */
const char *macho_inspect(const void *data, size_t size, size_t have, struct kernel_image *k);

/* The same for a kernel in a bundle. head: MACHO_HEAD bytes, for the start of a compressed one. */
const char *macho_inspect_part(const struct blob *b, void *head, struct kernel_image *k);

/* Inspects every kernel of an open bundle: NULL, or what is wrong with the first bad one. */
const char *macho_check(const struct payload *pl, void *head);

/*
 * Copy segments to phys_base + (vmaddr - virt_base), zero-filling. plain:
 * touch nothing else, as with_caches() asks (cache.h).
 */
void macho_load(const struct kernel_image *k, const uint8_t *file, uint64_t virt_base, uint64_t phys_base, bool plain);

/*
 * Check a kernel in a bundle, unpack it if it is compressed, and copy its
 * segments. For with_caches(): only memory is touched, no output.
 */
struct macho_job {
	const struct blob *blob;
	struct kernel_image *k;         /* inspected */
	uint8_t *room;                  /* for the Mach-O file, if it is compressed */
	uint64_t virt_base, phys_base;
	bool cached;
	void (*renew)(void);            /* with the caches off: see lz4.h */
	const char *why;                /* NULL, or what is wrong with the kernel, and nothing copied */
	uint64_t ticks[3];              /* for checking, unpacking and copying */
};
void macho_job(void *arg);

/* Show where each segment went. */
void macho_print(const struct kernel_image *k, uint64_t virt_base, uint64_t phys_base);
#endif
