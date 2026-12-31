/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * pieboot: start xnu from arm64 Linux-style boot firmware.
 *
 * Input:  x0 = FDT. The xnu kernel (and optionally a RAM disk and extra
 *         boot-args) arrives as the initrd: either a bare Mach-O kernel or
 *         a pieboot bundle (see mkbundle.py), which may hold one kernel per
 *         SoC; select_kernel() picks one by the device tree and the CPU.
 * Output: the kernel entered at EL1, MMU off, x0 = boot_args, with an xnu
 *         device tree describing the machine.
 *
 * Physical layout, as low in the first RAM range as it fits above this
 * image (place_kernel()):
 *
 *   physBase                     <- virtBase (kernel VA rounded down to 2MB)
 *   kernel segments              at physBase + (vmaddr - virtBase)
 *   xnu device tree
 *   RAM disk (optional)
 *   boot_args
 *   topOfKernelData; the kernel owns everything up to the end of RAM,
 *   the firmware's FDT and initrd included once it runs.
 */

#include "adt.h"
#include "boot_args.h"
#include "bundle.h"
#include "cache.h"
#include "coreboot.h"
#include "mtkovl.h"
#include "mtkwdt.h"
#include "fdt.h"
#include "macho.h"
#include "uart.h"
#include "psci.h"
#include "mbox.h"
#include "fallback.h"
#include "fbcon.h"
#include "led.h"
#include "place.h"
#include "rkdisplay.h"
#include "rkdsi.h"
#include "sundisplay.h"

#define SZ_16K           0x4000ULL
#define SZ_2M            0x200000ULL
/*
 * The kernel's bootstrap page tables (start.s) map it with L2 blocks, so
 * physBase and virtBase must agree modulo the L2 block size: 2 MB with 4K
 * pages, 32 MB with 16K pages. 32 MB serves both kernels.
 */
#define KERNEL_L2_BLOCK  0x2000000ULL
#define SOC_DEFAULT "arm64"

extern uint8_t __image_start[] __attribute__((visibility("hidden")));
extern uint8_t __image_end[] __attribute__((visibility("hidden")));

void pieboot_enter_kernel(uint64_t entry_pa, uint64_t boot_args_pa) __attribute__((noreturn));
void pieboot_secondary_entry(void);
/* Read by start.S on every CPU's way into the kernel: give EL1 the GICv3 CPU interface. */
uint32_t pieboot_gic_v3;

/* --- self relocation ------------------------------------------------------- */

struct elf64_rela {
	uint64_t r_offset;
	uint64_t r_info;
	int64_t r_addend;
};

#define R_AARCH64_RELATIVE 1027

extern struct elf64_rela __rela_start[] __attribute__((visibility("hidden")));
extern struct elf64_rela __rela_end[] __attribute__((visibility("hidden")));

void pieboot_relocate(uint64_t base);

void
pieboot_relocate(uint64_t base)
{
	for (struct elf64_rela *r = __rela_start; r < __rela_end; r++) {
		if ((uint32_t)r->r_info == R_AARCH64_RELATIVE) {
			*(uint64_t *)(base + r->r_offset) = base + (uint64_t)r->r_addend;
		}
	}
}

/* --- bundle ------------------------------------------------------------------ */

static void
open_payload(const void *p, size_t size, struct payload *out)
{
	const char *why = bundle_open(p, size, out);
	if (why) {
		panic_nokernel("the initrd cannot be used: %s", why);
	}
	if (out->dropped) {
		printf("pieboot: the bundle has %u kernels; the last %u are ignored, as pieboot takes %u\n",
		    out->nkernels + out->dropped, out->dropped, MAX_KERNELS);
	}
}

/* --- machine description ----------------------------------------------------- */

#define MAX_RAM_RANGES  8
#define KERNEL_DRAM_HOLES_MAX  4
#define H700_KERNEL_PAGE  0x1000ULL

struct machine {
	struct fdt fdt;
	uint64_t ram_base, ram_size;    /* span of all RAM ranges */
	struct place_range ram[MAX_RAM_RANGES];
	unsigned nram;                  /* sorted, merged /memory ranges */
	uint64_t initrd_start, initrd_end;
	uint64_t timebase;
	uint64_t boot_mpidr;
	struct fdt_node *uart;
	struct fdt_node *gic;           /* GICv2 or GICv3 distributor, if any */
	uint64_t ramcons[2];            /* pieboot.ramcons= base and size, if any */
	struct ramcons_log last_log;
	bool shim_psci;                 /* PSCI served by pieboot at EL2 (psci.c) */
	uint64_t io_base, io_end;
	uint32_t next_phandle;
	uint32_t uart_phandle;
	bool mt8189;
	bool uart_kernel;               /* the kernel's console driver takes this UART */
	uint64_t panic_pa, panic_size;  /* the panic region (/pram), if any */
	uint64_t pool_pa, pool_size;    /* the display pool (carve_display_pool), if any */
};

static bool
h700(const struct fdt *fdt)
{
	return fdt_is_compatible(fdt->root, "allwinner,sun50i-h700") ||
	       fdt_is_compatible(fdt->root, "allwinner,sun50i-h616") ||
	       fdt_is_compatible(fdt->root, "allwinner,sun50i-h618");
}

/* The Snapdragon 865: "qcom,sm8250" in mainline device trees, "qcom,kona" in Android's. */
static bool
sm8250(const struct fdt *fdt)
{
	return fdt_is_compatible(fdt->root, "qcom,sm8250") || fdt_is_compatible(fdt->root, "qcom,kona");
}

/*
 * A /defaults pmap-io-ranges entry (xnu's pmap_io_range_t): physical memory
 * the kernel does not manage, and how it maps it (VM_WIMG_*, xnu's
 * osfmk/arm/memory_types.h; without an entry, as a device's).
 */
struct pmap_io_range {
	uint64_t addr;
	uint64_t len;
	uint32_t wimg;
	uint32_t signature;
};
#define VM_WIMG_WCOMB           0x6     /* write-combined: normal memory, not cached */

/* The panic region at the top of RAM, published as /pram. */
#define PANIC_REGION_SIZE       (512 * 1024)
/* How long a previous boot's panic log stays on the screen. */
#define PANIC_PAUSE_SECONDS     15U

/*
 * The start of the header the kernel writes at the start of the panic
 * region (struct embedded_panic_header in xnu's osfmk/kern/debug.h, which
 * is packed; its flags are 64 bits).
 */
#define EMBEDDED_PANIC_MAGIC    0x46554E4B      /* FUNK */
struct panic_header {
	uint32_t magic;
	uint32_t crc;
	uint32_t version;
	uint64_t flags;
	uint32_t panic_log_offset;
	uint32_t panic_log_len;
} __attribute__((packed));

/* Print the panic log a previous boot left in the panic region (as text on the screen). */
static void
show_previous_panic(const struct machine *m, bool pause)
{
	const struct panic_header *h = (const void *)(uintptr_t)m->panic_pa;
	if (h->magic != EMBEDDED_PANIC_MAGIC || h->panic_log_len == 0 ||
	    h->panic_log_offset >= m->panic_size ||
	    h->panic_log_len > m->panic_size - h->panic_log_offset) {
		return;
	}
	bool pie = fbcon_text();
	printf("pieboot: the previous boot panicked; its panic log:\n");
	const char *log = (const char *)h + h->panic_log_offset;
	for (uint32_t i = 0; i < h->panic_log_len && log[i]; i++) {
		uart_putc(log[i]);
		if (log[i] == '\n' || i % 1024 == 0) {
			fallback_renew();
		}
	}
	fallback_renew();
	printf("\npieboot: end of the previous panic log\n");
	/*
	 * Left in place: the kernel keeps it for user space (xnu's
	 * kern.previous_panic) and then clears the region.
	 */
	/*
	 * Time to read it before booting again, except in a fallback boot on
	 * a Raspberry Pi, whose 16 s watchdog would end the pause with a reset.
	 */
	if (pause) {
		printf("pieboot: booting again in %u seconds\n", PANIC_PAUSE_SECONDS);
		if (m->mt8189) {
			fallback_renew();
		}
		uint64_t until = read_cntpct() + read_cntfrq() * PANIC_PAUSE_SECONDS;
		while (read_cntpct() < until) {
		}
		if (m->mt8189) {
			fallback_renew();
		}
	}
	if (pie) {
		fbcon_pie();
	}
}

static inline uint64_t
read_sysreg_mpidr(void)
{
	uint64_t v;
	__asm__ volatile ("mrs %0, mpidr_el1" : "=r"(v));
	return v;
}

static inline unsigned
current_el(void)
{
	uint64_t v;
	__asm__ volatile ("mrs %0, CurrentEL" : "=r"(v));
	return (unsigned)(v >> 2) & 3;
}

/*
 * A framebuffer the firmware set up and described in the device tree
 * (simple-framebuffer, 32 or 16 bits per pixel), for the kernel's console.
 */
static bool
dt_framebuffer(const struct fdt *fdt, struct Boot_Video *video)
{
	struct fdt_node *n = fdt_find_compatible(fdt->root, "simple-framebuffer");
	const char *status = n ? fdt_prop_str(n, "status") : NULL;
	const char *format = n ? fdt_prop_str(n, "format") : NULL;
	struct fdt_prop *reg = n ? fdt_prop(n, "reg") : NULL;
	uint32_t width, height, stride;
	if (!n || (status && strcmp(status, "okay") && strcmp(status, "ok")) || !reg || !format ||
	    (strcmp(format, "a8r8g8b8") && strcmp(format, "x8r8g8b8") && strcmp(format, "r5g6b5")) ||
	    !fdt_prop_u32(n, "width", &width) || !fdt_prop_u32(n, "height", &height) ||
	    !fdt_prop_u32(n, "stride", &stride)) {
		return false;
	}
	uint64_t pa, size;
	if (!fdt_reg(n, 0, &pa, &size)) {
		/* Under /chosen, which has no ranges: the address as it is. */
		unsigned ac = fdt_address_cells(n->parent);
		if (reg->len < 4 * ac) {
			return false;
		}
		pa = fdt_read_cells(reg->val, ac);
	}
	video->v_baseAddr = pa;
	video->v_rowBytes = stride;
	video->v_width = width;
	video->v_height = height;
	video->v_depth = strcmp(format, "r5g6b5") ? 32 : 16;
	return true;
}

/*
 * The splash screen that Qualcomm's ABL leaves running, from Android's
 * device tree, which has no simple-framebuffer: the memory is the
 * /reserved-memory node labelled cont_splash_region, and the size comes
 * from the panel that ABL named in the boot-args
 * (msm_drm.dsi_display0=PANEL:). ABL draws in 32 bits a pixel, with no
 * padding between rows, as mainline's SM8250 device trees describe it.
 */
static bool bootarg(const char *args, size_t size, const char *key, char *out, size_t outlen);

static struct fdt_node *
find_named(struct fdt_node *n, const char *name, size_t len)
{
	for (; n; n = n->sibling) {
		if (!strncmp(n->name, name, len) && (n->name[len] == '\0' || n->name[len] == '@')) {
			return n;
		}
		struct fdt_node *found = find_named(n->child, name, len);
		if (found) {
			return found;
		}
	}
	return NULL;
}

static bool
sm8250_framebuffer(const struct fdt *fdt, const char *args, size_t args_size, struct Boot_Video *video)
{
	char panel[96];
	if (!sm8250(fdt) || !bootarg(args, args_size, "msm_drm.dsi_display0=", panel, sizeof(panel))) {
		return false;
	}
	size_t len = 0;
	while (panel[len] && panel[len] != ':') {
		len++;
	}
	struct fdt_node *p = len ? find_named(fdt->root, panel, len) : NULL;
	struct fdt_node *timings = p ? fdt_child(p, "qcom,mdss-dsi-display-timings") : NULL;
	struct fdt_node *timing = timings ? timings->child : NULL;
	uint32_t width, height;
	if (!timing || !fdt_prop_u32(timing, "qcom,mdss-dsi-panel-width", &width) ||
	    !fdt_prop_u32(timing, "qcom,mdss-dsi-panel-height", &height) ||
	    !width || !height || width > 8192 || height > 8192) {
		return false;
	}
	struct fdt_node *reserved = fdt_path(fdt, "/reserved-memory");
	for (struct fdt_node *n = reserved ? reserved->child : NULL; n; n = n->sibling) {
		const char *label = fdt_prop_str(n, "label");
		uint64_t pa, size;
		if (!label || strcmp(label, "cont_splash_region") || !fdt_reg(n, 0, &pa, &size)) {
			continue;
		}
		if (size < (uint64_t)width * 4 * height) {
			return false;
		}
		video->v_baseAddr = pa;
		video->v_rowBytes = width * 4;
		video->v_width = width;
		video->v_height = height;
		video->v_depth = 32;
		return true;
	}
	return false;
}

static bool
enabled(const struct fdt_node *n)
{
	const char *status = fdt_prop_str(n, "status");
	return n && (!status || !strcmp(status, "okay") || !strcmp(status, "ok"));
}

static bool
overlaps(uint64_t base, uint64_t size, uint64_t b, uint64_t s)
{
	return s && size && base <= b + (s - 1) && b <= base + (size - 1);
}

static uint64_t
range_left(uint64_t base, uint64_t size, uint64_t addr)
{
	return base <= UINT64_MAX - size && addr >= base && addr - base < size ? size - (addr - base) : 0;
}

static uint64_t
ram_left(const struct fdt *fdt, uint64_t addr)
{
	uint64_t end = addr, more;
	do {
		more = 0;
		for (struct fdt_node *n = fdt->root->child; n; n = n->sibling) {
			const char *type = fdt_prop_str(n, "device_type");
			if (!type || strcmp(type, "memory") || !enabled(n)) {
				continue;
			}
			for (unsigned i = 0; i < fdt_reg_count(n); i++) {
				uint64_t base, size;
				if (fdt_reg(n, i, &base, &size)) {
					more = MAX(more, range_left(base, size, end));
				}
			}
		}
		end += more;
	} while (more);
	return end - addr;
}

static uint64_t
firmware_left(const struct fdt *fdt, uint64_t addr, const struct fdt_node *skip)
{
	uint64_t left = ram_left(fdt, addr), base, size;
	for (unsigned i = 0; i < fdt->nreserves; i++) {
		left = MAX(left, range_left(fdt->reserves[i].addr, fdt->reserves[i].size, addr));
	}
	struct fdt_node *parent = fdt_path(fdt, "/reserved-memory");
	for (struct fdt_node *n = parent ? parent->child : NULL; n; n = n->sibling) {
		for (unsigned i = 0; n != skip && enabled(n) && i < fdt_reg_count(n); i++) {
			if (fdt_reg(n, i, &base, &size)) {
				left = MAX(left, range_left(base, size, addr));
			}
		}
	}
	return left;
}

static struct fdt_node *
coreboot_node(const struct fdt *fdt)
{
	struct fdt_node *n = fdt_path(fdt, "/firmware/coreboot");
	return enabled(n) && fdt_is_compatible(n, "coreboot") ? n : NULL;
}

