/* SPDX-License-Identifier: BSD-2-Clause */
#include "macho.h"

#define MH_MAGIC_64              0xfeedfacf
#define CPU_TYPE_ARM64           0x0100000c
#define MH_EXECUTE               0x2
#define LC_SEGMENT_64            0x19
#define LC_UNIXTHREAD            0x5
#define ARM_THREAD_STATE64       6
#define THREAD_SIZE              (16 + 33 * 8)  /* of its command: up to the pc */
#define KERNEL_SPAN_MAX          (1ULL << 30)

struct mach_header_64 {
	uint32_t magic, cputype, cpusubtype, filetype, ncmds, sizeofcmds, flags, reserved;
};

struct load_command {
	uint32_t cmd, cmdsize;
};

struct segment_command_64 {
	uint32_t cmd, cmdsize;
	char segname[16];
	uint64_t vmaddr, vmsize, fileoff, filesize;
	uint32_t maxprot, initprot, nsects, flags;
};

#define FOREACH_LC(k, lc) \
	for (const struct load_command *lc = (const void *)((k)->data + sizeof(struct mach_header_64)), \
	    *lc##_end = (const void *)((const uint8_t *)lc + ((const struct mach_header_64 *)(k)->data)->sizeofcmds); \
	    lc < lc##_end; lc = (const void *)((const uint8_t *)lc + lc->cmdsize))

const char *
macho_inspect(const void *data, size_t size, size_t have, struct kernel_image *k)
{
	const struct mach_header_64 *mh = data;

	if ((uintptr_t)data & 7) {
		return "the kernel is not aligned";
	}
	if (have < sizeof(*mh) || mh->magic != MH_MAGIC_64) {
		return "the kernel is not a 64-bit Mach-O";
	}
	if (mh->cputype != CPU_TYPE_ARM64 || mh->filetype != MH_EXECUTE) {
		return "the kernel is not an arm64 MH_EXECUTE";
	}
	if (mh->sizeofcmds > have - sizeof(*mh)) {
		return "the kernel's load commands are cut short";
	}
	k->data = data;
	k->size = size;
	k->vbase = UINT64_MAX;
	k->vend = 0;
	k->entry = 0;

	/* Every command within the list, so that FOREACH_LC ends. */
	for (uint32_t at = 0, left; (left = mh->sizeofcmds - at) != 0;) {
		const struct load_command *lc = (const void *)((const uint8_t *)(mh + 1) + at);
		if (left < sizeof(*lc) || lc->cmdsize < sizeof(*lc) || lc->cmdsize > left || (lc->cmdsize & 7) ||
		    (lc->cmd == LC_SEGMENT_64 && lc->cmdsize < sizeof(struct segment_command_64)) ||
		    (lc->cmd == LC_UNIXTHREAD && lc->cmdsize < THREAD_SIZE)) {
			return "the kernel's load commands are damaged";
		}
		at += lc->cmdsize;
	}
	FOREACH_LC(k, lc) {
		if (lc->cmd == LC_SEGMENT_64) {
			const struct segment_command_64 *seg = (const void *)lc;
			if (!seg->vmsize) {
				continue;
			}
			if (seg->fileoff > size || seg->filesize > size - seg->fileoff) {
				return "a segment of the kernel is past the end of its file";
			}
			if (seg->vmaddr + seg->vmsize < seg->vmaddr) {
				return "a segment of the kernel is past the end of memory";
			}
			k->vbase = MIN(k->vbase, seg->vmaddr);
			k->vend = MAX(k->vend, seg->vmaddr + seg->vmsize);
		} else if (lc->cmd == LC_UNIXTHREAD) {
			const uint32_t *t = (const uint32_t *)(lc + 1);
			if (t[0] == ARM_THREAD_STATE64) {
				/* x0-x28, fp, lr, sp, then pc */
				memcpy(&k->entry, (const uint8_t *)(t + 2) + 32 * 8, sizeof(k->entry));
			}
		}
	}
	if (k->vbase == UINT64_MAX || !k->entry) {
		return "the kernel has no segments or no LC_UNIXTHREAD entry point";
	}
	if (k->vend - k->vbase > KERNEL_SPAN_MAX || k->entry < k->vbase || k->entry >= k->vend) {
		return "the kernel's segments or entry point are damaged";
	}
	return NULL;
}

const char *
macho_inspect_part(const struct blob *b, void *head, struct kernel_image *k)
{
	if (!b->lz4) {
		return macho_inspect(b->data, b->size, b->size, k);
	}
	if (!blob_unpack(b, head, MACHO_HEAD, false, NULL)) {
		return "the kernel cannot be unpacked";
	}
	return macho_inspect(head, b->size, MIN(b->size, MACHO_HEAD), k);
}

const char *
macho_check(const struct payload *pl, void *head)
{
	struct kernel_image k;
	const char *why = pl->kernel.data ? macho_inspect_part(&pl->kernel, head, &k) : NULL;
	for (unsigned i = 0; !why && i < pl->nkernels; i++) {
		why = macho_inspect_part(&pl->kernels[i].image, head, &k);
	}
	return why;
}

/*
 * n bytes, and zeroes after them up to size. Not memcpy() and memset(),
 * which may renew a watchdog: with the caches on that is not mapped.
 */
static void
fill(uint8_t *dst, const uint8_t *src, uint64_t n, uint64_t size)
{
	uint64_t i = 0;
	if (!(((uintptr_t)dst | (uintptr_t)src) & 7)) {
		for (; i + 8 <= n; i += 8) {
			*(volatile uint64_t *)(void *)(dst + i) = *(const uint64_t *)(const void *)(src + i);
		}
	}
	for (; i < n; i++) {
		*(volatile uint8_t *)(dst + i) = src[i];
	}
	for (; i < size && ((uintptr_t)(dst + i) & 7); i++) {
		*(volatile uint8_t *)(dst + i) = 0;
	}
	for (; i + 8 <= size; i += 8) {
		*(volatile uint64_t *)(void *)(dst + i) = 0;
	}
	for (; i < size; i++) {
		*(volatile uint8_t *)(dst + i) = 0;
	}
}

void
macho_load(const struct kernel_image *k, const uint8_t *file, uint64_t virt_base, uint64_t phys_base, bool plain)
{
	FOREACH_LC(k, lc) {
		const struct segment_command_64 *seg = (const void *)lc;
		if (lc->cmd != LC_SEGMENT_64 || !seg->vmsize) {
			continue;
		}
		uint8_t *dst = (uint8_t *)(uintptr_t)(phys_base + (seg->vmaddr - virt_base));
		uint64_t n = MIN(seg->filesize, seg->vmsize);
		if (plain) {
			fill(dst, file + seg->fileoff, n, seg->vmsize);
		} else {
			memcpy(dst, file + seg->fileoff, n);
			memset(dst + n, 0, seg->vmsize - n);
		}
	}
}

void
macho_job(void *arg)
{
	struct macho_job *j = arg;
	j->why = NULL;
	uint64_t t0 = read_cntpct();
	if (!blob_good(j->blob, j->renew)) {
		j->why = "has a wrong checksum";
		return;
	}
	uint64_t t1 = read_cntpct();
	if (j->blob->lz4) {
		if (!blob_unpack(j->blob, j->room, j->blob->size, j->cached, j->renew)) {
			j->why = "cannot be unpacked";
			return;
		}
		j->k->data = j->room;
	}
	uint64_t t2 = read_cntpct();
	macho_load(j->k, j->blob->lz4 ? j->room : j->blob->data, j->virt_base, j->phys_base, j->cached);
	j->ticks[0] = t1 - t0;
	j->ticks[1] = t2 - t1;
	j->ticks[2] = read_cntpct() - t2;
}

void
macho_print(const struct kernel_image *k, uint64_t virt_base, uint64_t phys_base)
{
	FOREACH_LC(k, lc) {
		const struct segment_command_64 *seg = (const void *)lc;
		if (lc->cmd != LC_SEGMENT_64 || !seg->vmsize) {
			continue;
		}
		char name[17];
		memcpy(name, seg->segname, 16);
		name[16] = 0;
		printf("  %s: va 0x%lx pa 0x%lx size 0x%lx\n", name, seg->vmaddr,
		    phys_base + (seg->vmaddr - virt_base), seg->vmsize);
	}
}
