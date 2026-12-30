/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * pieboot runs with the MMU off, so every access goes to memory by itself.
 * Unpacking a kernel that way takes seconds. This maps what the work needs,
 * one to one, as normal cached memory in 4 KB pages and 2 MB blocks, and
 * turns the MMU and the caches on around it. Only that is mapped: the CPU
 * reads ahead anywhere in normal memory, also in the firmware's, which may
 * answer with an error.
 */
#include "cache.h"
#include "lib.h"

extern uint8_t __image_start[] __attribute__((visibility("hidden")));
extern uint8_t __image_end[] __attribute__((visibility("hidden")));

/*
 * start.S: caches and MMU on with these registers, work(arg), and off again.
 * The lines of start to end, pieboot itself, are dropped before and written
 * back after.
 */
struct mmu {
	uint64_t mair, tcr, ttbr;
	uint64_t start, end;
};
void pieboot_with_mmu(void (*work)(void *arg), void *arg, const struct mmu *mmu);

#define PAGE            0x1000ULL
#define BLOCK           0x200000ULL
#define TABLES          32
#define ENTRIES         512

/* Descriptors: valid, table or page; block. Normal memory (attribute 0), inner shareable, accessed. */
#define D_TABLE         3ULL
#define D_PAGE          3ULL
#define D_BLOCK         1ULL
#define D_NORMAL        (3ULL << 8 | 1ULL << 10)
#define D_AP1           (1ULL << 6)     /* to be set for EL2; for EL1 it would give EL0 the memory */
#define D_ADDRESS       0x0000fffffffff000ULL

static uint64_t tables[TABLES][ENTRIES] __attribute__((aligned(4096)));
static unsigned used;

static uint64_t *
next_table(uint64_t *entry)
{
	if (!(*entry & 1)) {
		if (used == TABLES) {
			return NULL;
		}
		uint64_t *t = tables[used++];
		memset(t, 0, sizeof(tables[0]));
		*entry = (uint64_t)(uintptr_t)t | D_TABLE;
	} else if ((*entry & 3) != D_TABLE) {
		return NULL;                    /* a block there: two ranges in one 2 MB */
	}
	return (uint64_t *)(uintptr_t)(*entry & D_ADDRESS);
}

static bool
map(struct place_range r, uint64_t attributes)
{
	uint64_t at = ALIGN_DOWN(r.base, PAGE), end = ALIGN_UP(r.end, PAGE);
	while (at < end) {
		uint64_t *l1 = next_table(&tables[0][at >> 39 & 511]);
		uint64_t *l2 = l1 ? next_table(&l1[at >> 30 & 511]) : NULL;
		if (!l2) {
			return false;
		}
		uint64_t *e = &l2[at >> 21 & 511];
		if (!(at & (BLOCK - 1)) && end - at >= BLOCK && !(*e & 1)) {
			*e = at | attributes | D_BLOCK;
			at += BLOCK;
			continue;
		}
		if ((*e & 3) == D_BLOCK) {
			at = ALIGN_DOWN(at, BLOCK) + BLOCK;
			continue;
		}
		uint64_t *l3 = next_table(e);
		if (!l3) {
			return false;
		}
		l3[at >> 12 & 511] = at | attributes | D_PAGE;
		at += PAGE;
	}
	return true;
}

struct wrapped {
	void (*work)(void *arg);
	void *arg;
	const struct place_range *ranges;
	unsigned n;
};

/* lib.c's dcache_clean_invalidate() may renew a watchdog, which is not mapped. */
static void
write_back(uint64_t start, uint64_t end)
{
	uint64_t ctr;
	__asm__ volatile ("mrs %0, ctr_el0" : "=r"(ctr));
	uint64_t line = 4ULL << (ctr >> 16 & 0xf);
	for (uint64_t a = start & ~(line - 1); a < end; a += line) {
		__asm__ volatile ("dc civac, %0" : : "r"(a) : "memory");
	}
	dsb_sy();
}

static void
wrapper(void *arg)
{
	struct wrapped *w = arg;
	w->work(w->arg);
	for (unsigned i = 0; i < w->n; i++) {
		write_back(w->ranges[i].base, w->ranges[i].end);
	}
}

bool
with_caches(void (*work)(void *arg), void *arg, const struct place_range *ranges, unsigned n)
{
	uint64_t el, features;
	__asm__ volatile ("mrs %0, CurrentEL" : "=r"(el));
	__asm__ volatile ("mrs %0, id_aa64mmfr0_el1" : "=r"(features));
	if ((features >> 28 & 0xf) == 0xf) {
		return false;                   /* no 4 KB pages */
	}
	el = el >> 2 & 3;
	if (el == 2) {
		uint64_t hcr;
		__asm__ volatile ("mrs %0, hcr_el2" : "=r"(hcr));
		if (hcr >> 34 & 1) {
			return false;           /* E2H: EL2's registers have another layout */
		}
	} else if (el != 1) {
		return false;
	}

	memset(tables[0], 0, sizeof(tables[0]));
	used = 1;
	uint64_t attributes = D_NORMAL | (el == 2 ? D_AP1 : 0);
	struct place_range image = { (uint64_t)(uintptr_t)__image_start, ALIGN_UP((uint64_t)(uintptr_t)__image_end, PAGE) };
	if (!map(image, attributes)) {
		return false;
	}
	for (unsigned i = 0; i < n; i++) {
		if (!map(ranges[i], attributes)) {
			return false;
		}
		/* Lines the firmware left: none may hide what is in memory, or land on it later. */
		dcache_clean_invalidate(ranges[i].base, ranges[i].end);
	}

	uint64_t size = MIN(features & 0xf, 5);         /* physical addresses, 48 bits at most */
	/* 48 bits of addresses, tables in cached, inner shareable memory, 4 KB pages. */
	uint64_t tcr = 16 | 1 << 8 | 1 << 10 | 3 << 12;
	if (el == 2) {
		tcr |= size << 16 | 1ULL << 23 | 1ULL << 31;    /* the bits that are always 1 */
	} else {
		tcr |= size << 32 | 16 << 16 | 1ULL << 23 | 2ULL << 30;         /* the upper half off */
	}
	struct mmu mmu = { .mair = 0xff, .tcr = tcr, .ttbr = (uint64_t)(uintptr_t)tables[0], .start = image.base, .end = image.end };
	struct wrapped w = { work, arg, ranges, n };
	pieboot_with_mmu(wrapper, &w, &mmu);
	return true;
}