static struct fdt_node *
ramoops_node(const struct fdt *fdt)
{
	struct fdt_node *n = fdt_find_compatible(fdt_path(fdt, "/reserved-memory"), "ramoops");
	return n ? n : fdt_find_compatible(fdt->root, "ramoops");
}

static bool
on_ramoops(const struct fdt *fdt, uint64_t base, uint64_t size)
{
	struct fdt_node *n = ramoops_node(fdt);
	uint64_t b, s;
	for (unsigned i = 0; enabled(n) && i < fdt_reg_count(n); i++) {
		if (fdt_reg(n, i, &b, &s) && b <= UINT64_MAX - s && overlaps(base, size, b, s)) {
			return true;
		}
	}
	return false;
}

static bool
mtk_regs(const struct fdt *fdt, const char *compatible, uint64_t bytes, uint64_t *base)
{
	struct fdt_node *n = fdt_find_compatible(fdt->root, compatible);
	uint64_t size;
	return enabled(n) && fdt_reg(n, 0, base, &size) && size >= bytes && *base && !(*base & 3) &&
	    *base <= UINT64_MAX - size;
}

static bool
coreboot_framebuffer(const struct machine *m, struct Boot_Video *video)
{
	const struct fdt *fdt = &m->fdt;
	uint64_t ovl = 0;
	struct cb_framebuffer fb;
	uint64_t base = 0, size = 0, forward;
	const char *why, *doubt;
	struct fdt_node *n = coreboot_node(fdt);
	if (!n) {
		return false;
	}
	if (!fdt_reg(n, 0, &base, &size) || !base || !size || size > firmware_left(fdt, base, NULL)) {
		printf("pieboot: coreboot table 0x%lx, %lu bytes, refused: not in memory of the device tree\n", base, size);
		return false;
	}
	bool found = cb_find_framebuffer((const uint8_t *)(uintptr_t)base, size, &fb, &forward, &why, &doubt);
	if (doubt) {
		printf("pieboot: %s; trying it\n", doubt);
	}
	if (!found && forward) {
		size = MIN(firmware_left(fdt, forward, NULL), SZ_2M);
		if (size) {
			found = cb_find_framebuffer((const uint8_t *)(uintptr_t)forward, size, &fb, &forward, &why, &doubt);
			if (doubt) {
				printf("pieboot: %s; trying it\n", doubt);
			}
		}
	}
	if (!found) {
		printf("pieboot: %s\n", why ? why : "bad coreboot table forward");
		return false;
	}
	if (!fb.base) {
		const char *compat = "mediatek,mt8189-disp-ovl";
		if (!mtk_regs(fdt, compat, 0x1010, &ovl) &&
		    !(fdt_is_compatible(fdt->root, "lenovo,quigon") &&
		    mtk_regs(fdt, compat, 0x1000, &ovl) && ovl == 0x14002000)) {
			printf("pieboot: no usable MT8189 overlay unit\n");
			return false;
		}
		printf("pieboot: reading the MT8189 overlay at 0x%lx\n", ovl);
		fb.base = mtkovl_address(ovl, fb.width, fb.height, fb.stride);
		if (!fb.base) {
			printf("pieboot: no overlay layer matches the framebuffer\n");
			return false;
		}
	}
	size = (uint64_t)fb.stride * fb.height;
	if (size > ram_left(fdt, fb.base) ||
	    overlaps(fb.base, size, (uintptr_t)__image_start, __image_end - __image_start) ||
	    overlaps(fb.base, size, fdt->pa, fdt->size) ||
	    (m->initrd_end > m->initrd_start &&
	    overlaps(fb.base, size, m->initrd_start, m->initrd_end - m->initrd_start)) ||
	    overlaps(fb.base, size, m->ramcons[0], m->ramcons[1]) || on_ramoops(fdt, fb.base, size)) {
		printf("pieboot: unsafe framebuffer address 0x%lx\n", fb.base);
		return false;
	}
	if (ovl) {
		mtkovl_resume(ovl);
	}
	if (fb.swapped) {
		printf("pieboot: red and blue are swapped\n");
	}
	video->v_baseAddr = fb.base;
	video->v_rowBytes = fb.stride;
	video->v_width = fb.width;
	video->v_height = fb.height;
	video->v_depth = fb.bpp;
	return true;
}

static void
obiwan_backlight(const struct fdt *fdt)
{
	uint64_t base;
	if (fdt_is_compatible(fdt->root, "google,obiwan") &&
	    mtk_regs(fdt, "mediatek,mt8189-pinctrl", 0x108, &base)) {
		mtk_gpio_high(base, 1u << 13 | 1u << 29);
	}
}

#define MAX_TOKENS      48      /* of a line in the table: a name, features and compatibles */

/* --- kernel selection -------------------------------------------------------- */

/* Whether the CPU has a feature a kernel needs (mkbundle.py's names). */
static bool
cpu_has(const char *f, size_t len)
{
	uint64_t v;
	if (len == 3 && !strncmp(f, "16k", 3)) {
		__asm__ volatile ("mrs %0, id_aa64mmfr0_el1" : "=r"(v));
		unsigned tgran16 = (unsigned)(v >> 20) & 0xf;       /* 1, or 2 with 52-bit addresses */
		return tgran16 == 1 || tgran16 == 2;
	}
	if (len == 3 && !strncmp(f, "lse", 3)) {
		__asm__ volatile ("mrs %0, id_aa64isar0_el1" : "=r"(v));
		return ((v >> 20) & 0xf) >= 2;
	}
	if (len == 3 && !strncmp(f, "pan", 3)) {
		__asm__ volatile ("mrs %0, id_aa64mmfr1_el1" : "=r"(v));
		return ((v >> 20) & 0xf) >= 1;
	}
	return false;
}

/* Whether the root node's compatible list has the string s[0..len). */
static bool
root_compatible(const struct fdt *fdt, const char *s, size_t len)
{
	struct fdt_prop *c = fdt_prop(fdt->root, "compatible");
	for (size_t i = 0; c && i < c->len;) {
		const char *e = (const char *)c->val + i;
		size_t n = strlen(e);
		if (n == len && !strncmp(e, s, len)) {
			return true;
		}
		i += n + 1;
	}
	return false;
}

/* The value of "key=" in boot-args, copied (up to a space) into out. */
static bool
bootarg(const char *args, size_t size, const char *key, char *out, size_t outlen)
{
	size_t klen = strlen(key);
	for (size_t i = 0; args && i + klen < size && args[i]; i++) {
		if ((i > 0 && args[i - 1] != ' ') || strncmp(args + i, key, klen)) {
			continue;
		}
		size_t n = 0;
		for (const char *p = args + i + klen; *p && *p != ' ' && n + 1 < outlen; p++) {
			out[n++] = *p;
		}
		out[n] = '\0';
		return true;
	}
	return false;
}

/* Whether boot-args have the flag (say "-v") as a word of its own. */
static bool
bootflag(const char *args, size_t size, const char *flag)
{
	size_t len = strlen(flag);
	for (size_t i = 0; args && i + len <= size && args[i]; i++) {
		if ((i == 0 || args[i - 1] == ' ') && !strncmp(args + i, flag, len) &&
		    (i + len == size || args[i + len] == ' ' || args[i + len] == '\0')) {
			return true;
		}
	}
	return false;
}

/*
 * The bundle's kernel for this machine: the one the boot-arg
 * pieboot-kernel=NAME names, else the first in the table with a root
 * compatible of this device tree and every CPU feature it needs, else the
 * table's default. A machine made of ACPI tables never gets the default,
 * which is for a board. A version 3 bundle may have none.
 */
static void
select_kernel(const struct fdt *fdt, struct payload *pl, const char *fdt_args)
{
	if (!pl->nkernels) {
		return;
	}
	char want[16] = "", dflt[16] = "", chosen[16] = "";
	const char *why = NULL;
	if (bootarg(fdt_args, fdt_args ? strlen(fdt_args) + 1 : 0, "pieboot-kernel=", want, sizeof(want)) ||
	    bootarg(pl->bootargs, pl->bootargs_size, "pieboot-kernel=", want, sizeof(want))) {
		strlcpy(chosen, want, sizeof(chosen));
		why = "the boot-arg pieboot-kernel";
	}
	/* Table lines: NAME FEATURES COMPAT..., then "default NAME". */
	const char *t = pl->table, *end = pl->table ? pl->table + pl->table_size : NULL;
	while (t && t < end && *t) {
		const char *eol = t;
		while (eol < end && *eol && *eol != '\n') {
			eol++;
		}
		const char *tok[MAX_TOKENS];
		size_t toklen[MAX_TOKENS];
		unsigned ntok = 0;
		for (const char *p = t; p < eol && ntok < MAX_TOKENS;) {
			while (p < eol && *p == ' ') {
				p++;
			}
			const char *q = p;
			while (q < eol && *q != ' ') {
				q++;
			}
			if (q > p) {
				tok[ntok] = p;
				toklen[ntok++] = (size_t)(q - p);
			}
			p = q;
		}
		t = eol < end && *eol ? eol + 1 : end;
		if (ntok == 2 && toklen[0] == 7 && !strncmp(tok[0], "default", 7)) {
			size_t n = toklen[1] < sizeof(dflt) - 1 ? toklen[1] : sizeof(dflt) - 1;
			memcpy(dflt, tok[1], n);
			dflt[n] = '\0';
			continue;
		}
		if (ntok < 3 || chosen[0]) {
			continue;
		}
		const char *compat = NULL;
		size_t compat_len = 0;
		for (unsigned i = 2; i < ntok && !compat; i++) {
			if (root_compatible(fdt, tok[i], toklen[i])) {
				compat = tok[i];
				compat_len = toklen[i];
			}
		}
		if (!compat) {
			continue;
		}
		bool ok = true;
		if (!(toklen[1] == 1 && tok[1][0] == '-')) {
			for (const char *f = tok[1]; f < tok[1] + toklen[1];) {
				const char *fe = f;
				while (fe < tok[1] + toklen[1] && *fe != ',') {
					fe++;
				}
				if (!cpu_has(f, (size_t)(fe - f))) {
					printf("pieboot: kernel %.*s fits %.*s, but the CPU lacks %.*s\n", (int)toklen[0], tok[0],
					    (int)compat_len, compat, (int)(fe - f), f);
					ok = false;
				}
				f = fe + 1;
			}
		}
		if (ok) {
			size_t n = toklen[0] < sizeof(chosen) - 1 ? toklen[0] : sizeof(chosen) - 1;
			memcpy(chosen, tok[0], n);
			chosen[n] = '\0';
			why = "the device tree";
		}
	}
	if (!chosen[0]) {
		struct fdt_prop *c = fdt_prop(fdt->root, "compatible");
		if (!dflt[0] && pl->version < 3) {
			strlcpy(dflt, pl->kernels[0].name, sizeof(dflt));
		}
		if (!dflt[0] || fdt_is_compatible(fdt->root, "pie,sbsa")) {
			panic_nokernel("the bundle has no kernel for this machine (%s)",
			    c && c->len ? (const char *)c->val : "without a compatible");
		}
		strlcpy(chosen, dflt, sizeof(chosen));
		why = "the default";
	}
	for (unsigned i = 0; i < pl->nkernels; i++) {
		if (!strncmp(pl->kernels[i].name, chosen, sizeof(pl->kernels[i].name))) {
			pl->kernel = pl->kernels[i].image;
			printf("pieboot: kernel %s (%s; %u in the bundle)\n", chosen, why, pl->nkernels);
			return;
		}
	}
	panic_nokernel("bundle has no kernel %s", chosen);
}

static uint64_t
chosen_addr(struct fdt_node *chosen, const char *name)
{
	struct fdt_prop *p = fdt_prop(chosen, name);

	if (!p) {
		return 0;
	}
	return p->len == 8 ? be64(p->val) : be32(p->val);
}

static bool
is_8250(const struct fdt_node *n)
{
	return fdt_is_compatible(n, "snps,dw-apb-uart") || fdt_is_compatible(n, "ns16550a");
}

/* A range clear of every /memory range: the kernel neither goes there nor manages it. */
static bool
outside_ram(const struct fdt *fdt, uint64_t base, uint64_t size)
{
	if (!size || base + size < base || (base & 3)) {
		return false;
	}
	for (struct fdt_node *c = fdt->root->child; c; c = c->sibling) {
		const char *type = fdt_prop_str(c, "device_type");
		if (!type || strcmp(type, "memory")) {
			continue;
		}
		for (unsigned i = 0; i < fdt_reg_count(c); i++) {
			uint64_t b, s;
			if (fdt_reg(c, i, &b, &s) && s && base < b + s && b < base + size) {
				return false;
			}
		}
	}
	return true;
}

static struct fdt_node *
find_console(struct machine *m)
{
	struct fdt_node *chosen = fdt_path(&m->fdt, "/chosen");
	const char *path = fdt_prop_str(chosen, "stdout-path");

	if (path) {
		char buf[128];
		strlcpy(buf, path, sizeof(buf));
		char *colon = strchr(buf, ':');
		if (colon) {
			*colon = 0;
		}
		struct fdt_node *n = NULL;
		if (buf[0] == '/') {
			n = fdt_path(&m->fdt, buf);
		} else {
			const char *alias = fdt_prop_str(fdt_path(&m->fdt, "/aliases"), buf);
			n = alias ? fdt_path(&m->fdt, alias) : NULL;
		}
		if (n && (fdt_is_compatible(n, "arm,pl011") || is_8250(n) ||
		    (m->mt8189 && fdt_is_compatible(n, "mediatek,mt6577-uart")))) {
			return n;
		}
	}
	return fdt_find_compatible(m->fdt.root, "arm,pl011");
}

bool
is_toplevel_skipped(const struct fdt_node *n)
{
	char name[64];

	fdt_basename(n, name, sizeof(name));
	return !strcmp(name, "chosen") || !strcmp(name, "aliases") || !strcmp(name, "cpus") ||
	       !strcmp(name, "memory") || !strcmp(name, "reserved-memory") ||
	       !strcmp(name, "__symbols__") || !strcmp(name, "__overrides__");
}

/* Lowest/highest physical address of memory-mapped devices. */
static void
scan_io_range(struct machine *m, const struct fdt_node *n)
{
	for (unsigned i = 0; i < fdt_reg_count(n); i++) {
		uint64_t pa, size;
		if (fdt_reg(n, i, &pa, &size) && pa) {
			m->io_base = MIN(m->io_base, pa);
			m->io_end = MAX(m->io_end, pa + size);
		}
	}
	for (const struct fdt_node *c = n->child; c; c = c->sibling) {
		scan_io_range(m, c);
	}
}

/* --- xnu device tree ------------------------------------------------------------ */

static uint32_t
node_phandle(struct machine *m, const struct fdt_node *n)
{
	uint32_t ph = fdt_phandle(n);
	return ph ? ph : m->next_phandle++;
}

/*
 * Interrupt properties are lists of u32 cells that IOKit's DT interrupt
 * mapping (IODeviceTreeSupport.cpp) reads in native byte order.
 */
static bool
is_irq_cell_prop(const char *name)
{
	return !strcmp(name, "interrupts") || !strcmp(name, "interrupt-parent") ||
	       !strcmp(name, "#interrupt-cells") || !strcmp(name, "interrupt-map") ||
	       !strcmp(name, "interrupt-map-mask");
}

