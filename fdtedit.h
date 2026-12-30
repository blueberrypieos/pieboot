/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef PIEBOOT_FDTEDIT_H
#define PIEBOOT_FDTEDIT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct fdt_range {
	uint64_t base, size;
};

/* What the loader tells pieboot, as a Linux bootloader would: in /chosen, but for RAM. */
struct fdt_boot {
	const char *bootargs;           /* NULL: keep the tree's */
	uint64_t initrd_start, initrd_end;
	uint64_t fb_base;               /* 0: no framebuffer */
	uint32_t fb_width, fb_height, fb_stride;
	const uint8_t *seed;            /* rng-seed; NULL: keep the tree's */
	uint32_t seed_size;
	const struct fdt_range *ram;    /* /memory nodes for a tree that has none that say anything */
	unsigned nram;
};

/* The size of the tree at blob, or 0 if it isn't one that fdt_edit can take, in max bytes. */
size_t fdt_total_size(const void *blob, size_t max);
/* Room for fdt_edit's output. */
size_t fdt_edit_size(const void *blob, const struct fdt_boot *b);
/* Whether a memory node gives any RAM, and the lowest range. Firmware fills it in; a tree from a build has none. */
bool fdt_has_memory(const void *blob, struct fdt_range *lowest);
/* A property of the root node, or NULL. */
const void *fdt_root_prop(const void *blob, const char *name, uint32_t *len);

/* The names a machine has, from its firmware. Any may be NULL. */
struct machine_names {
	const void *tree;               /* the firmware's own device tree */
	const char *vendor, *product;   /* from SMBIOS */
};

/*
 * How well the device tree at blob fits the machine: 0 not at all, else the
 * higher the better. It fits if its root's "pie,machine-names", a list of
 * strings, has the machine's "VENDOR PRODUCT", or a root compatible or the
 * model of the firmware's tree. A name that ends in * stands for all that
 * start with it. Less well, if its first compatible is one of the firmware's
 * tree; the earlier there, the better.
 */
unsigned fdt_fits(const void *blob, const struct machine_names *names);
/* Write the tree at blob, with b in /chosen, to out. The new size, or 0. */
size_t fdt_edit(const void *blob, const struct fdt_boot *b, void *out, size_t outlen);

#endif
