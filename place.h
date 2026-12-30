/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * Where the kernel goes in physical memory (main.c). Plain arithmetic, no
 * hardware: place-test.c runs it on the build host (make test).
 */
#ifndef PIEBOOT_PLACE_H
#define PIEBOOT_PLACE_H

#include <stdbool.h>
#include <stdint.h>

struct place_range {
	uint64_t base, end;             /* [base, end) */
};

/*
 * The lowest address in ram at or above low that is congruent to offset
 * modulo align (a power of two) and from which size bytes fit in ram
 * clear of every one of the n busy ranges; false if there is none.
 */
bool place_lowest(struct place_range ram, uint64_t low, uint64_t align, uint64_t offset,
    uint64_t size, const struct place_range *busy, unsigned n, uint64_t *out);

/* Remove busy from sorted, disjoint RAM ranges; false if a split would exceed max. */
bool place_subtract(struct place_range *ram, unsigned *n, unsigned max, struct place_range busy);

/*
 * Where the firmware's memory at the start of ram ends: the highest end,
 * rounded up to 16 KB, of the n ranges in nomap that start in ram's first
 * half; ram.base if there is none.
 */
uint64_t place_firmware_end(struct place_range ram, const struct place_range *nomap, unsigned n);

bool place_in_ranges(const struct place_range *ram, unsigned nram, uint64_t low, uint64_t align,
    uint64_t offset, uint64_t size, uint64_t guard, const struct place_range *busy, unsigned nbusy,
    uint64_t *out);

unsigned place_hole_count(const struct place_range *ram, unsigned nram, struct place_range extra);

/* The display pool's default size on boards whose root is compatible, and the end of the display's reach. */
struct display_pool_default {
	const char *compatible;
	uint64_t size, reach;
};

extern const struct display_pool_default display_pool_defaults[];
extern const unsigned display_pool_ndefaults;

#endif