static const void *
cells_to_native(const uint8_t *val, uint32_t len)
{
	uint32_t *out = balloc(len ? len : 4);
	for (uint32_t i = 0; i < len / 4; i++) {
		out[i] = be32(val + 4 * i);
	}
	return out;
}

static bool
is_gic(const struct fdt_node *n)
{
	return n && (fdt_is_compatible(n, "arm,gic-400") || fdt_is_compatible(n, "arm,cortex-a15-gic") ||
	       fdt_is_compatible(n, "arm,cortex-a9-gic") || fdt_is_compatible(n, "arm,gic-v2") ||
	       fdt_is_compatible(n, "arm,gic-v3"));
}

/*
 * GIC specifier { type, number, flags } -> GIC interrupt ID. A GICv3's
 * extended SPIs and PPIs, types 2 and 3, have none the kernel takes.
 */
static bool
gic_intid(const uint8_t *spec, uint32_t cells, uint32_t *intid)
{
	uint32_t type = be32(spec), num = be32(spec + 4);
	if (type > 1 || (cells == 4 && type == 1 && num > 15)) {
		return false;
	}
	*intid = type == 1 ? num + 16 : num + 32;
	return true;
}

static uint32_t
gic_cells(const struct machine *m, const struct fdt_node *n)
{
	uint32_t cells = 3;
	if (!is_gic(n)) {
		return 0;
	}
	fdt_prop_u32(n, "#interrupt-cells", &cells);
	return cells == 3 || (m->mt8189 && cells == 4 && fdt_is_compatible(n, "arm,gic-v3")) ? cells : 0;
}

/*
 * IOKit's interrupt controllers take the first specifier cell as the
 * vector number (the interrupt controllers of xnu's usual device trees use
 * one cell), so GIC specifiers become one cell each: the interrupt ID. The
 * GIC node gets #interrupt-cells 1.
 */
static const void *
gic_specs_to_intids(const struct fdt_prop *p, uint32_t cells, uint32_t *out_len)
{
	uint32_t n = p->len / (4 * cells);
	uint32_t *out = balloc(n ? n * 4 : 4);
	for (uint32_t i = 0; i < n; i++) {
		if (!gic_intid(p->val + 4 * cells * i, cells, &out[i])) {
			return NULL;
		}
	}
	*out_len = n * 4;
	return out;
}

static uint32_t
irq_parent(const struct fdt_node *n)
{
	for (; n; n = n->parent) {
		uint32_t ip;
		if (fdt_prop_u32(n, "interrupt-parent", &ip)) {
			return ip;
		}
	}
	return 0;
}

/*
 * The rate of a device's first clock: a fixed-clock's frequency, a firmware
 * clock's rate from the mailbox; else (the Pi 4's cprman clocks, which
 * only the firmware knows) the firmware clock for the SD controllers.
 */
static uint32_t
clock_rate(struct machine *m, const struct fdt_node *n)
{
	struct fdt_prop *clocks = fdt_prop(n, "clocks");
	if (clocks && clocks->len >= 4) {
		struct fdt_node *provider = fdt_find_phandle(m->fdt.root, fdt_read_cells(clocks->val, 1));
		uint32_t cells = 0, rate = 0;
		if (provider) {
			fdt_prop_u32(provider, "#clock-cells", &cells);
		}
		if (provider && fdt_is_compatible(provider, "fixed-clock") &&
		    fdt_prop_u32(provider, "clock-frequency", &rate)) {
			return rate;
		}
		if (provider && fdt_is_compatible(provider, "raspberrypi,firmware-clocks") && cells == 1 &&
		    clocks->len >= 8) {
			return mbox_clock_rate((uint32_t)fdt_read_cells(clocks->val + 4, 1));
		}
	}
	uint32_t clock_id = fdt_is_compatible(n, "brcm,bcm2711-emmc2") ? MBOX_CLOCK_EMMC2 :
	    fdt_is_compatible(n, "brcm,bcm2835-sdhci") ? MBOX_CLOCK_EMMC : 0;
	return clock_id ? mbox_clock_rate(clock_id) : 0;
}

/* Convert an FDT device node (and its children) under the ADT's /arm-io node. */
static void
convert_device(struct machine *m, const struct fdt_node *n, struct adt_node *parent)
{
	char name[64];
	fdt_basename(n, name, sizeof(name));
	struct adt_node *a = adt_new(parent, name);

	for (const struct fdt_prop *p = n->props; p; p = p->next) {
		if (!strcmp(p->name, "name") || !strcmp(p->name, "phandle") ||
		    !strcmp(p->name, "linux,phandle") || !strcmp(p->name, "reg") ||
		    !strcmp(p->name, "#address-cells") || !strcmp(p->name, "#size-cells")) {
			continue;
		}
		uint32_t cells = strcmp(p->name, "interrupts") ? 0 :
		    gic_cells(m, fdt_find_phandle(m->fdt.root, irq_parent(n)));
		if (cells == 4 && p->len % 16) {
			printf("pieboot: %s: incomplete GIC interrupt left out\n", name);
			continue;
		}
		if (cells && p->len % (4 * cells) == 0) {
			uint32_t len;
			const void *intids = gic_specs_to_intids(p, cells, &len);
			if (intids) {
				adt_set(a, "interrupts", intids, len);
			} else {
				printf("pieboot: %s: an extended GIC interrupt, which the kernel does not take; left out\n", name);
			}
			continue;
		}
		if (!strcmp(p->name, "#interrupt-cells") && gic_cells(m, n)) {
			adt_set_u32(a, "#interrupt-cells", 1);
			continue;
		}
		if (is_irq_cell_prop(p->name)) {
			adt_set(a, p->name, cells_to_native(p->val, p->len), p->len & ~3u);
			continue;
		}
		/*
		 * Children's "reg" below are already translated to /arm-io
		 * offsets, so a bus maps them 1:1 (empty ranges) for
		 * IODTResolveAddressing. Its own map stays as "fdt,ranges".
		 */
		if (!strcmp(p->name, "ranges")) {
			adt_set(a, "ranges", NULL, 0);
			adt_set(a, "fdt,ranges", p->val, p->len);
			continue;
		}
		/* Other cell properties stay in FDT (big-endian) encoding. */
		adt_set(a, p->name, p->val, p->len);
	}

	/*
	 * FDT nodes inherit interrupt-parent from their ancestors; IOKit only
	 * looks at the node itself and otherwise walks to the tree parent.
	 */
	if (fdt_prop(n, "interrupts") && !fdt_prop(n, "interrupt-parent")) {
		uint32_t ip = irq_parent(n);
		if (ip) {
			adt_set_u32(a, "interrupt-parent", ip);
		}
	}
	/*
	 * interrupt-map entries embed the parent's #address-cells, so keep the
	 * FDT value on leaf interrupt nexuses (nodes with children get 2 below).
	 */
	uint32_t acells;
	if (!n->child && fdt_prop_u32(n, "#address-cells", &acells)) {
		adt_set_u32(a, "#address-cells", acells);
	}

	/*
	 * A device's clock rate, which drivers need where the hardware does not
	 * report it (SD controllers' base clocks): its first clock, when that
	 * is a fixed-clock or a firmware clock.
	 */
	uint32_t rate = 0;
	if (!fdt_prop(n, "clock-frequency")) {
		rate = clock_rate(m, n);
		if (rate) {
			adt_set_u32(a, "clock-frequency", rate);
		}
	}

	/*
	 * How the device's bus reaches RAM by DMA ({ CPU address, bus address,
	 * size } u64 triples), when not at the CPU's addresses.
	 */
	struct fdt_dma_range dr[8];
	unsigned ndr = fdt_dma_ranges(n, dr, 8);
	bool identity = true;
	for (unsigned i = 0; i < ndr; i++) {
		identity = identity && dr[i].cpu == dr[i].bus;
	}
	if (ndr && !identity) {
		adt_set(a, "pieboot,dma-ranges", dr, ndr * sizeof(dr[0]));
	}

	const struct fdt_node *aliases = fdt_path(&m->fdt, "/aliases");
	for (const struct fdt_prop *alias = aliases ? aliases->props : NULL; alias; alias = alias->next) {
		const char *prefix = !strncmp(alias->name, "i2c", 3) ? "i2c" :
		    !strncmp(alias->name, "spi", 3) ? "spi" :
		    !strncmp(alias->name, "serial", 6) ? "serial" : NULL;
		if (!prefix || !alias->len || alias->val[alias->len - 1] != 0 ||
		    fdt_path(&m->fdt, (const char *)alias->val) != n) {
			continue;
		}
		unsigned number = 0;
		const char *digit = alias->name + strlen(prefix);
		if (!*digit) {
			continue;
		}
		while (*digit >= '0' && *digit <= '9' && number < 1000) {
			number = number * 10 + (unsigned)(*digit++ - '0');
		}
		if (!*digit && number < 1000) {
			char property[32];
			snprintf(property, sizeof(property),
			    !strcmp(prefix, "serial") ? "pieboot,%s-index" : "pieboot,%s-bus", prefix);
			adt_set_u32(a, property, number);
		}
	}

	uint32_t phandle = node_phandle(m, n);
	adt_set_u32(a, "AAPL,phandle", phandle);
	if (n == m->uart) {
		m->uart_phandle = phandle;
	}

	/*
	 * ADT convention: "reg" is a list of { u64 offset from the /arm-io
	 * base, u64 size } in native byte order.
	 */
	unsigned nreg = fdt_reg_count(n);
	if (nreg) {
		uint64_t *regs = balloc(nreg * 16);
		unsigned ok = 0;
		for (unsigned i = 0; i < nreg && ok == i; i++) {
			uint64_t pa, size;
			if (fdt_reg(n, i, &pa, &size)) {
				regs[2 * i] = pa - m->io_base;
				regs[2 * i + 1] = size;
				ok++;
			}
		}
		if (ok) {
			adt_set(a, "reg", regs, ok * 16);       /* those the CPU can reach, in order */
		}
		if (ok < nreg) {
			/*
			 * Some are not CPU addresses (the BCM2712 MIP's MSI doorbell is a
			 * PCI one): all of them as { u64 address on the parent bus, u64
			 * size }, for the driver.
			 */
			struct fdt_prop *reg = fdt_prop(n, "reg");
			unsigned ac = fdt_address_cells(n->parent), sc = fdt_size_cells(n->parent);
			uint64_t *bus = balloc(nreg * 16);
			for (unsigned i = 0; i < nreg; i++) {
				bus[2 * i] = fdt_read_cells(reg->val + i * 4 * (ac + sc), ac);
				bus[2 * i + 1] = fdt_read_cells(reg->val + i * 4 * (ac + sc) + 4 * ac, sc);
			}
			adt_set(a, "pieboot,bus-reg", bus, nreg * 16);
			adt_set(a, "fdt,reg", reg->val, reg->len);
		}
	}
	if (n->child) {
		adt_set_u32(a, "#address-cells", 2);
		adt_set_u32(a, "#size-cells", 2);
	}
	for (const struct fdt_node *c = n->child; c; c = c->sibling) {
		convert_device(m, c, a);
	}
}

static void
build_cpus(struct machine *m, struct adt_node *root)
{
	struct adt_node *cpus = adt_new(root, "cpus");
	struct fdt_node *fcpus = fdt_path(&m->fdt, "/cpus");
	unsigned index = 0;

	adt_set_u32(cpus, "#address-cells", 1);
	adt_set_u32(cpus, "#size-cells", 0);

	/*
	 * AppleARMSMP wants an interrupt on each CPU nub (usually the PMI). Use
	 * the PMU interrupt: one PPI for all, or one SPI per CPU.
	 */
	struct fdt_prop *pmu_irqs = NULL;
	struct fdt_node *pmu = fdt_find_compatible(m->fdt.root, "arm,armv8-pmuv3");
	if (!pmu) {
		pmu = fdt_find_compatible(m->fdt.root, "arm,cortex-a72-pmu");
	}
	uint32_t pmu_cells = pmu ? gic_cells(m, fdt_find_phandle(m->fdt.root, irq_parent(pmu))) : 0;
	if (pmu_cells) {
		pmu_irqs = fdt_prop(pmu, "interrupts");
		if (pmu_cells == 4 && pmu_irqs && pmu_irqs->len % 16) {
			pmu_irqs = NULL;
		}
	}
	for (struct fdt_node *c = fcpus ? fcpus->child : NULL; c; c = c->sibling) {
		const char *type = fdt_prop_str(c, "device_type");
		struct fdt_prop *reg = fdt_prop(c, "reg");
		if (!type || strcmp(type, "cpu") || !reg) {
			continue;
		}
		uint64_t mpidr = fdt_read_cells(reg->val, reg->len >= 8 ? 2 : 1);
		char name[16];
		snprintf(name, sizeof(name), "cpu%u", index);
		struct adt_node *a = adt_new(cpus, name);
		adt_set_str(a, "device_type", "cpu");
		adt_set_u32(a, "reg", (uint32_t)(mpidr & 0xffffff));
		adt_set_u32(a, "cpu-id", index);
		adt_set_u32(a, "timebase-frequency", (uint32_t)m->timebase);
		adt_set_str(a, "state", (mpidr & 0xffffff) == (m->boot_mpidr & 0xffffff) ? "running" : "waiting");
		struct fdt_prop *p;
		if ((p = fdt_prop(c, "compatible"))) {
			adt_set(a, "compatible", p->val, p->len);
		}
		if ((p = fdt_prop(c, "enable-method"))) {
			adt_set(a, "enable-method", p->val, p->len);
		}
		if ((p = fdt_prop(c, "cpu-release-addr"))) {
			adt_set_u64(a, "cpu-release-addr", fdt_read_cells(p->val, p->len / 4));
		}
		adt_set_u32(a, "AAPL,phandle", node_phandle(m, c));
		if (m->gic) {
			uint32_t intid = 16 + 7;        /* PMU PPI by convention */
			if (pmu_irqs && pmu_irqs->len >= 4 * pmu_cells) {
				uint32_t n = pmu_irqs->len / (4 * pmu_cells);
				gic_intid(pmu_irqs->val + 4 * pmu_cells * (n > index ? index : 0), pmu_cells, &intid);
			}
			adt_set_u32(a, "interrupt-parent", node_phandle(m, m->gic));
			adt_set_u32(a, "interrupts", intid);
		}
		index++;
	}
	if (!index) {
		panic("no CPUs in the FDT");
	}
	printf("pieboot: %u CPU(s), timebase %lu Hz\n", index, m->timebase);
}

struct boot_tree {
	struct adt_node *root, *chosen, *defaults, *memmap;
};

