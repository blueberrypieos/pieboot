/* SPDX-License-Identifier: BSD-2-Clause */
#include "place.h"

bool
place_subtract(struct place_range *ram, unsigned *n, unsigned max, struct place_range busy)
{
	if (busy.end < busy.base || *n > max) {
		return false;
	}
	if (busy.end == busy.base) {
		return true;
	}
	for (unsigned i = 0; i < *n;) {
		if (busy.end <= ram[i].base || busy.base >= ram[i].end) {
			i++;
		} else if (busy.base <= ram[i].base && busy.end >= ram[i].end) {
			for (unsigned j = i + 1; j < *n; j++) {
				ram[j - 1] = ram[j];
			}
			(*n)--;
		} else if (busy.base <= ram[i].base) {
			ram[i++].base = busy.end;
		} else if (busy.end >= ram[i].end) {
			ram[i++].end = busy.base;
		} else {
			if (*n == max) {
				return false;
			}
			for (unsigned j = *n; j > i + 1; j--) {
				ram[j] = ram[j - 1];
			}
			ram[i + 1] = (struct place_range){ busy.end, ram[i].end };
			ram[i].end = busy.base;
			(*n)++;
			i += 2;
		}
	}
	return true;
}

/* The lowest address at or above pa congruent to offset modulo align, or 0 past the top. */
static uint64_t
congruent_at(uint64_t pa, uint64_t align, uint64_t offset)
{
	uint64_t a = (pa & ~(align - 1)) + offset;
	if (a < pa) {
		a += align;
	}
	return a >= pa ? a : 0;
}

/*
 * The lowest fit starts at the first congruent address at or above low or
 * above the end of a busy range: one place lower, either it was below low
 * or a busy range overlapped it, and that one ends just below here.
 */
bool
place_lowest(struct place_range ram, uint64_t low, uint64_t align, uint64_t offset,
    uint64_t size, const struct place_range *busy, unsigned n, uint64_t *out)
{
	bool found = false;
	uint64_t best = 0;

	if (low < ram.base) {
		low = ram.base;
	}
	for (unsigned i = 0; i <= n; i++) {
		uint64_t from = i < n ? busy[i].end : low;
		if (from < low) {
			from = low;
		}
		uint64_t pa = congruent_at(from, align, offset);
		if (pa < from || pa >= ram.end || ram.end - pa < size || (found && pa >= best)) {
			continue;
		}
		bool clear = true;
		for (unsigned j = 0; j < n && clear; j++) {
			clear = busy[j].end <= pa || busy[j].base >= pa + size || busy[j].base >= busy[j].end;
		}
		if (clear) {
			best = pa;
			found = true;
		}
	}
	if (found) {
		*out = best;
	}
	return found;
}

bool
place_in_ranges(const struct place_range *ram, unsigned nram, uint64_t low, uint64_t align,
    uint64_t offset, uint64_t size, uint64_t guard, const struct place_range *busy, unsigned nbusy,
    uint64_t *out)
{
	for (unsigned i = 0; i < nram; i++) {
		struct place_range range = ram[i];
		if (range.end <= range.base) {
			continue;
		}
		if (range.end - range.base <= guard) {
			continue;
		}
		range.end -= guard;
		if (place_lowest(range, low, align, offset, size, busy, nbusy, out)) {
			return true;
		}
	}
	return false;
}

unsigned
place_hole_count(const struct place_range *ram, unsigned nram, struct place_range extra)
{
	unsigned holes = nram ? nram - 1 : 0;
	if (nram && extra.end > extra.base) {
		holes++;
		for (unsigned i = 1; i < nram; i++) {
			if (ram[i - 1].end <= extra.end && ram[i].base >= extra.base) {
				holes--;
			}
		}
	}
	return holes;
}

uint64_t
place_firmware_end(struct place_range ram, const struct place_range *nomap, unsigned n)
{
	uint64_t end = ram.base, half = ram.base + (ram.end - ram.base) / 2;
	for (unsigned i = 0; i < n; i++) {
		if (nomap[i].base >= ram.base && nomap[i].base < half && nomap[i].end > end) {
			end = nomap[i].end < ram.end ? nomap[i].end : ram.end;
		}
	}
	end = (end + 0x3fff) & ~0x3fffULL;
	return end < ram.end ? end : ram.end;
}

#define MIB(n) ((uint64_t)(n) << 20)
#define GIB(n) ((uint64_t)(n) << 30)

const struct display_pool_default display_pool_defaults[] = {
	{ "brcm,bcm2711", MIB(96), GIB(1) },
	{ "brcm,bcm2712", MIB(64), GIB(4) },
	{ "rockchip,rk3566", MIB(24), GIB(4) },
	{ "allwinner,sun50i-h700", MIB(24), GIB(2) },
	{ "allwinner,sun50i-h616", MIB(24), GIB(2) },
	{ "allwinner,sun50i-h618", MIB(24), GIB(2) },
	{ "mediatek,mt8189", MIB(64), GIB(4) },
};

const unsigned display_pool_ndefaults = sizeof(display_pool_defaults) / sizeof(display_pool_defaults[0]);