static struct boot_tree
build_adt(struct machine *m, uint64_t ramdisk_pa, uint64_t ramdisk_size)
{
	struct fdt_node *froot = m->fdt.root;
	struct fdt_node *fchosen = fdt_path(&m->fdt, "/chosen");
	struct adt_node *root = adt_new(NULL, "device-tree");
	struct fdt_prop *p;

	adt_set_u32(root, "#address-cells", 2);
	adt_set_u32(root, "#size-cells", 2);
	if ((p = fdt_prop(froot, "compatible"))) {
		adt_set(root, "compatible", p->val, p->len);
	}
	if ((p = fdt_prop(froot, "model"))) {
		adt_set(root, "model", p->val, p->len);
	}
	/* What the firmware of a machine without a device tree calls it (acpi.c). */
	static const char *const firmware_names[] = { "pie,firmware-vendor", "pie,firmware-product", "pie,firmware-asset" };
	for (unsigned i = 0; i < sizeof(firmware_names) / sizeof(firmware_names[0]); i++) {
		if ((p = fdt_prop(froot, firmware_names[i]))) {
			adt_set(root, firmware_names[i], p->val, p->len);
		}
	}
	if ((p = fdt_prop(froot, "serial-number"))) {
		uint8_t *serial = balloc(p->len + 1);

		memcpy(serial, p->val, p->len);
		serial[p->len] = 0;
		adt_set(root, "serial-number", serial, p->len + (!p->len || p->val[p->len - 1] ? 1 : 0));
	}

	/* /chosen */
	struct adt_node *chosen = adt_new(root, "chosen");
	/*
	 * The DRAM span includes the panic region above the memory the kernel
	 * manages: the kernel then maps the region as normal memory, not as a
	 * device, and the panic header's unaligned (packed) fields can be read.
	 */
	uint64_t dram_end = m->ram_base + m->ram_size;
	if (m->panic_size) {
		dram_end = MAX(dram_end, m->panic_pa + m->panic_size);
	}
	adt_set_u64(chosen, "dram-base", m->ram_base);
	adt_set_u64(chosen, "dram-size", dram_end - m->ram_base);
	/*
	 * Gaps between RAM ranges inside the managed span, as { u64 base,
	 * u64 size } pairs: the kernel keeps them out of the VM and maps them
	 * only as I/O (osfmk/arm64/arm_vm_init.c).
	 */
	if (m->nram > 1) {
		uint64_t holes[2 * (MAX_RAM_RANGES - 1)];
		for (unsigned i = 1; i < m->nram; i++) {
			holes[2 * (i - 1)] = m->ram[i - 1].end;
			holes[2 * (i - 1) + 1] = m->ram[i].base - m->ram[i - 1].end;
		}
		adt_set(chosen, "dram-holes", holes, 16 * (m->nram - 1));
	}
	adt_set_u32(chosen, "debug-enabled", 1);
	adt_set_str(chosen, "firmware-version", "pieboot");
	uint8_t seed[256];     /* xnu requests 4 x 64 bytes (prng_random.c) */
	uint64_t mix = read_cntpct() ^ 0x9e3779b97f4a7c15ULL;
	struct fdt_prop *fseed = fdt_prop(fchosen, "rng-seed");
	struct fdt_prop *kseed = fdt_prop(fchosen, "kaslr-seed");
	for (unsigned i = 0; i < sizeof(seed); i++) {
		mix ^= mix << 13;
		mix ^= mix >> 7;
		mix ^= mix << 17;
		seed[i] = (uint8_t)mix;
		if (fseed && fseed->len) {
			seed[i] ^= fseed->val[i % fseed->len];
		}
		if (kseed && kseed->len) {
			seed[i] ^= kseed->val[i % kseed->len];
		}
	}
	adt_set(chosen, "random-seed", seed, sizeof(seed));
	/*
	 * NVRAM geometry (IONVRAM.cpp): one empty bank and no proxy image, so
	 * NVRAM starts empty and lives in memory.
	 */
	adt_set_u32(chosen, "nvram-bank-size", 0x2000);
	adt_set_u32(chosen, "nvram-bank-count", 1);
	adt_set_u32(chosen, "nvram-current-bank", 0);
	/* No CTRR: kernel text is never locked down (ml_unsafe_kernel_text). */
	adt_set_u32(chosen, "kernel-ctrr-to-be-enabled", 0);
	/* PSCI CPU_ON entry point for secondary CPUs (start.S). */
	adt_set_u64(chosen, "pieboot,secondary-entry", (uint64_t)(uintptr_t)pieboot_secondary_entry);
	if (m->ramcons[1]) {
		adt_set(chosen, "pieboot,ramcons", m->ramcons, sizeof(m->ramcons));
		if (m->last_log.len) {
			adt_set(chosen, "pieboot,last-log", m->last_log.data, m->last_log.len);
		}
	}
	static const char *const kernel_props[] = { "pieboot,display", "pieboot,display-mode", "pieboot,start-disk" };
	for (unsigned i = 0; i < sizeof(kernel_props) / sizeof(kernel_props[0]); i++) {
		const struct fdt_prop *p = fchosen ? fdt_prop(fchosen, kernel_props[i]) : NULL;
		if (p) {
			adt_set(chosen, p->name, p->val, p->len);
		}
	}
	/*
	 * DEVELOPMENT kernels panic when interrupts stay masked or preemption
	 * stays disabled longer than a timeout in timer ticks, sized for
	 * a 24 MHz timer (35 ms): with the Pi's 54 MHz timer (QEMU's
	 * 62.5 MHz) it is under 16 ms, and the emulator trips it. Trace only.
	 */
	struct adt_node *timeouts = adt_new(chosen, "machine-timeouts");
	adt_set_u32(timeouts, "interrupt-masked-debug-mode", 1);        /* SCHED_HYGIENE_MODE_TRACE */
	adt_set_u32(timeouts, "sched-preemption-disable-mode", 1);
	struct adt_node *memmap = adt_new(chosen, "memory-map");
	if (ramdisk_size) {
		uint64_t range[2] = { ramdisk_pa, ramdisk_size };
		adt_set(memmap, "RAMDisk", range, sizeof(range));
	}
	/*
	 * What the kernel was placed around (place_kernel()), for the record,
	 * as { u64 base, u64 size } pairs: this image, which stays; the FDT
	 * and the initrd, free memory once the kernel runs; the FDT's
	 * /memreserve/ entries.
	 */
	uint64_t range[2] = { (uint64_t)(uintptr_t)__image_start, (uint64_t)(__image_end - __image_start) };
	adt_set(chosen, "pieboot,image", range, sizeof(range));
	range[0] = m->fdt.pa;
	range[1] = m->fdt.size;
	adt_set(chosen, "pieboot,fdt", range, sizeof(range));
	range[0] = m->initrd_start;
	range[1] = m->initrd_end - m->initrd_start;
	adt_set(chosen, "pieboot,initrd", range, sizeof(range));
	if (m->fdt.nreserves) {
		adt_set(chosen, "pieboot,memreserve", m->fdt.reserves, m->fdt.nreserves * sizeof(m->fdt.reserves[0]));
	}
	build_cpus(m, root);

	/* /arm-io: every memory-mapped device, reg relative to io_base */
	struct adt_node *armio = adt_new(root, "arm-io");
	const char *soc = SOC_DEFAULT;
	if ((p = fdt_prop(froot, "compatible")) && p->len) {
		/* the last (most generic) compatible, without vendor prefix */
		const char *last = (const char *)p->val;
		for (uint32_t off = 0; off < p->len; off += strnlen((const char *)p->val + off, p->len - off) + 1) {
			last = (const char *)p->val + off;
		}
		const char *comma = strchr(last, ',');
		soc = comma ? comma + 1 : last;
	}
	adt_set_str(armio, "device_type", soc);
	adt_set_u32(armio, "#address-cells", 2);
	adt_set_u32(armio, "#size-cells", 2);
	uint64_t ranges[3] = { 0, m->io_base, m->io_end - m->io_base };
	adt_set(armio, "ranges", ranges, sizeof(ranges));
	for (struct fdt_node *c = froot->child; c; c = c->sibling) {
		if (!is_toplevel_skipped(c)) {
			convert_device(m, c, armio);
		}
	}

	/* /options: NVRAM variables (IODTNVRAM); empty, without a backing store. */
	adt_new(root, "options");
	/* The panic region (pexpert/arm/pe_init.c): /pram reg = { pa, size }. */
	if (m->panic_size) {
		struct adt_node *pram = adt_new(root, "pram");
		uint64_t reg[2] = { m->panic_pa, m->panic_size };
		adt_set(pram, "reg", reg, sizeof(reg));
		adt_set_u32(chosen, "embedded-panic-log-size", (uint32_t)m->panic_size);
	}

	/* PSCI served by pieboot itself: describe it like a firmware /psci node. */
	if (m->shim_psci) {
		struct adt_node *psci = adt_new(armio, "psci");
		static const char compat[] = "arm,psci-0.2";
		adt_set(psci, "compatible", compat, sizeof(compat));
		adt_set_str(psci, "method", "hvc");
		adt_set_u32(psci, "AAPL,phandle", m->next_phandle++);
	}

	/* /defaults */
	struct adt_node *defaults = adt_new(root, "defaults");
	if (m->uart_phandle && m->uart_kernel && uart_working()) {       /* a dead UART would hang the kernel's console */
		adt_set_u32(defaults, "serial-device", m->uart_phandle);
	}
	return (struct boot_tree){ root, chosen, defaults, memmap };
}

/* --- main --------------------------------------------------------------------- */

static bool
parse_u64_bounded(const char **pp, const char *end, uint64_t *out)
{
	const char *p = *pp;
	unsigned base = 10;
	uint64_t v = 0;
	bool any = false;

	if ((!end || end - p >= 2) && p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
		base = 16;
		p += 2;
	}
	for (; !end || p < end; p++) {
		unsigned d;
		if (*p >= '0' && *p <= '9') {
			d = (unsigned)(*p - '0');
		} else if (base == 16 && (*p | 0x20) >= 'a' && (*p | 0x20) <= 'f') {
			d = (unsigned)((*p | 0x20) - 'a' + 10);
		} else {
			break;
		}
		if (v > (UINT64_MAX - d) / base) {
			return false;
		}
		v = v * base + d;
		any = true;
	}
	*pp = p;
	*out = v;
	return any;
}

static bool
parse_u64(const char **pp, uint64_t *out)
{
	return parse_u64_bounded(pp, NULL, out);
}

/*
 * "pieboot.addmem=BASE,SIZE" adds a RAM range the firmware does not report
 * (QEMU's raspi4b describes only the first bank of its 2 GB).
 */
static void
scan_addmem(struct machine *m, const char *args, size_t len)
{
	static const char key[] = "pieboot.addmem=";
	for (size_t i = 0; args && i + sizeof(key) - 1 < len && args[i]; i++) {
		if ((i > 0 && args[i - 1] != ' ') || strncmp(args + i, key, sizeof(key) - 1)) {
			continue;
		}
		const char *p = args + i + sizeof(key) - 1;
		uint64_t base, size;
		if (parse_u64(&p, &base) && *p++ == ',' && parse_u64(&p, &size) && size &&
		    m->nram < MAX_RAM_RANGES) {
			m->ram[m->nram].base = base;
			m->ram[m->nram].end = base + size;
			m->nram++;
			printf("pieboot: adding RAM 0x%lx-0x%lx from boot-args\n", base, base + size);
		}
	}
}

static bool
dynamic_reservation(const struct fdt_node *n)
{
	return !fdt_prop(n, "reg") && (fdt_prop(n, "size") || fdt_prop(n, "alloc-ranges"));
}

static bool
ramoops_value(const struct fdt_node *n, const char *name, uint32_t *value)
{
	const struct fdt_prop *p = fdt_prop(n, name);
	return !p || (p->len == 4 && fdt_prop_u32(n, name, value));
}

static bool
ramoops_region(const struct fdt *fdt, uint64_t *base, uint64_t *size)
{
	struct fdt_node *n = ramoops_node(fdt), *parent = n ? n->parent : NULL;
	struct ramoops_sizes r = { 0 };
	uint32_t ecc = 0, ac = 2, sc = 1;
	uint64_t offset;
	const struct fdt_prop *reg = fdt_prop(n, "reg"), *status = fdt_prop(n, "status");
	const uint64_t max_line = 4ULL << 15;
	if (!enabled(n) || !parent ||
	    (status && (!fdt_prop_str(n, "status") || status->len != strlen((const char *)status->val) + 1)) ||
	    !ramoops_value(parent, "#address-cells", &ac) || !ac || ac > 2 ||
	    !ramoops_value(parent, "#size-cells", &sc) || !sc || sc > 2 ||
	    !reg || reg->len != 4 * (ac + sc) || !fdt_reg(n, 0, base, &r.size) ||
	    !*base || (*base & 3) || r.size > firmware_left(fdt, *base, NULL) ||
	    *base + r.size > UINT64_MAX - (max_line - 1)) {
		return false;
	}
	if (!ramoops_value(n, "record-size", &r.record) || !ramoops_value(n, "console-size", &r.console) ||
	    !ramoops_value(n, "ftrace-size", &r.ftrace) || !ramoops_value(n, "pmsg-size", &r.pmsg) ||
	    !ramoops_value(n, "ecc-size", &ecc) || ecc || !ramoops_console(&r, &offset, size)) {
		return false;
	}
	*base += offset;
	return true;
}

/*
 * Where the RAM console may go before the bundle is read: outside RAM, the
 * RAM that the FDT's pieboot.addmem adds, pieboot, the FDT and the initrd.
 * The bundle's own pieboot.addmem is checked once it is known.
 */
static bool
ramcons_clear(const struct fdt *fdt, const void *blob, const char *args, size_t len, uint64_t base, uint64_t size,
    bool ramoops)
{
	if (h700(fdt)) {
		if (!size || base > UINT64_MAX - size || (base & 3) || base < 0x40040000 ||
		    base + size > 0x80000000) {
			return false;
		}
		bool held = false, in_ram = false;
		for (unsigned i = 0; i < fdt->nreserves; i++) {
			uint64_t b = fdt->reserves[i].addr, s = fdt->reserves[i].size;
			if (s && b <= UINT64_MAX - s && base >= b && base + size <= b + s) {
				held = true;
			}
		}
		for (struct fdt_node *n = fdt->root->child; n; n = n->sibling) {
			const char *type = fdt_prop_str(n, "device_type");
			if (!type || strcmp(type, "memory")) {
				continue;
			}
			for (unsigned i = 0; i < fdt_reg_count(n); i++) {
				uint64_t b, s;
				if (fdt_reg(n, i, &b, &s) && s && b <= UINT64_MAX - s && base >= b && base + size <= b + s) {
					in_ram = true;
				}
			}
		}
		if (!held || !in_ram) {
			return false;
		}
		struct fdt_node *parent = fdt_path(fdt, "/reserved-memory");
		for (struct fdt_node *n = parent ? parent->child : NULL; n; n = n->sibling) {
			const char *status = fdt_prop_str(n, "status");
			if (status && strcmp(status, "okay") && strcmp(status, "ok")) {
				continue;
			}
			unsigned count = fdt_reg_count(n);
			if (!count && fdt_prop(n, "no-map") && !dynamic_reservation(n)) {
				return false;
			}
			for (unsigned i = 0; i < count; i++) {
				uint64_t b, s;
				if (!fdt_reg(n, i, &b, &s) || b > UINT64_MAX - s || overlaps(base, size, b, s)) {
					return false;
				}
			}
		}
	} else if (!ramoops && !outside_ram(fdt, base, size)) {
		return false;
	}
	if (overlaps(base, size, (uint64_t)(uintptr_t)__image_start, (uint64_t)(__image_end - __image_start)) ||
	    overlaps(base, size, (uint64_t)(uintptr_t)blob, be32((const uint8_t *)blob + 4))) {
		return false;
	}
	struct fdt_node *chosen = fdt_path(fdt, "/chosen");
	uint64_t start = chosen_addr(chosen, "linux,initrd-start"), end = chosen_addr(chosen, "linux,initrd-end");
	if (end > start && overlaps(base, size, start, end - start)) {
		return false;
	}
	static const char key[] = "pieboot.addmem=";
	for (size_t i = 0; args && i + sizeof(key) - 1 < len && args[i]; i++) {
		if ((i > 0 && args[i - 1] != ' ') || strncmp(args + i, key, sizeof(key) - 1)) {
			continue;
		}
		const char *p = args + i + sizeof(key) - 1;
		uint64_t b, sz;
		if (parse_u64(&p, &b) && *p++ == ',' && parse_u64(&p, &sz) && overlaps(base, size, b, sz)) {
			return false;
		}
	}
	return true;
}

/*
 * "pieboot.memhole=BASE,SIZE" takes a range out of RAM, splitting the range
 * it is in: to try the DRAM holes of a Raspberry Pi's memory map (the Pi
 * 5's below 1 GB) on QEMU's virt, whose RAM is in one piece.
 */
static void
scan_memhole(struct machine *m, const char *args, size_t len)
{
	static const char key[] = "pieboot.memhole=";
	for (size_t i = 0; args && i + sizeof(key) - 1 < len && args[i]; i++) {
		if ((i > 0 && args[i - 1] != ' ') || strncmp(args + i, key, sizeof(key) - 1)) {
			continue;
		}
		const char *p = args + i + sizeof(key) - 1;
		uint64_t base, size;
		if (!parse_u64(&p, &base) || *p++ != ',' || !parse_u64(&p, &size) || !size) {
			continue;
		}
		for (unsigned r = 0; r < m->nram && m->nram < MAX_RAM_RANGES; r++) {
			if (base > m->ram[r].base && base + size < m->ram[r].end) {
				for (unsigned j = m->nram; j > r + 1; j--) {
					m->ram[j] = m->ram[j - 1];
				}
				m->ram[r + 1].base = base + size;
				m->ram[r + 1].end = m->ram[r].end;
				m->ram[r].end = base;
				m->nram++;
				printf("pieboot: RAM hole 0x%lx-0x%lx from boot-args\n", base, base + size);
				break;
			}
		}
	}
}

static bool
dmapool_space(char c)
{
	return c == ' ' || c == '\t' || c == '\n';
}

static bool
parse_dmapool(const char *p, const char *end, uint64_t *size)
{
	uint64_t v;
	if (!parse_u64_bounded(&p, end, &v)) {
		return false;
	}
	unsigned shift = 0;
	if (p < end) {
		switch (*p | 0x20) {
		case 'k': shift = 10; break;
		case 'm': shift = 20; break;
		case 'g': shift = 30; break;
		}
		if (shift) {
			p++;
		}
	}
	if ((p < end && *p && !dmapool_space(*p)) || v > ((UINT64_MAX - (SZ_2M - 1)) >> shift)) {
		return false;
	}
	*size = v << shift;
	return true;
}

/*
 * "pieboot.dmapool=SIZE" (bytes, or with K, M or G; 0 for none): the size
 * of the display pool (carve_display_pool). The bundle's boot-args come
 * after the FDT's, so the last one given wins.
 */
static uint64_t
scan_dmapool(const char *args, size_t len, uint64_t size, uint64_t default_size)
{
	static const char key[] = "pieboot.dmapool=";
	for (size_t i = 0; args && len - i >= sizeof(key) - 1 && args[i]; i++) {
		if ((i > 0 && !dmapool_space(args[i - 1])) || strncmp(args + i, key, sizeof(key) - 1)) {
			continue;
		}
		const char *p = args + i + sizeof(key) - 1;
		if (!parse_dmapool(p, args + len, &size)) {
			printf("pieboot: invalid pieboot.dmapool, using the board default\n");
			size = default_size;
		}
	}
	return size;
}

static bool
display_pool_compatible(const struct fdt_node *root, const char *compat)
{
	if (fdt_is_compatible(root, compat)) {
		return true;
	}
	if (strcmp(compat, "brcm,bcm2712")) {
		return false;
	}
	static const char prefix[] = "brcm,bcm2712-";
	const struct fdt_prop *p = fdt_prop(root, "compatible");
	for (size_t off = 0; p && off < p->len;) {
		const char *s = (const char *)p->val + off;
		size_t len = strnlen(s, p->len - off);
		if (len < p->len - off && len >= sizeof(prefix) && !strncmp(s, prefix, sizeof(prefix) - 1)) {
			return true;
		}
		off += len + 1;
	}
	return false;
}

static unsigned
reserved_ranges(const struct fdt *fdt, struct place_range *out)
{
	struct fdt_node *parent = fdt_path(fdt, "/reserved-memory");
	unsigned count = 0;
	for (struct fdt_node *n = parent ? parent->child : NULL; n; n = n->sibling) {
		const char *status = fdt_prop_str(n, "status");
		if (status && strcmp(status, "okay") && strcmp(status, "ok")) {
			continue;
		}
		unsigned nr = fdt_reg_count(n);
		if (!out) {
			count += nr;
			continue;
		}
		for (unsigned i = 0; i < nr; i++) {
			uint64_t base, size;
			if (fdt_reg(n, i, &base, &size) && size) {
				uint64_t end = size > UINT64_MAX - base ? UINT64_MAX : base + size;
				out[count++] = (struct place_range){ base, end };
			}
		}
	}
	return count;
}

/*
 * The display pool: RAM set aside at boot for the buffers a display scans
 * out from, which the IOSurface kext hands out (scan-out IOSurfaces, and
 * piedrm's display buffers through it). The BCM2711's display (its HVS
 * and TXP) reaches only the low GB, and xnu has no CMA: within minutes of
 * a boot, wired pages scattered through the low GB leave no free run of a
 * 4K buffer's 33 MB there, and soon none of 1080p's 8 MB. Other boards
 * fragment the same way over hours. So the pool has a default size on
 * each board in display_pool_defaults (place.c), with the end of the
 * display's reach, and none elsewhere; pieboot.dmapool=SIZE sets it.
 *
 * It lies low in the first RAM range, in the lowest gap above this image
 * that holds it on a 2 MB boundary, clear of the /memreserve/ entries and
 * a framebuffer there, and the kernel goes above it (place_kernel): xnu
 * manages memory only from the kernel's physical base up, so the pool is
 * never the VM's, and what lies below the kernel's 32 MB floor goes into
 * it. The firmware's FDT and initrd may lie in it, and so may an entry
 * that only reserves either (as for place_kernel): nothing reads them
 * once the kernel runs, and nothing writes the pool before then. Above
 * them it would cost the VM all the RAM below them (about 750 MB on a 4
 * GB Pi 4, whose firmware leaves them just below 0x2F000000). It cannot be
 * a DRAM hole above the kernel: xnu maps memory it does not manage as a
 * device's (pmap_cache_attributes: VM_WIMG_IO, where unaligned accesses
 * fault) whatever cache mode IOKit asks for, unless pmap-io-ranges says
 * otherwise, and those ranges must lie outside the managed span. So
 * /defaults pmap-io-ranges has the pool, write-combined, and /chosen
 * pieboot,display-pool says where it is.
 */

/* A /memreserve/ entry that lies within the FDT or the initrd: a bootloader reserving what it loaded for the OS. */
static bool
reserves_loaded(const struct machine *m, uint64_t base, uint64_t end)
{
	return (base >= m->fdt.pa && end <= m->fdt.pa + m->fdt.size) ||
	       (base >= m->initrd_start && end <= m->initrd_end);
}

static void
carve_display_pool(struct machine *m, const char *fdt_args, const struct payload *pl, const struct Boot_Video *video)
{
	uint64_t default_size = 0, reach = 1ULL << 30;
	for (unsigned i = 0; i < display_pool_ndefaults; i++) {
		if (display_pool_compatible(m->fdt.root, display_pool_defaults[i].compatible)) {
			default_size = display_pool_defaults[i].size;
			reach = display_pool_defaults[i].reach;
			break;
		}
	}
	uint64_t size = scan_dmapool(fdt_args, fdt_args ? strlen(fdt_args) + 1 : 0, default_size, default_size);
	size = scan_dmapool(pl->bootargs, pl->bootargs_size, size, default_size);
	if (!size) {
		return;
	}
	size = ALIGN_UP(size, SZ_2M);
	struct place_range ram = { m->ram[0].base, m->ram[0].end };
	unsigned nrsv = reserved_ranges(&m->fdt, NULL);
	size_t bytes = sizeof(struct place_range) * (1ULL + m->fdt.nreserves + nrsv);
	if (bytes + SZ_16K > balloc_remaining()) {
		printf("pieboot: no display pool: too little boot heap left for the device tree\n");
		return;
	}
	struct place_range *busy = balloc(bytes);
	unsigned nbusy = 0;
	for (unsigned i = 0; i < m->fdt.nreserves; i++) {
		uint64_t base = m->fdt.reserves[i].addr, end = base + m->fdt.reserves[i].size;
		if (end > ram.base && base < ram.end && !reserves_loaded(m, base, end)) {
			busy[nbusy++] = (struct place_range){ base, end };
		}
	}
	nbusy += reserved_ranges(&m->fdt, busy + nbusy);
	if (video && video->v_rowBytes && video->v_height) {
		busy[nbusy++] = (struct place_range){ video->v_baseAddr,
			video->v_baseAddr + video->v_rowBytes * video->v_height };
	}
	uint64_t base;
	if (!place_lowest(ram, (uint64_t)(uintptr_t)__image_end, SZ_2M, 0, size, busy, nbusy, &base) ||
	    base + size > reach) {
		printf("pieboot: no display pool of %lu MB: no room for it below the kernel\n", size >> 20);
		return;
	}
	m->pool_pa = base;
	m->pool_size = size;
}

/*
 * The kernel's physBase, for size bytes from there (the kernel, then its
 * device tree, RAM disk and boot_args), as low in the first RAM range as
 * they fit: xnu manages memory from physBase up only (gPhysBase; its VM
 * starts at topOfKernelData), so RAM below the kernel is lost to it. The
 * firmware's FDT and initrd may lie high (the Pi 4's and Pi 5's firmware
 * leave them just below 0x2F000000, which cost 752 MB when the kernel went
 * above them); the kernel goes below them when it fits there.
 *
 * - Above this image, .bss included: PSCI's EL2 vectors, stacks and data
 *   and the secondary CPUs' entry run from it after the kernel starts.
 * - At or above 32 MB (KERNEL_L2_BLOCK): xnu's arm_vm_page_granular_helper()
 *   takes the physical address an L2 block starts at as that of a range
 *   less the range's offset in the block, which wraps below 0 for a range
 *   lower than that offset. Its physical aperture is mapped page by page
 *   (PHYSMAP_GRANULE 0), not in step with the blocks, so a 16K-page kernel
 *   at 16 MB lost the aperture's page below it on about half the boots
 *   (arm_vm_prot_finalize: "phystokv: illegal PA: 0x0").
 * - Above every /memreserve/ entry in that range, so that none reaches
 *   the VM, except those within the FDT or the initrd (a bootloader
 *   reserving what it loaded for the OS).
 * - Clear of the FDT and the initrd, which pieboot reads while it writes
 *   the kernel. Once the kernel runs nothing reads either (pieboot has
 *   copied what it needs: the kernel, the RAM disk, the boot-args and
 *   the device tree's properties), and the VM takes their memory.
 * - Clear of the framebuffer, should it lie in RAM, and of room below it
 *   for the kernel's first allocations: the kernel keeps the framebuffer
 *   out of the VM as a DRAM hole, but those take pages upward from
 *   topOfKernelData without looking at holes (pmap_next_page). They take
 *   about 60 MB on the 4 GB Pi 4; a 32nd of the RAM span (126 MB there)
 *   is room enough.
 * - Above the display pool (carve_display_pool), which lies low in the
 *   first RAM range so that the VM never has it.
 */
static uint64_t
place_kernel(struct machine *m, const struct Boot_Video *video, uint64_t virt_base, uint64_t size)
{
	bool sun = h700(&m->fdt);
	/* RAM in several ranges, each clear of firmware: any will do. */
	bool wide = sun || m->mt8189 || sm8250(&m->fdt);
	struct place_range ram = { m->ram[0].base, m->ram[0].end };
	struct place_range fdt = { m->fdt.pa, m->fdt.pa + m->fdt.size };
	struct place_range initrd = { m->initrd_start, m->initrd_end };
	struct place_range busy[3] = { fdt, initrd, { 0, 0 } };
	unsigned nbusy = 2;
	uint64_t low = (uint64_t)(uintptr_t)__image_end;

	printf("pieboot: pieboot 0x%lx-0x%lx, FDT 0x%lx-0x%lx, initrd 0x%lx-0x%lx\n",
	    (uint64_t)(uintptr_t)__image_start, low, fdt.base, fdt.end, initrd.base, initrd.end);
	low = MAX(low, wide && !m->mt8189 ? ram.base + KERNEL_L2_BLOCK : KERNEL_L2_BLOCK);
	for (unsigned i = 0; i < m->fdt.nreserves; i++) {
		uint64_t base = m->fdt.reserves[i].addr, end = base + m->fdt.reserves[i].size;
		printf("pieboot: /memreserve/ 0x%lx-0x%lx\n", base, end);
		if (end <= ram.base || base >= ram.end || reserves_loaded(m, base, end)) {
			continue;
		}
		if (!wide) {
			low = MAX(low, end);
		}
	}
	if (video && video->v_rowBytes && video->v_height) {
		uint64_t fb = video->v_baseAddr, guard = m->ram_size / 32;
		busy[nbusy].base = fb > guard ? fb - guard : 0;
		busy[nbusy].end = fb + video->v_rowBytes * video->v_height;
		nbusy++;
	}
	/*
	 * The kernel's bootstrap page tables (start.s) map it with L2 blocks:
	 * physBase is congruent to virtBase modulo the block.
	 */
	uint64_t phys_base, offset = virt_base & (KERNEL_L2_BLOCK - 1);
	uint64_t guard = wide ? m->ram_size / 32 : 0;
	unsigned nram = wide ? m->nram : 1;
	if (m->mt8189 && place_in_ranges(m->ram, 1, low, KERNEL_L2_BLOCK, offset, size, 0, busy, nbusy, &phys_base)) {
		guard = 0;
		nram = 1;
	}
	if (!place_in_ranges(m->ram, nram, low, KERNEL_L2_BLOCK, offset, size, guard, busy, nbusy, &phys_base)) {
		if (sun) {
			panic("H700: no RAM range fits the kernel and bootstrap guard");
		}
		panic("not enough memory for the kernel image (%lu MB in 0x%lx-0x%lx above 0x%lx)",
		    size >> 20, ram.base, ram.end, low);
	}
	if (m->pool_size) {
		uint64_t end = m->pool_pa + m->pool_size, pooled_base;
		if (!place_in_ranges(m->ram, nram, MAX(low, end), KERNEL_L2_BLOCK, offset, size, guard, busy, nbusy,
		    &pooled_base)) {
			printf("pieboot: dropping display pool to fit the kernel, device tree and RAM disk\n");
		} else if (pooled_base >= ram.base + (ram.end - ram.base) / 2) {
			printf("pieboot: dropping display pool: kernel would start outside the lower half of the first RAM range\n");
		} else if (pooled_base - phys_base > ALIGN_UP(m->pool_size, KERNEL_L2_BLOCK)) {
			printf("pieboot: dropping display pool: a %lu MB pool would raise the kernel base by %lu MB\n",
			    m->pool_size >> 20, (pooled_base - phys_base) >> 20);
		} else {
			printf("pieboot: display pool 0x%lx-0x%lx (%lu MB)\n", m->pool_pa, end, m->pool_size >> 20);
			return pooled_base;
		}
		m->pool_pa = m->pool_size = 0;
	}
	return phys_base;
}

/* Every range of every /memory node into r, at most max of them; how many. */
static unsigned
fdt_memory(const struct fdt *fdt, struct place_range *r, unsigned max)
{
	unsigned n = 0;
	for (struct fdt_node *c = fdt->root->child; c; c = c->sibling) {
		const char *type = fdt_prop_str(c, "device_type");
		if (!type || strcmp(type, "memory")) {
			continue;
		}
		for (unsigned i = 0; i < fdt_reg_count(c) && n < max; i++) {
			uint64_t base, size;
			if (fdt_reg(c, i, &base, &size) && size) {
				r[n].base = base;
				r[n].end = base + size;
				n++;
			}
		}
	}
	return n;
}

/* The n ranges sorted by base, those that touch merged; how many are left. */
static unsigned
merge_ram(struct place_range *r, unsigned n)
{
	for (unsigned i = 1; i < n; i++) {             /* insertion sort by base */
		for (unsigned j = i; j > 0 && r[j].base < r[j - 1].base; j--) {
			struct place_range t = r[j];
			r[j] = r[j - 1];
			r[j - 1] = t;
		}
	}
	unsigned merged = n ? 1 : 0;
	for (unsigned i = 1; i < n; i++) {
		if (r[i].base <= r[merged - 1].end) {
			r[merged - 1].end = MAX(r[merged - 1].end, r[i].end);
		} else {
			r[merged++] = r[i];
		}
	}
	return merged;
}

static bool
h700_fail(bool strict, const char *why)
{
	if (strict) {
		panic("%s", why);
	}
	return false;
}

static bool
h700_reserve(const struct machine *m, struct place_range *ram, unsigned *nram, uint64_t base, uint64_t size,
    bool strict)
{
	if (!size || base > UINT64_MAX - size || base + size > UINT64_MAX - (SZ_16K - 1)) {
		return h700_fail(strict, "H700: invalid reservation");
	}
	struct place_range busy = { ALIGN_DOWN(base, SZ_16K), ALIGN_UP(base + size, SZ_16K) };
	if (strict) {
		printf("H700: reserve 0x%lx-0x%lx\n", busy.base, busy.end);
	}
	if (overlaps(busy.base, busy.end - busy.base, (uint64_t)(uintptr_t)__image_start,
	    (uint64_t)(__image_end - __image_start)) ||
	    overlaps(busy.base, busy.end - busy.base, m->fdt.pa, m->fdt.size) ||
	    overlaps(busy.base, busy.end - busy.base, m->initrd_start, m->initrd_end - m->initrd_start)) {
		return h700_fail(strict, "H700: reserved memory overlaps boot files");
	}
	if (!place_subtract(ram, nram, MAX_RAM_RANGES, busy)) {
		return h700_fail(strict, "H700: too many reserved RAM ranges");
	}
	if (!*nram) {
		return h700_fail(strict, "H700: reservations leave no RAM");
	}
	return true;
}

/*
 * Takes BL31, the /memreserve/ entries and the enabled /reserved-memory
 * ranges out of ram. strict: print each and panic on a bad one; otherwise
 * return false.
 */
static bool
h700_take_reserved(const struct machine *m, struct place_range *ram, unsigned *nram, bool strict)
{
	for (unsigned i = 0; i < *nram; i++) {
		if (ram[i].base < 0x40000000 || ram[i].end > 0x80000000 || ram[i].end <= ram[i].base) {
			return h700_fail(strict, "H700: RAM outside 0x40000000-0x80000000");
		}
	}
	if (!h700_reserve(m, ram, nram, 0x40000000, 0x40000, strict)) {
		return false;
	}
	for (unsigned i = 0; i < m->fdt.nreserves; i++) {
		uint64_t base = m->fdt.reserves[i].addr, size = m->fdt.reserves[i].size;
		if (size && base > UINT64_MAX - size) {
			return h700_fail(strict, "H700: overflowing memreserve");
		}
		if (size && !reserves_loaded(m, base, base + size) && !h700_reserve(m, ram, nram, base, size, strict)) {
			return false;
		}
	}
	struct fdt_node *parent = fdt_path(&m->fdt, "/reserved-memory");
	for (struct fdt_node *n = parent ? parent->child : NULL; n; n = n->sibling) {
		const char *status = fdt_prop_str(n, "status");
		if (status && strcmp(status, "okay") && strcmp(status, "ok")) {
			continue;
		}
		unsigned count = fdt_reg_count(n);
		if (!count && fdt_prop(n, "no-map") && !dynamic_reservation(n)) {
			return h700_fail(strict, "H700: no-map reservation has no reg");
		}
		for (unsigned i = 0; i < count; i++) {
			uint64_t base, size;
			if (!fdt_reg(n, i, &base, &size)) {
				return h700_fail(strict, "H700: reservation address is invalid");
			}
			if (!h700_reserve(m, ram, nram, base, size, strict)) {
				return false;
			}
		}
	}
	return true;
}

static void
h700_memory(struct machine *m)
{
	if (!h700(&m->fdt)) {
		return;
	}
	printf("H700: H700 memory handoff\n");
	h700_take_reserved(m, m->ram, &m->nram, true);
}

/*
 * On SM8250 boards the hypervisor, TrustZone and the coprocessors' firmware
 * have the start of RAM, in some twenty fixed no-map ranges with small gaps
 * between them. The kernel takes few DRAM holes, so its RAM starts above
 * the last of those in the first range. The other fixed ranges, such as the
 * splash screen's, become holes. Those with only a size are for Linux's
 * drivers to allocate, and name no memory.
 */
static void
sm8250_memory(struct machine *m)
{
	if (!sm8250(&m->fdt) || !m->nram) {
		return;
	}
	struct fdt_node *parent = fdt_path(&m->fdt, "/reserved-memory");
	unsigned n = reserved_ranges(&m->fdt, NULL), used = 0;
	struct place_range *nomap = balloc(sizeof(*nomap) * (n + 1));
	for (struct fdt_node *c = parent ? parent->child : NULL; c; c = c->sibling) {
		uint64_t base, size;
		for (unsigned i = 0; fdt_prop(c, "no-map") && i < fdt_reg_count(c) && used < n; i++) {
			if (fdt_reg(c, i, &base, &size) && size) {
				nomap[used++] = (struct place_range){ base, base + size };
			}
		}
	}
	uint64_t firmware = place_firmware_end(m->ram[0], nomap, used);
	printf("SM8250: firmware memory 0x%lx-0x%lx\n", m->ram[0].base, firmware);
	if (!place_subtract(m->ram, &m->nram, MAX_RAM_RANGES, (struct place_range){ m->ram[0].base, firmware })) {
		panic("SM8250: too many RAM ranges");
	}
	for (struct fdt_node *c = parent ? parent->child : NULL; c; c = c->sibling) {
		uint64_t base, size;
		for (unsigned i = 0; i < fdt_reg_count(c); i++) {
			if (!fdt_reg(c, i, &base, &size) || !size) {
				continue;
			}
			struct place_range busy = { ALIGN_DOWN(base, SZ_16K), ALIGN_UP(base + size, SZ_16K) };
			if (!place_subtract(m->ram, &m->nram, MAX_RAM_RANGES, busy)) {
				panic("SM8250: too many reserved RAM ranges");
			}
		}
	}
	if (!m->nram) {
		panic("SM8250: reservations leave no RAM");
	}
}

static void
coreboot_memory(struct machine *m, const struct Boot_Video *video)
{
	unsigned max = reserved_ranges(&m->fdt, NULL) + m->fdt.nreserves + 1;
	struct place_range *busy = balloc(sizeof(*busy) * max);
	unsigned count = reserved_ranges(&m->fdt, busy);
	for (unsigned i = 0; i < m->fdt.nreserves; i++) {
		uint64_t base = m->fdt.reserves[i].addr, size = m->fdt.reserves[i].size;
		if (size > UINT64_MAX - base) {
			panic("MT8189: bad memory reservation");
		}
		if (size && !reserves_loaded(m, base, base + size)) {
			busy[count++] = (struct place_range){ base, base + size };
		}
	}
	if (video) {
		uint64_t base = video->v_baseAddr;
		uint64_t size = ALIGN_UP(video->v_rowBytes * video->v_height, SZ_16K);
		if (size > UINT64_MAX - base) {
			panic("MT8189: bad framebuffer range");
		}
		busy[count++] = (struct place_range){ base, base + size };
	}

	unsigned n = 0, capacity = m->nram + count;
	struct place_range *ram = balloc(sizeof(*ram) * capacity);
	for (unsigned i = 0; i < m->nram; i++) {
		uint64_t base = ALIGN_UP(m->ram[i].base, SZ_16K), end = ALIGN_DOWN(m->ram[i].end, SZ_16K);
		if (base >= m->ram[i].base && base < end) {
			ram[n++] = (struct place_range){ base, end };
		}
	}
	for (unsigned i = 0; i < count; i++) {
		busy[i].base = ALIGN_DOWN(busy[i].base, SZ_16K);
		busy[i].end = ALIGN_UP(busy[i].end, SZ_16K);
		if (!busy[i].end || !place_subtract(ram, &n, capacity, busy[i])) {
			panic("MT8189: bad reserved memory range");
		}
	}
	if (!n) {
		panic("MT8189: reservations leave no RAM");
	}
	while (n > KERNEL_DRAM_HOLES_MAX) {
		unsigned small = 0;
		for (unsigned i = 1; i < n; i++) {
			if (ram[i].end - ram[i].base < ram[small].end - ram[small].base) {
				small = i;
			}
		}
		printf("pieboot: RAM 0x%lx-0x%lx left unused\n", ram[small].base, ram[small].end);
		n--;
		memmove(ram + small, ram + small + 1, sizeof(*ram) * (n - small));
	}
	memcpy(m->ram, ram, sizeof(*ram) * n);
	m->nram = n;
}

static void
h700_check_holes(const struct machine *m, const struct Boot_Video *video)
{
	if (!h700(&m->fdt)) {
		return;
	}
	struct place_range fb = { 0, 0 };
	unsigned holes = place_hole_count(m->ram, m->nram, fb);
	if (holes > KERNEL_DRAM_HOLES_MAX) {
		panic("H700: %u DRAM holes, kernel supports at most %u", holes, KERNEL_DRAM_HOLES_MAX);
	}
	if (video && video->v_baseAddr && video->v_rowBytes && video->v_height) {
		uint64_t base = video->v_baseAddr & ~1ULL;
		if (video->v_rowBytes > UINT64_MAX / video->v_height) {
			panic("H700: overflowing framebuffer");
		}
		uint64_t size = video->v_rowBytes * video->v_height;
		if (size > UINT64_MAX - (H700_KERNEL_PAGE - 1) || base > UINT64_MAX - size - (H700_KERNEL_PAGE - 1)) {
			panic("H700: overflowing framebuffer");
		}
		fb.base = ALIGN_DOWN(base, H700_KERNEL_PAGE);
		fb.end = ALIGN_UP(base + size, H700_KERNEL_PAGE);
		uint64_t dram_end = MAX(m->ram_base + m->ram_size, m->panic_pa + m->panic_size);
		if (fb.base >= m->ram_base && fb.end <= dram_end) {
			holes = place_hole_count(m->ram, m->nram, fb);
		}
	}
	if (holes > KERNEL_DRAM_HOLES_MAX) {
		panic("H700: %u DRAM holes with framebuffer, kernel supports at most %u", holes, KERNEL_DRAM_HOLES_MAX);
	}
}

/* A bundle's boot-args, before open_payload() checks the bundle; NULL if it has none. */
static const char *
peek_bootargs(uint64_t start, uint64_t end, size_t *len)
{
	static struct payload pl;
	*len = 0;
	if (!start || end <= start || bundle_open((const void *)(uintptr_t)start, end - start, &pl)) {
		return NULL;
	}
	*len = pl.bootargs_size;
	return pl.bootargs;
}

/*
 * The built-in DSI panel on RK3566 and RK3568 boards (rkdsi.c), else HDMI
 * (rkdisplay.c), with pieboot.hdmi=, pieboot.panel= and -v from the FDT's
 * boot-args or the bundle's: a framebuffer just below the panic region,
 * which pieboot_main() places at the top of the last RAM range, on the H700
 * once the reservations are out of RAM, clear of
 * pieboot, the FDT, the initrd, the /memreserve/ entries and the enabled
 * /reserved-memory ranges. HDMI comes first on a board without a panel and
 * when pieboot.hdmi= asks for it. The panel is dark while HDMI has the
 * console. The DSI host's colour bars keep the panel.
 * Not with pieboot.addmem or pieboot.memhole, which change the RAM ranges.
 */
static void
rk_display(struct machine *m, const char *fdt_args, size_t fdt_args_size, bool verbose, uint64_t *fb,
    uint64_t *fb_size)
{
	bool hdmi = rk_hdmi_board(&m->fdt), panel = rk_panel_board(&m->fdt);
	bool sun = sun_display_board(&m->fdt);
	if (fdt_find_compatible(m->fdt.root, "simple-framebuffer") || (!hdmi && !panel && !sun)) {
		return;
	}
	struct fdt_node *chosen = fdt_path(&m->fdt, "/chosen");
	uint64_t initrd_start = chosen_addr(chosen, "linux,initrd-start");
	uint64_t initrd_end = chosen_addr(chosen, "linux,initrd-end");
	size_t bundle_args_size;
	const char *bundle_args = peek_bootargs(initrd_start, initrd_end, &bundle_args_size);
	char opts[64] = "", panel_opts[64] = "", value[8];
	if (bootarg(fdt_args, fdt_args_size, "pieboot.addmem=", value, sizeof(value)) ||
	    bootarg(fdt_args, fdt_args_size, "pieboot.memhole=", value, sizeof(value)) ||
	    bootarg(bundle_args, bundle_args_size, "pieboot.addmem=", value, sizeof(value)) ||
	    bootarg(bundle_args, bundle_args_size, "pieboot.memhole=", value, sizeof(value))) {
		if (hdmi) {
			printf("pieboot: HDMI: not with pieboot.addmem or pieboot.memhole; HDMI left off\n");
		}
		if (panel || sun) {
			printf("pieboot: panel: not with pieboot.addmem or pieboot.memhole; the panel left off\n");
		}
		return;
	}
	bootarg(fdt_args, fdt_args_size, "pieboot.hdmi=", opts, sizeof(opts));
	bootarg(bundle_args, bundle_args_size, "pieboot.hdmi=", opts, sizeof(opts));
	bootarg(fdt_args, fdt_args_size, "pieboot.panel=", panel_opts, sizeof(panel_opts));
	bootarg(bundle_args, bundle_args_size, "pieboot.panel=", panel_opts, sizeof(panel_opts));

	struct place_range ram[MAX_RAM_RANGES];
	unsigned n = merge_ram(ram, fdt_memory(&m->fdt, ram, MAX_RAM_RANGES));
	if (sun && n && !h700_take_reserved(m, ram, &n, false)) {
		printf("pieboot: panel: the H700 reservations leave no usable RAM; the panel left off\n");
		return;
	}
	if (!n) {
		return;
	}
	struct place_range *top = &ram[n - 1];
	uint64_t end = top->end;
	if (top->end - top->base > 2 * PANIC_REGION_SIZE) {
		end = ALIGN_DOWN(top->end - PANIC_REGION_SIZE, SZ_16K);
	}
	unsigned nrsv = reserved_ranges(&m->fdt, NULL);
	struct place_range *busy = balloc(sizeof(*busy) * (4 + m->fdt.nreserves + nrsv));
	unsigned nbusy = 0;
	busy[nbusy++] = (struct place_range){ 0, top->base };
	busy[nbusy++] = (struct place_range){ (uint64_t)(uintptr_t)__image_start, (uint64_t)(uintptr_t)__image_end };
	busy[nbusy++] = (struct place_range){ m->fdt.pa, m->fdt.pa + m->fdt.size };
	busy[nbusy++] = (struct place_range){ initrd_start, initrd_end };
	for (unsigned i = 0; i < m->fdt.nreserves; i++) {
		busy[nbusy++] = (struct place_range){ m->fdt.reserves[i].addr,
			m->fdt.reserves[i].addr + m->fdt.reserves[i].size };
	}
	nbusy += reserved_ranges(&m->fdt, busy + nbusy);
	bool v = verbose || bootflag(bundle_args, bundle_args_size, "-v");
	bool hdmi_first = !panel || rk_hdmi_asked(opts);
	if (panel && !hdmi_first) {
		if (rk_panel(&m->fdt, panel_opts[0] ? panel_opts : NULL, v, (struct place_range){ top->base, end }, busy,
		    nbusy, fb, fb_size) || rk_panel_bars()) {
			return;
		}
	}
	if (hdmi && rk_hdmi(&m->fdt, opts[0] ? opts : NULL, v, end, busy, nbusy, fb, fb_size)) {
		if (panel) {
			rk_panel_off(&m->fdt, panel_opts[0] ? panel_opts : NULL, v);
		}
		return;
	}
	if (panel && hdmi_first) {
		rk_panel(&m->fdt, panel_opts[0] ? panel_opts : NULL, v, (struct place_range){ top->base, end }, busy, nbusy,
		    fb, fb_size);
	}
	if (sun) {
		sun_display(&m->fdt, panel_opts[0] ? panel_opts : NULL, v, (struct place_range){ top->base, end }, busy,
		    nbusy, fb, fb_size);
	}
}

/* --- kernels with a checksum --------------------------------------------------- */

/*
 * A kernel with a checksum for phys_base: checked, a compressed one unpacked
 * as low in RAM as there is room clear of all that is in use, then its
 * segments copied to their place. The room is free memory once the kernel
 * runs. pieboot.caches=0 in the FDT's boot-args leaves the caches off, which
 * takes much longer.
 */
static void
load_checked(const struct machine *m, const struct blob *b, struct kernel_image *k, const struct Boot_Video *video,
    uint64_t virt_base, uint64_t phys_base, uint64_t top, bool caches, void (*renew)(void),
    struct adt_node *chosen)
{
	unsigned nbusy = 0, nrsv = reserved_ranges(&m->fdt, NULL);
	struct place_range *busy = balloc(sizeof(*busy) * (6 + m->fdt.nreserves + nrsv));
	busy[nbusy++] = (struct place_range){ phys_base, top };
	busy[nbusy++] = (struct place_range){ (uint64_t)(uintptr_t)__image_start, (uint64_t)(uintptr_t)__image_end };
	busy[nbusy++] = (struct place_range){ m->fdt.pa, m->fdt.pa + m->fdt.size };
	busy[nbusy++] = (struct place_range){ m->initrd_start, m->initrd_end };
	busy[nbusy++] = (struct place_range){ m->pool_pa, m->pool_pa + m->pool_size };
	if (video) {
		busy[nbusy++] = (struct place_range){ video->v_baseAddr & ~1ULL,
			(video->v_baseAddr & ~1ULL) + video->v_rowBytes * video->v_height };
	}
	for (unsigned i = 0; i < m->fdt.nreserves; i++) {
		busy[nbusy++] = (struct place_range){ m->fdt.reserves[i].addr,
			m->fdt.reserves[i].addr + m->fdt.reserves[i].size };
	}
	nbusy += reserved_ranges(&m->fdt, busy + nbusy);
	uint64_t room = 0, size = b->lz4 ? ALIGN_UP(b->size, SZ_16K) : 0;
	if (size && !place_in_ranges(m->ram, m->nram, SZ_2M, SZ_2M, 0, size, 0, busy, nbusy, &room)) {
		panic_nokernel("no room to unpack the kernel (%lu MB)", size >> 20);
	}
	struct macho_job job = { .blob = b, .k = k, .room = (uint8_t *)(uintptr_t)room, .virt_base = virt_base,
		.phys_base = phys_base, .cached = true };
	fallback_renew();
	const struct place_range used[] = {
		{ (uint64_t)(uintptr_t)b->data, (uint64_t)(uintptr_t)b->data + b->stored },
		{ phys_base, top },
		{ room, room + size },
	};
	if (!caches || !with_caches(macho_job, &job, used, b->lz4 ? 3 : 2)) {
		job.cached = false;
		job.renew = renew;
		dcache_clean_invalidate(room, room + size);
		macho_job(&job);
	}
	fallback_renew();
	if (job.why) {
		panic_nokernel("the kernel in the bundle %s", job.why);
	}
	/* For measuring on machines without a serial console: microseconds each, and whether the caches were on. */
	uint32_t took[4] = { 0, 0, 0, job.cached };
	for (unsigned i = 0; i < 3; i++) {
		took[i] = (uint32_t)(job.ticks[i] * 1000000 / read_cntfrq());
	}
	adt_set(chosen, "pieboot,unpack", took, sizeof(took));
	if (!b->lz4) {
		printf("pieboot: kernel of %lu KB%s: checked in %lu ms, copied in %lu\n", (uint64_t)b->size >> 10,
		    job.cached ? "" : ", without the caches", (uint64_t)took[0] / 1000, (uint64_t)took[2] / 1000);
		return;
	}
	printf("pieboot: kernel unpacked at 0x%lx, %lu KB to %lu KB%s: checked in %lu ms, unpacked in %lu, copied in %lu\n",
	    room, (uint64_t)b->stored >> 10, (uint64_t)b->size >> 10, job.cached ? "" : ", without the caches",
	    (uint64_t)took[0] / 1000, (uint64_t)took[1] / 1000, (uint64_t)took[2] / 1000);
}

struct ramdisk_job {
	const struct blob *blob;
	uint8_t *to;
	bool cached, good;
	void (*renew)(void);
};

/* Checks a RAM disk, and unpacks it if it is compressed. As macho_job(): no output. */
static void
ramdisk_job(void *arg)
{
	struct ramdisk_job *j = arg;
	j->good = blob_good(j->blob, j->renew) &&
	    (!j->blob->lz4 || blob_unpack(j->blob, j->to, j->blob->size, j->cached, j->renew));
}

/* The bundle's RAM disk to pa, with zeroes after it up to len. */
static void
load_ramdisk(const struct blob *b, uint64_t pa, uint64_t len, bool caches, void (*renew)(void))
{
	struct ramdisk_job job = { .blob = b, .to = (uint8_t *)(uintptr_t)pa, .cached = true };
	const struct place_range used[] = {
		{ (uint64_t)(uintptr_t)b->data, (uint64_t)(uintptr_t)b->data + b->stored },
		{ pa, pa + len },
	};
	fallback_renew();
	if (!b->has_crc) {
		job.good = true;
	} else if (!caches || !with_caches(ramdisk_job, &job, used, b->lz4 ? 2 : 1)) {
		job.cached = false;
		job.renew = renew;
		ramdisk_job(&job);
	}
	fallback_renew();
	if (!job.good) {
		panic_nokernel("the RAM disk in the bundle is damaged");
	}
	if (!b->lz4) {
		memcpy(job.to, b->data, b->size);
	}
	memset(job.to + b->size, 0, len - b->size);
	printf("pieboot: RAM disk at 0x%lx, %lu bytes\n", pa, (uint64_t)b->size);
}

/* The FDT's own pieboot,display* properties: only what this boot's display code adds reaches the kernel. */
static void
drop_display_props(struct fdt_node *chosen)
{
	for (struct fdt_prop **p = chosen ? &chosen->props : NULL; p && *p;) {
		if (!strncmp((*p)->name, "pieboot,display", 15)) {
			*p = (*p)->next;
		} else {
			p = &(*p)->next;
		}
	}
}

static const char *
inspect_kernel(const struct machine *m, const struct blob *b, struct kernel_image *k)
{
	if (m->mt8189 && !b->lz4 && ((uintptr_t)b->data & 7)) {
		size_t have = MIN(b->size, MACHO_HEAD);
		void *head = balloc(have);
		memcpy(head, b->data, have);
		return macho_inspect(head, b->size, have, k);
	}
	return macho_inspect_part(b, b->lz4 ? balloc(MACHO_HEAD) : NULL, k);
}

void pieboot_main(void *fdt_blob);

void
pieboot_main(void *fdt_blob)
{
	static struct machine m;
	uint64_t pa, size;

	fdt_parse(&m.fdt, fdt_blob);
	m.mt8189 = fdt_is_compatible(m.fdt.root, "mediatek,mt8189");
	/* A fallback boot is set up before anything else; see fallback.c. */
	struct fdt_node *chosen = fdt_path(&m.fdt, "/chosen");
	const char *fdt_bootargs = fdt_prop_str(chosen, "bootargs");
	size_t fdt_bootargs_size = fdt_bootargs ? strlen(fdt_bootargs) + 1 : 0;
	char fallback_mode[8];
	enum fallback fallback = fallback_arm(&m.fdt,
	    bootarg(fdt_bootargs, fdt_bootargs_size, "pieboot.fallback=", fallback_mode, sizeof(fallback_mode)) ?
	    fallback_mode : NULL);
	/* The activity LED: on while pieboot runs (off at the kernel, blinking on an error). */
	led_init(&m.fdt);
	led_set(true);
	m.uart = find_console(&m);
	for (const char *const *c = (const char *const[]){ "arm,gic-400", "arm,cortex-a15-gic",
	    "arm,cortex-a9-gic", "arm,gic-v2", "arm,gic-v3", NULL }; *c && !m.gic; c++) {
		m.gic = fdt_find_compatible(m.fdt.root, *c);
	}
	pieboot_gic_v3 = m.gic != NULL && fdt_is_compatible(m.gic, "arm,gic-v3");
	char ramcons_arg[48];
	bool ramcons_bad = false;
	struct ramcons_log *last_log = m.mt8189 && fdt_is_compatible(m.fdt.root, "lenovo,quigon") &&
	    coreboot_node(&m.fdt) ? &m.last_log : NULL;
	if (bootarg(fdt_bootargs, fdt_bootargs_size, "pieboot.ramcons=", ramcons_arg, sizeof(ramcons_arg))) {
		const char *p = ramcons_arg;
		if (!(parse_u64(&p, &m.ramcons[0]) && *p++ == ',' && parse_u64(&p, &m.ramcons[1]) &&
		    ramcons_clear(&m.fdt, fdt_blob, fdt_bootargs, fdt_bootargs_size, m.ramcons[0], m.ramcons[1], false) &&
		    ramcons_init(m.ramcons[0], m.ramcons[1], last_log))) {
			m.ramcons[1] = 0;
			ramcons_bad = true;
		}
	} else if (m.mt8189 && coreboot_node(&m.fdt)) {
		if (!ramoops_region(&m.fdt, &m.ramcons[0], &m.ramcons[1]) ||
		    !ramcons_clear(&m.fdt, fdt_blob, fdt_bootargs, fdt_bootargs_size, m.ramcons[0], m.ramcons[1], true) ||
		    !ramcons_init(m.ramcons[0], m.ramcons[1], last_log)) {
			m.ramcons[1] = 0;
		}
	}
	uint64_t watchdog = 0;
	bool watchdog_bad = false;
	if (m.mt8189 && mtk_regs(&m.fdt, "mediatek,mt8189-wdt", 12, &pa)) {
		watchdog_bad = !mtkwdt_start(pa);
		if (!watchdog_bad || !mtkwdt_stop(pa)) {
			watchdog = pa;
			fallback_set_mtk(watchdog);
			if (watchdog_bad) {
				mtkwdt_renew(watchdog);
			}
		}
	}
	if (m.mt8189 && fdt_is_compatible(m.uart, "mediatek,mt6577-uart")) {
		if (enabled(m.uart) && fdt_reg(m.uart, 0, &pa, &size) && pa && !(pa & 3) && size >= 24) {
			uart_set_8250(pa, 2, 4);
		}
	} else if (m.uart && is_8250(m.uart) && fdt_reg(m.uart, 0, &pa, &size)) {
		uint32_t shift = 0, width = 1;
		fdt_prop_u32(m.uart, "reg-shift", &shift);
		fdt_prop_u32(m.uart, "reg-io-width", &width);
		uart_set_8250(pa, shift, width);
		/*
		 * The kernel's 8250 console is the DesignWare one, with 32-bit registers;
		 * the kernel for servers (acpi.c) takes a 16550 with byte registers too.
		 */
		m.uart_kernel = (fdt_is_compatible(m.uart, "snps,dw-apb-uart") && width == 4 && shift >= 2) ||
		    (fdt_is_compatible(m.fdt.root, "pie,sbsa") && (width == 1 || (width == 4 && shift >= 2)));
	} else if (m.uart && fdt_reg(m.uart, 0, &pa, &size)) {
		uart_set_base(pa);
		m.uart_kernel = true;
		/* A UART the firmware has not set up: 115200 from its clock. */
		uint32_t clk = 0;
		struct fdt_prop *clocks = fdt_prop(m.uart, "clocks");
		struct fdt_node *provider = clocks && clocks->len >= 4 ?
		    fdt_find_phandle(m.fdt.root, (uint32_t)fdt_read_cells(clocks->val, 1)) : NULL;
		if (provider && fdt_is_compatible(provider, "fixed-clock")) {
			fdt_prop_u32(provider, "clock-frequency", &clk);
		}
		uart_setup(clk, 115200);
	}
	/*
	 * The screen first: the pie, or with -v everything after as text as
	 * well as on the UART. The kernel gets the same framebuffer.
	 */
	bool verbose = bootflag(fdt_bootargs, fdt_bootargs_size, "-v");
	static struct Boot_Video video;
	uint64_t rk_fb = 0, rk_fb_size = 0;
	m.initrd_start = chosen_addr(chosen, "linux,initrd-start");
	m.initrd_end = chosen_addr(chosen, "linux,initrd-end");
	drop_display_props(chosen);
	rk_display(&m, fdt_bootargs, fdt_bootargs_size, verbose, &rk_fb, &rk_fb_size);
	bool have_video = dt_framebuffer(&m.fdt, &video) ||
	    (m.mt8189 && coreboot_framebuffer(&m, &video)) ||
	    sm8250_framebuffer(&m.fdt, fdt_bootargs, fdt_bootargs_size, &video) || (mbox_init(&m.fdt) && mbox_framebuffer(&video));
	if (have_video) {
		fbcon_init(video.v_baseAddr, (uint32_t)video.v_width, (uint32_t)video.v_height,
		    (uint32_t)video.v_rowBytes, (uint32_t)(video.v_depth & 0xff), verbose && !rk_fb_size);
		if (verbose && rk_fb_size) {
			fbcon_text();
		}
		if (m.mt8189) {
			obiwan_backlight(&m.fdt);
		}
	}
	const char *model = fdt_prop_str(m.fdt.root, "model");
	printf("\npieboot: boot shim for xnu, EL%u, FDT at %p%s%s\n", current_el(), fdt_blob,
	    model ? ", " : "", model ? model : "");
	if (have_video) {
		printf("pieboot: framebuffer 0x%lx, %lux%lu, %lu bytes/row, %lu bpp\n", video.v_baseAddr,
		    video.v_width, video.v_height, video.v_rowBytes, video.v_depth & 0xff);
	}
	if (m.mt8189) {
		const char *state = watchdog ? "on, 31 s" : "unavailable";
		if (watchdog_bad) {
			state = watchdog ? "unexpected mode, still on" : "unexpected mode, stopped";
		}
		printf("pieboot: MT8189 watchdog %s, RAM console %lu bytes\n", state, m.ramcons[1]);
		if (watchdog && !mtkwdt_external(watchdog)) {
			printf("pieboot: MT8189 watchdog: the external reset bit does not read back\n");
		}
		if (firmware_left(&m.fdt, m.ramcons[0], ramoops_node(&m.fdt)) < m.ramcons[1]) {
			printf("pieboot: RAM console 0x%lx is in no other memory of the device tree\n", m.ramcons[0]);
		}
	}
	fallback_report(fallback);
	if (h700(&m.fdt)) {
		printf("H700: H700 Cortex-A53 GICv2\n");
		if (m.ramcons[1]) {
			printf("H700: RAM console 0x%lx size 0x%lx in a memreserve\n", m.ramcons[0], m.ramcons[1]);
		} else {
			printf("H700: no RAM console\n");
		}
	}
	if (ramcons_bad) {
		if (h700(&m.fdt)) {
			printf("H700: RAM console needs reserved DRAM clear of firmware and boot files\n");
		} else {
			printf("pieboot: pieboot.ramcons must name 13 bytes to 256 MB, 4-byte aligned, outside RAM and the boot files; "
			    "no RAM console\n");
		}
	}
	if (m.uart && !uart_working()) {
		printf("pieboot: the serial console's UART does not take output; serial is off\n");
	}
	m.shim_psci = psci_setup(&m.fdt, current_el());

	if (!m.initrd_start || m.initrd_end <= m.initrd_start) {
		panic_nokernel("no initrd: load the xnu kernel or bundle as the initrd");
	}
	struct payload pl;
	open_payload((const uint8_t *)(uintptr_t)m.initrd_start, m.initrd_end - m.initrd_start, &pl);
	if (!verbose && bootflag(pl.bootargs, pl.bootargs_size, "-v")) {
		verbose = true;
		fbcon_text();           /* with what was printed so far */
	}
	/*
	 * Memory: every range of every /memory node, sorted and merged. The
	 * kernel manages the span from the first to the last; the gaps between
	 * (the VideoCore carve-out, the peripheral window) become dram-holes.
	 */
	m.nram = fdt_memory(&m.fdt, m.ram, MAX_RAM_RANGES);
	select_kernel(&m.fdt, &pl, fdt_bootargs);
	scan_addmem(&m, fdt_bootargs, fdt_bootargs ? strlen(fdt_bootargs) + 1 : 0);
	scan_addmem(&m, pl.bootargs, pl.bootargs_size);
	if (!m.nram) {
		panic("no /memory node");
	}
	m.nram = merge_ram(m.ram, m.nram);
	scan_memhole(&m, fdt_bootargs, fdt_bootargs ? strlen(fdt_bootargs) + 1 : 0);
	scan_memhole(&m, pl.bootargs, pl.bootargs_size);
	h700_memory(&m);
	sm8250_memory(&m);
	if (m.mt8189) {
		coreboot_memory(&m, have_video ? &video : NULL);
	}
	/* RAM that pieboot.addmem added: the RAM console must stay clear of it too. */
	for (unsigned i = 0; m.ramcons[1] && i < m.nram; i++) {
		if (overlaps(m.ramcons[0], m.ramcons[1], m.ram[i].base, m.ram[i].end - m.ram[i].base)) {
			ramcons_init(0, 0, NULL);
			m.ramcons[1] = 0;
			printf("pieboot: pieboot.ramcons overlaps RAM; no RAM console\n");
		}
	}
	/*
	 * The panic region: the top of the last RAM range, above the memory the
	 * kernel manages, so that a panic log survives a warm reset.
	 */
	struct place_range *last = &m.ram[m.nram - 1];
	if (last->end - last->base > 2 * PANIC_REGION_SIZE) {
		m.panic_size = PANIC_REGION_SIZE;
		m.panic_pa = ALIGN_DOWN(last->end - m.panic_size, SZ_16K);
		last->end = m.panic_pa;
		show_previous_panic(&m, fallback != FALLBACK_ARMED && fallback != FALLBACK_H700_WDT_ARMED);
	}
	if (fallback == FALLBACK_H700_WDT_ARMED || watchdog) {
		fallback_renew();
	}
	if (rk_fb_size) {
		if (last->end == rk_fb + rk_fb_size && rk_fb > last->base) {
			last->end = rk_fb;
		} else {
			printf("pieboot: the framebuffer 0x%lx-0x%lx is not at the top of RAM; the kernel keeps it out as a hole\n",
			    rk_fb, rk_fb + rk_fb_size);
		}
	}
	m.ram_base = m.ram[0].base;
	m.ram_size = m.ram[m.nram - 1].end - m.ram_base;
	h700_check_holes(&m, have_video ? &video : NULL);
	for (unsigned i = 0; i < m.nram; i++) {
		printf("pieboot: RAM 0x%lx-0x%lx\n", m.ram[i].base, m.ram[i].end);
	}

	struct kernel_image k;
	const char *why = inspect_kernel(&m, &pl.kernel, &k);
	if (why) {
		panic_nokernel("%s", why);
	}

	m.timebase = read_cntfrq();
	uint32_t tf;
	struct fdt_node *timer = fdt_find_compatible(m.fdt.root, "arm,armv8-timer");
	if (timer && fdt_prop_u32(timer, "clock-frequency", &tf)) {
		m.timebase = tf;
	}
	m.boot_mpidr = read_sysreg_mpidr();
	m.next_phandle = 0x10000;
	m.io_base = UINT64_MAX;
	for (struct fdt_node *c = m.fdt.root->child; c; c = c->sibling) {
		if (!is_toplevel_skipped(c)) {
			scan_io_range(&m, c);
		}
	}
	if (m.io_base == UINT64_MAX) {
		panic("no memory-mapped devices in the FDT");
	}

	uint64_t virt_base = ALIGN_DOWN(k.vbase, SZ_2M);
	uint64_t ram_end = m.ram_base + m.ram_size;
	printf("pieboot: kernel va 0x%lx-0x%lx entry 0x%lx\n", k.vbase, k.vend, k.entry);

	/*
	 * The device tree first, as the kernel's place depends on its size:
	 * built with a provisional RAM disk address, set below (the same size).
	 * After the kernel (offsets from physBase, which is 2 MB-aligned):
	 * the device tree, the RAM disk and boot_args.
	 */
	mbox_init(&m.fdt);
	if (fallback == FALLBACK_H700_WDT_ARMED || watchdog) {
		fallback_renew();
	}
	struct boot_tree tree = build_adt(&m, 0, pl.ramdisk.size);
	uint64_t dt_size = adt_size(tree.root);
	uint64_t dt_off = ALIGN_UP(k.vend - virt_base, SZ_16K);
	uint64_t ramdisk_off = ALIGN_UP(dt_off + dt_size + SZ_16K, SZ_16K);
	/* memdev counts whole pages (and rounds down): pad with zeroes. */
	uint64_t ramdisk_len = ALIGN_UP(pl.ramdisk.size, SZ_16K);
	uint64_t ba_off = ALIGN_UP(ramdisk_off + ramdisk_len, SZ_16K);
	uint64_t top_off = ALIGN_UP(ba_off + sizeof(struct boot_args), SZ_16K);

	carve_display_pool(&m, fdt_bootargs, &pl, have_video ? &video : NULL);
	uint64_t phys_base = place_kernel(&m, have_video ? &video : NULL, virt_base, top_off);
	uint64_t dt_pa = phys_base + dt_off;
	uint64_t ramdisk_pa = phys_base + ramdisk_off;
	uint64_t ba_pa = phys_base + ba_off;
	uint64_t top = phys_base + top_off;
	printf("pieboot: physBase 0x%lx virtBase 0x%lx\n", phys_base, virt_base);
	if (h700(&m.fdt)) {
		printf("H700: kernel 0x%lx-0x%lx\n", phys_base, top);
		printf("H700: IO 0x%lx-0x%lx\n", m.io_base, m.io_end);
	}
	/* Nothing cached for this memory may land on top of what pieboot writes there. */
	dcache_clean_invalidate(phys_base, top);
	char caches_arg[4];
	bool caches = !(bootarg(fdt_bootargs, fdt_bootargs_size, "pieboot.caches=", caches_arg, sizeof(caches_arg)) &&
	    caches_arg[0] == '0');
	void (*renew)(void) = watchdog ? fallback_renew : NULL;
	if (pl.kernel.lz4 || pl.kernel.has_crc) {
		load_checked(&m, &pl.kernel, &k, have_video ? &video : NULL, virt_base, phys_base, top,
		    caches, renew, tree.chosen);
	} else {
		macho_load(&k, pl.kernel.data, virt_base, phys_base, false);
	}
	macho_print(&k, virt_base, phys_base);

	if (m.pool_size) {
		uint64_t range[2] = { m.pool_pa, m.pool_size };
		struct pmap_io_range pool = { m.pool_pa, m.pool_size, VM_WIMG_WCOMB, 'DPOL' };
		adt_set(tree.chosen, "pieboot,display-pool", range, sizeof(range));
		adt_set(tree.defaults, "pmap-io-ranges", &pool, sizeof(pool));
	}
	if (pl.ramdisk.size) {
		uint64_t range[2] = { ramdisk_pa, ramdisk_len };
		adt_set(tree.memmap, "RAMDisk", range, sizeof(range));
	}
	dt_size = adt_size(tree.root);
	if (dt_off + dt_size > ramdisk_off) {
		panic("the device tree outgrew its room (%lu bytes)", dt_size);
	}

	adt_serialize(tree.root, (uint8_t *)(uintptr_t)dt_pa);
	if (pl.ramdisk.size) {
		load_ramdisk(&pl.ramdisk, ramdisk_pa, ramdisk_len, caches, renew);
		if (watchdog) {
			fallback_renew();
		}
	}

	struct boot_args *ba = (struct boot_args *)(uintptr_t)ba_pa;
	memset(ba, 0, sizeof(*ba));
	ba->Revision = kBootArgsRevision2;
	ba->Version = kBootArgsVersion2;
	ba->virtBase = virt_base;
	ba->physBase = phys_base;
	ba->memSize = ram_end - phys_base;
	ba->memSizeActual = 0;
	for (unsigned i = 0; i < m.nram; i++) {
		ba->memSizeActual += m.ram[i].end - m.ram[i].base;
	}
	ba->topOfKernelData = top;
	ba->deviceTreeP = virt_base + (dt_pa - phys_base);
	ba->deviceTreeLength = (uint32_t)dt_size;
	if (have_video) {
		ba->Video = video;
		/*
		 * As boot.efi does: graphics mode, unless -v, keeps xnu's
		 * text console off the screen (PE_create_console), so the pie
		 * stays; text mode shows the kernel's messages.
		 */
		ba->Video.v_display = verbose ? 0 : 1;
	}
	/*
	 * The boot-args with Android's SM8250 device tree are for Linux, and
	 * long enough to crowd the bundle's out of the kernel's line. pieboot
	 * still reads its own from them.
	 */
	if (fdt_bootargs && !fdt_is_compatible(m.fdt.root, "qcom,kona")) {
		strlcpy(ba->CommandLine, fdt_bootargs, sizeof(ba->CommandLine));
	}
	if (pl.bootargs_size) {
		char extra[BOOT_LINE_LENGTH];
		size_t n = MIN(pl.bootargs_size, sizeof(extra) - 1);
		memcpy(extra, pl.bootargs, n);
		extra[n] = 0;
		if (ba->CommandLine[0]) {
			strlcat(ba->CommandLine, " ", sizeof(ba->CommandLine));
		}
		strlcat(ba->CommandLine, extra, sizeof(ba->CommandLine));
	}

	uint64_t entry_pa = phys_base + (k.entry - virt_base);
	printf("pieboot: device tree 0x%lx (%lu bytes), boot_args 0x%lx, top 0x%lx\n",
	    dt_pa, dt_size, ba_pa, top);
	printf("pieboot: boot-args \"%s\"\n", ba->CommandLine);
	if (watchdog) {
		char value[4];
		if (bootarg(ba->CommandLine, strlen(ba->CommandLine) + 1, "pieboot.watchdog=", value, sizeof(value)) &&
		    !strcmp(value, "1")) {
			mtkwdt_renew(watchdog);
		} else if (!mtkwdt_stop(watchdog)) {
			printf("pieboot: watchdog still on, 31 s\n");
			mtkwdt_renew(watchdog);
		} else {
			fallback_set_mtk(0);
		}
	}
	printf("pieboot: entering kernel at 0x%lx\n\n", entry_pa);
	led_set(false);
	/* What pieboot wrote with the caches off, as the kernel will read it with them on. */
	dcache_clean_invalidate(phys_base, top);
	if (m.panic_size) {
		dcache_clean_invalidate(m.panic_pa, m.panic_pa + m.panic_size);
	}
	fallback_renew();
	pieboot_enter_kernel(entry_pa, ba_pa);
}
