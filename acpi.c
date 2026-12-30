/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * ACPI tables to a flattened device tree. See acpi.h.
 *
 * Only the static tables are read (MADT, FADT, GTDT, MCFG, SPCR, IORT, TPM2),
 * whose layouts are in the ACPI specification, 5.2, the PCI Firmware, SPCR and
 * TCG ACPI specifications, and Arm's DEN0049. The DSDT's bytecode is not run.
 * Only two things are looked for in it: a PL061 with its event pins, which is
 * how virtual machines press the power button, and where a TPM's registers are.
 */
#include "acpi.h"
#include "lib.h"

/* --- reading tables ----------------------------------------------------------- */

/* Little-endian and not always aligned. */
static uint32_t
le32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint16_t
le16(const uint8_t *p)
{
	return (uint16_t)(p[0] | p[1] << 8);
}

static uint64_t
le64(const uint8_t *p)
{
	return le32(p) | (uint64_t)le32(p + 4) << 32;
}

#define SDT_HEADER 36
#define RSDP_SIZE  36           /* from revision 2 on, at least */

static bool
checksum_ok(const uint8_t *p, uint32_t n)
{
	uint8_t sum = 0;
	for (uint32_t i = 0; i < n; i++) {
		sum = (uint8_t)(sum + p[i]);
	}
	return sum == 0;
}

static const uint8_t *
map_table(const struct acpi_machine *m, uint64_t pa, uint32_t *length)
{
	const uint8_t *t = pa ? m->map(pa, SDT_HEADER) : NULL;
	if (!t) {
		return NULL;
	}
	*length = le32(t + 4);
	if (*length < SDT_HEADER || *length > (1u << 24) || !(t = m->map(pa, *length)) || !checksum_ok(t, *length)) {
		return NULL;
	}
	return t;
}

const void *
acpi_table(const struct acpi_machine *m, const char *signature, uint32_t *length)
{
	const uint8_t *rsdp = m->rsdp;
	if (!rsdp || memcmp(rsdp, "RSD PTR ", 8) || !checksum_ok(rsdp, 20) || rsdp[15] < 2) {
		return NULL;                    /* Arm needs ACPI 5.1, so an XSDT */
	}
	uint32_t xlen, len, size = le32(rsdp + 20);
	/* What is past the 36 bytes only in the same page: nothing else says that there is memory. */
	if (size < RSDP_SIZE || size - 1 > (((uintptr_t)rsdp + RSDP_SIZE - 1) | 4095) - (uintptr_t)rsdp ||
	    !checksum_ok(rsdp, size)) {
		return NULL;
	}
	const uint8_t *xsdt = map_table(m, le64(rsdp + 24), &xlen);
	if (!xsdt || memcmp(xsdt, "XSDT", 4)) {
		return NULL;
	}
	for (uint32_t off = SDT_HEADER; off + 8 <= xlen; off += 8) {
		const uint8_t *t = map_table(m, le64(xsdt + off), &len);
		if (t && !memcmp(t, signature, 4)) {
			*length = len;
			return t;
		}
	}
	return NULL;
}

unsigned
acpi_pci_hosts(const struct acpi_machine *m, struct acpi_pci *h, unsigned max)
{
	uint32_t len;
	unsigned n = 0;
	const uint8_t *t = acpi_table(m, "MCFG", &len);
	for (uint32_t off = SDT_HEADER + 8; t && off + 16 <= len; off += 16) {
		/* The address is bus 0's, whatever the first bus. */
		struct acpi_pci e = { le64(t + off), le16(t + off + 8), t[off + 10], t[off + 11] };
		unsigned inside = 0;
		if (e.last_bus < e.first_bus) {
			continue;
		}
		for (unsigned i = 0; i < m->nroots; i++) {
			const struct acpi_pci *r = &m->roots[i];
			inside += r->segment == e.segment && r->first_bus >= e.first_bus && r->first_bus <= e.last_bus;
		}
		for (unsigned i = 0; i < (inside > 1 ? m->nroots : 1) && n < max; i++) {
			struct acpi_pci one = e;
			if (inside > 1) {
				const struct acpi_pci *r = &m->roots[i];
				if (r->segment != e.segment || r->first_bus < e.first_bus || r->first_bus > e.last_bus) {
					continue;
				}
				one.first_bus = r->first_bus;
				one.last_bus = r->last_bus < e.last_bus ? r->last_bus : e.last_bus;
			}
			one.ecam += (uint64_t)one.first_bus << 20;
			h[n++] = one;
		}
	}
	return n;
}

unsigned
acpi_tidy_ram(struct acpi_range *r, unsigned n, unsigned max)
{
	for (unsigned i = 1; i < n; i++) {
		for (unsigned j = i; j > 0 && r[j].base < r[j - 1].base; j--) {
			struct acpi_range t = r[j];
			r[j] = r[j - 1];
			r[j - 1] = t;
		}
	}
	unsigned out = 0;
	for (unsigned i = 0; i < n; i++) {
		if (!r[i].size) {
			continue;
		}
		if (out && r[i].base <= r[out - 1].base + r[out - 1].size) {
			uint64_t end = MAX(r[i].base + r[i].size, r[out - 1].base + r[out - 1].size);
			r[out - 1].size = end - r[out - 1].base;
		} else {
			r[out++] = r[i];
		}
	}
	while (out > max) {
		unsigned least = 0;
		for (unsigned i = 1; i < out; i++) {
			if (r[i].size < r[least].size) {
				least = i;
			}
		}
		for (unsigned i = least; i + 1 < out; i++) {
			r[i] = r[i + 1];
		}
		out--;
	}
	return out;
}

unsigned
acpi_usable_ram(struct acpi_range *r, unsigned n, unsigned max, uint64_t first)
{
	n = acpi_tidy_ram(r, n, n);
	for (unsigned i = 0; i < n; i++) {
		uint64_t base = ALIGN_UP(r[i].base, 0x10000), end = ALIGN_DOWN(r[i].base + r[i].size, 0x10000);
		r[i].base = base;
		r[i].size = end > base ? end - base : 0;
	}
	unsigned skip = 0;
	while (skip < n && r[skip].size < first) {
		skip++;
	}
	if (skip < n) {
		for (unsigned i = 0; i < skip; i++) {
			r[i].size = 0;
		}
	}
	return acpi_tidy_ram(r, n, max);
}

uint64_t
acpi_ram_size(const struct acpi_range *r, unsigned n)
{
	uint64_t size = 0;
	while (n--) {
		size += r++->size;
	}
	return size;
}

__attribute__((format(printf, 2, 3))) static void
note(const struct acpi_machine *m, const char *fmt, ...)
{
	char line[160];
	va_list ap;
	if (!m->note) {
		return;
	}
	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	m->note(line);
}

/* --- writing the device tree --------------------------------------------------- */

#define FDT_HEADER   40
#define FDT_RESERVE  16                 /* the one, empty, entry that ends the list */
#define MAX_STRINGS  1024
#define CELLS_MAX    128

struct writer {
	uint8_t *buf;
	size_t size, at;
	char strings[MAX_STRINGS];
	size_t nstrings;
	bool full;
};

static void
put32(struct writer *w, uint32_t v)
{
	if (w->at + 4 > w->size) {
		w->full = true;
		return;
	}
	for (int i = 0; i < 4; i++) {
		w->buf[w->at++] = (uint8_t)(v >> (24 - 8 * i));
	}
}

static void
put_bytes(struct writer *w, const void *p, size_t n)
{
	size_t padded = (n + 3) & ~(size_t)3;
	if (w->at + padded > w->size) {
		w->full = true;
		return;
	}
	memset(w->buf + w->at, 0, padded);
	memcpy(w->buf + w->at, p, n);
	w->at += padded;
}

static uint32_t
string_offset(struct writer *w, const char *s)
{
	size_t n = strlen(s) + 1;
	for (size_t off = 0; off < w->nstrings; off += strlen(w->strings + off) + 1) {
		if (!strcmp(w->strings + off, s)) {
			return (uint32_t)off;
		}
	}
	if (w->nstrings + n > sizeof(w->strings)) {
		w->full = true;
		return 0;
	}
	memcpy(w->strings + w->nstrings, s, n);
	w->nstrings += n;
	return (uint32_t)(w->nstrings - n);
}

static void
begin(struct writer *w, const char *name)
{
	put32(w, 1);
	put_bytes(w, name, strlen(name) + 1);
}

static void
begin_at(struct writer *w, const char *name, uint64_t unit)
{
	char full[48];
	snprintf(full, sizeof(full), "%s@%lx", name, (unsigned long)unit);
	begin(w, full);
}

static void
end(struct writer *w)
{
	put32(w, 2);
}

static void
prop(struct writer *w, const char *name, const void *val, size_t len)
{
	put32(w, 3);
	put32(w, (uint32_t)len);
	put32(w, string_offset(w, name));
	put_bytes(w, val, len);
}

static void
prop_str(struct writer *w, const char *name, const char *s)
{
	prop(w, name, s, strlen(s) + 1);
}

struct cells {
	uint8_t b[4 * CELLS_MAX];
	unsigned n;
};

static void
cell(struct cells *c, uint32_t v)
{
	if (c->n < CELLS_MAX) {
		for (int i = 0; i < 4; i++) {
			c->b[4 * c->n + (unsigned)i] = (uint8_t)(v >> (24 - 8 * i));
		}
		c->n++;
	}
}

static void
cell64(struct cells *c, uint64_t v)
{
	cell(c, (uint32_t)(v >> 32));
	cell(c, (uint32_t)v);
}

static void
prop_cells(struct writer *w, const char *name, const struct cells *c)
{
	prop(w, name, c->b, 4 * c->n);
}

static void
prop_u32(struct writer *w, const char *name, uint32_t v)
{
	struct cells c = { .n = 0 };
	cell(&c, v);
	prop_cells(w, name, &c);
}

static void
prop_reg(struct writer *w, uint64_t base, uint64_t size)
{
	struct cells c = { .n = 0 };
	cell64(&c, base);
	cell64(&c, size);
	prop_cells(w, "reg", &c);
}

/* --- the machine ------------------------------------------------------------------ */

#define PHANDLE_GIC   1
#define PHANDLE_ITS   2                 /* the first; the others follow */
#define MAX_REDIST    8
#define MAX_ITS       8
#define MAX_MSI_MAP   256
#define GICD_SIZE     0x10000
#define GICR_SIZE     0x20000
#define GICR_SIZE_V4  0x40000
#define ITS_SIZE      0x20000

struct gic {
	uint64_t dist;
	struct {
		uint64_t base;
		uint32_t id;
	} its[MAX_ITS];
	unsigned nits, more_its;
	uint8_t version;
	struct acpi_range redist[MAX_REDIST];
	unsigned nredist;
	unsigned ncpus;
	uint32_t pmu;
	bool pmu_edge;
	bool too_many;
};

#define GICC_ENABLED         (1u << 0)
#define GICC_PMU_EDGE        (1u << 1)
#define GICC_ONLINE_CAPABLE  (1u << 3)

/* Calls fn for every subtable of the MADT. */
static void
each_madt(const uint8_t *t, uint32_t len, void (*fn)(const uint8_t *e, uint8_t n, void *arg), void *arg)
{
	for (uint32_t off = SDT_HEADER + 8; off + 2 <= len && t[off + 1] >= 2 && off + t[off + 1] <= len; off += t[off + 1]) {
		fn(t + off, t[off + 1], arg);
	}
}

static void
add_redist(struct gic *g, uint64_t base, uint64_t size)
{
	if (!base) {
		return;
	}
	for (unsigned i = 0; i < g->nredist; i++) {
		if (base >= g->redist[i].base && base + size <= g->redist[i].base + g->redist[i].size) {
			return;
		}
		if (base == g->redist[i].base + g->redist[i].size) {
			g->redist[i].size += size;
			return;
		}
	}
	if (g->nredist == MAX_REDIST) {
		g->too_many = true;
		return;
	}
	g->redist[g->nredist++] = (struct acpi_range){ base, size };
}

static void
scan_gic(const uint8_t *e, uint8_t n, void *arg)
{
	struct gic *g = arg;
	switch (e[0]) {
	case 0x0b:                              /* GICC */
		if (n >= 76 && (le32(e + 12) & GICC_ENABLED)) {
			if (!g->ncpus++) {
				g->pmu = le32(e + 20);
				g->pmu_edge = (le32(e + 12) & GICC_PMU_EDGE) != 0;
			}
		}
		break;
	case 0x0c:                              /* GICD */
		if (n >= 21) {
			g->dist = le64(e + 8);
			g->version = e[20];
		}
		break;
	case 0x0e:                              /* GICR: a range of redistributors */
		if (n >= 16) {
			add_redist(g, le64(e + 4), le32(e + 12));
		}
		break;
	case 0x0f:                              /* ITS */
		if (n >= 16 && le64(e + 8)) {
			if (g->nits == MAX_ITS) {
				g->more_its++;
				break;
			}
			g->its[g->nits].id = le32(e + 4);
			g->its[g->nits++].base = le64(e + 8);
		}
		break;
	}
}

/*
 * Without GICR ranges, each CPU's entry has its redistributor. A GICv4 has
 * them twice as large, which no table says: seen by how far apart they are.
 */
struct frames {
	struct gic *g;
	uint64_t last, size;
	bool closer;
};

static void
measure_frames(const uint8_t *e, uint8_t n, void *arg)
{
	struct frames *f = arg;
	if (e[0] == 0x0b && n >= 76 && (le32(e + 12) & GICC_ENABLED)) {
		uint64_t base = le64(e + 60), apart = base > f->last ? base - f->last : f->last - base;
		if (f->last && base) {
			f->closer = f->closer || apart < GICR_SIZE_V4;
			f->size = apart == GICR_SIZE_V4 && !f->closer ? GICR_SIZE_V4 : f->closer ? GICR_SIZE : f->size;
		}
		f->last = base;
	}
}

static void
scan_gicc_redist(const uint8_t *e, uint8_t n, void *arg)
{
	const struct frames *f = arg;
	if (e[0] == 0x0b && n >= 76 && (le32(e + 12) & GICC_ENABLED)) {
		add_redist(f->g, le64(e + 60), f->size);
	}
}

static void
scan_redist(const uint8_t *madt, uint32_t len, struct gic *g)
{
	each_madt(madt, len, scan_gic, g);
	if (!g->nredist) {
		struct frames f = { .g = g, .size = GICR_SIZE };
		each_madt(madt, len, measure_frames, &f);
		each_madt(madt, len, scan_gicc_redist, &f);
	}
}

unsigned
acpi_redistributors(const struct acpi_machine *m, struct acpi_range *r, unsigned max)
{
	uint32_t len;
	const uint8_t *madt = acpi_table(m, "APIC", &len);
	struct gic g;

	memset(&g, 0, sizeof(g));
	if (madt) {
		scan_redist(madt, len, &g);
	}
	unsigned n = g.nredist < max ? g.nredist : max;
	memcpy(r, g.redist, n * sizeof(*r));
	return n;
}

static void
write_cpu(const uint8_t *e, uint8_t n, void *arg)
{
	struct writer *w = arg;
	if (e[0] != 0x0b || n < 76 || !(le32(e + 12) & GICC_ENABLED)) {
		return;
	}
	uint64_t mpidr = le64(e + 68) & 0xff00ffffffULL;
	struct cells reg = { .n = 0 };
	cell64(&reg, mpidr);
	begin_at(w, "cpu", mpidr);
	prop_str(w, "device_type", "cpu");
	prop_str(w, "compatible", "arm,armv8");
	prop_cells(w, "reg", &reg);
	prop_str(w, "enable-method", "psci");
	end(w);
}

/* A PPI or SPI as a GIC specifier: { type, number, flags }. */
static void
gic_specifier(struct cells *c, uint32_t gsiv, bool edge)
{
	cell(c, gsiv < 32 ? 1 : 0);
	cell(c, gsiv < 32 ? gsiv - 16 : gsiv - 32);
	cell(c, edge ? 1 : 4);
}

static void
write_timer(struct writer *w, const uint8_t *t, uint32_t len)
{
	/* The device tree's order: secure and non-secure physical, virtual, hypervisor. */
	static const uint8_t offsets[] = { 48, 56, 64, 72 };
	struct cells irqs = { .n = 0 };
	for (unsigned i = 0; i < sizeof(offsets); i++) {
		uint32_t gsiv = 0, flags = 0;
		if (offsets[i] + 8u <= len) {
			gsiv = le32(t + offsets[i]);
			flags = le32(t + offsets[i] + 4);
		}
		if (gsiv < 16 || gsiv > 31) {   /* not given: the usual one */
			gsiv = (const uint8_t[]){ 29, 30, 27, 26 }[i];
		}
		gic_specifier(&irqs, gsiv, flags & 1);
	}
	begin(w, "timer");
	prop_str(w, "compatible", "arm,armv8-timer");
	prop_cells(w, "interrupts", &irqs);
	end(w);
}

/* The console from the SPCR, if its UART is of a kind pieboot and the kernel know. */
static struct acpi_uart
spcr_uart(const struct acpi_machine *m)
{
	struct acpi_uart u = { 0 };
	uint32_t len;
	const uint8_t *t = acpi_table(m, "SPCR", &len);
	if (!t || len < 80 || t[40] != 0) {     /* a memory address */
		return u;
	}
	uint8_t type = t[36], bits = t[41], access = t[43];
	if (type == 0x03 || type == 0x0d || type == 0x0e) {
		u.pl011 = true;
	} else if (type != 0x00 && type != 0x01 && type != 0x12) {
		return u;
	}
	u.base = le64(t + 44);
	u.width = access == 3 ? 4 : access == 2 ? 2 : 1;
	u.shift = type == 0x12 && bits == 32 ? 2 : 0;
	return u;
}

static void
write_uart(struct writer *w, const struct acpi_uart *u)
{
	begin_at(w, "serial", u->base);
	if (u->pl011) {
		static const char compatible[] = "arm,pl011\0arm,primecell";
		prop(w, "compatible", compatible, sizeof(compatible));
	} else {
		prop_str(w, "compatible", "ns16550a");
		prop_u32(w, "reg-shift", u->shift);
		prop_u32(w, "reg-io-width", u->width);
	}
	prop_reg(w, u->base, 0x1000);
	end(w);
}

/* A PL061 whose pins raise events, from the DSDT. */
struct buttons {
	uint32_t base, gsiv;
	bool edge;                      /* the PL061's own interrupt */
	uint8_t pins;                   /* a bit each */
	uint8_t level, low, both;       /* how a pin tells, a bit each */
};

/* AML's Name (NAME, Buffer () {...}) within p's n bytes: the buffer's bytes. */
static const uint8_t *
aml_buffer(const uint8_t *p, uint32_t n, const char *name, uint32_t *size)
{
	for (uint32_t i = 0; i + 12 <= n; i++) {
		if (p[i] != 0x08 || memcmp(p + i + 1, name, 4) != 0 || p[i + 5] != 0x11) {
			continue;
		}
		/* PkgLength: bits 7-6 of its first byte count the bytes after it. */
		uint32_t at = i + 6, more = p[at] >> 6, length = more ? p[at] & 0xf : p[at] & 0x3f, data = at + 1 + more;
		if (data + 5 > n) {
			return NULL;
		}
		for (uint32_t k = 0; k < more; k++) {
			length |= (uint32_t)p[at + 1 + k] << (4 + 8 * k);
		}
		/* The buffer's size, a byte, word or double word, then its bytes. */
		switch (p[data]) {
		case 0x0a: data += 2; break;
		case 0x0b: data += 3; break;
		case 0x0c: data += 5; break;
		default: return NULL;
		}
		if (length > n - at || at + length <= data) {
			return NULL;
		}
		*size = at + length - data;
		return p + data;
	}
	return NULL;
}

/* The next resource descriptor of n bytes at p, or 0 at the end. */
static uint32_t
resource_size(const uint8_t *p, uint32_t n)
{
	uint32_t size = n == 0 ? 0 : p[0] & 0x80 ? (n < 3 ? 0 : 3u + le16(p + 1)) : 1u + (p[0] & 7);
	return n == 0 || (p[0] & 0xf8) == 0x78 || size > n ? 0 : size;
}

#define TPM_CONTROL_SIZE  0x30          /* the CRB's control area */
#define TPM_SIZE_MAX      0x100000

static bool
find_buttons(const struct acpi_machine *m, const uint8_t *fadt, uint32_t fadt_len, struct buttons *b)
{
	static const uint8_t hid[] = "\x08_HID\x0d" "ARMH0061";
	uint32_t len, n, size;
	uint64_t pa = fadt_len >= 148 ? le64(fadt + 140) : 0;
	const uint8_t *t = map_table(m, pa ? pa : le32(fadt + 40), &len), *r;
	if (!t || memcmp(t, "DSDT", 4) != 0) {
		return false;
	}
	for (uint32_t i = SDT_HEADER; i + sizeof(hid) <= len; i++) {
		if (memcmp(t + i, hid, sizeof(hid)) != 0) {
			continue;
		}
		/* Its other names are before the next device. */
		uint32_t end = i;
		while (end + 1 < len && !(t[end] == 0x5b && t[end + 1] == 0x82)) {
			end++;
		}
		memset(b, 0, sizeof(*b));
		if ((r = aml_buffer(t + i, end - i, "_CRS", &n)) != NULL) {
			for (; (size = resource_size(r, n)) != 0; r += size, n -= size) {
				if (r[0] == 0x86 && size >= 12) {
					b->base = le32(r + 4);
				} else if (r[0] == 0x89 && size >= 9 && r[4] >= 1) {
					b->edge = r[3] & 2;
					b->gsiv = le32(r + 5);
				}
			}
		}
		if ((r = aml_buffer(t + i, end - i, "_AEI", &n)) != NULL) {
			for (; (size = resource_size(r, n)) != 0; r += size, n -= size) {
				if (r[0] != 0x8c || size < 25 || r[4] != 0 || le16(r + 14) + 2u > size) {
					continue;       /* not a GPIO interrupt */
				}
				uint16_t pin = le16(r + le16(r + 14));
				uint8_t bit = (uint8_t)(1u << (pin & 7)), polarity = r[7] >> 1 & 3;
				if (pin < 8) {
					b->pins |= bit;
					b->level |= r[7] & 1 ? 0 : bit;
					b->low |= polarity == 1 ? bit : 0;
					b->both |= polarity == 2 ? bit : 0;
				}
			}
		}
		if (b->base && b->gsiv >= 32 && b->pins) {
			return true;
		}
	}
	return false;
}

/* The memory of the TPM (MSFT0101) in a table of bytecode, the piece with address in it if that is not 0. */
static bool
tpm_memory(const uint8_t *t, uint32_t len, uint64_t address, struct acpi_range *found)
{
	static const uint8_t hid[] = "\x08_HID\x0d" "MSFT0101";
	for (uint32_t i = SDT_HEADER; i + sizeof(hid) <= len; i++) {
		if (memcmp(t + i, hid, sizeof(hid)) != 0) {
			continue;
		}
		uint32_t end = i, n, size;
		while (end + 1 < len && !(t[end] == 0x5b && t[end + 1] == 0x82)) {
			end++;
		}
		const uint8_t *r = aml_buffer(t + i, end - i, "_CRS", &n);
		for (; r && (size = resource_size(r, n)) != 0; r += size, n -= size) {
			struct acpi_range one = { 0 };
			if (r[0] == 0x86 && size >= 12) {               /* Memory32Fixed */
				one = (struct acpi_range){ le32(r + 4), le32(r + 8) };
			} else if (r[0] == 0x87 && size >= 26 && r[3] == 0) {   /* DWordMemory */
				one = (struct acpi_range){ le32(r + 10), le32(r + 22) };
			} else if (r[0] == 0x8a && size >= 46 && r[3] == 0) {   /* QWordMemory */
				one = (struct acpi_range){ le64(r + 14), le64(r + 38) };
			}
			if (one.base && one.size && one.size <= TPM_SIZE_MAX &&
			    (!address || (address >= one.base && address - one.base < one.size))) {
				*found = one;
				return true;
			}
		}
	}
	return false;
}

bool
acpi_tpm(const struct acpi_machine *m, struct acpi_tpm *tpm)
{
	uint32_t len, n;
	const uint8_t *t = acpi_table(m, "TPM2", &len);
	memset(tpm, 0, sizeof(*tpm));
	if (!t || len < 52) {
		return false;
	}
	tpm->control = le64(t + 40);
	tpm->method = le32(t + 48);
	const uint8_t *fadt = acpi_table(m, "FACP", &n), *dsdt = NULL;
	if (fadt && n >= 44) {
		uint64_t pa = n >= 148 ? le64(fadt + 140) : 0;
		dsdt = map_table(m, pa ? pa : le32(fadt + 40), &n);
	}
	struct acpi_range r = { 0 };
	bool named = dsdt && !memcmp(dsdt, "DSDT", 4) && tpm_memory(dsdt, n, tpm->control, &r);
	if (tpm->method == ACPI_TPM_CRB) {
		if (!tpm->control || (tpm->control & 7) || tpm->control >> 52) {
			return true;
		}
		if (!named) {
			/* The page that it is in, as the specification lays the registers out. */
			r = (struct acpi_range){ tpm->control & ~0xfffULL, 0x1000 };
		}
		if (tpm->control - r.base + TPM_CONTROL_SIZE > r.size) {
			return true;
		}
	} else if (tpm->method == ACPI_TPM_MMIO) {
		if (!named) {
			r = (struct acpi_range){ tpm->control, tpm->control ? 0x5000 : 0 };
		}
		if (!r.base || (r.base & 0xfff) || r.base >> 52 || r.size < 0x1000) {
			return true;
		}
	} else {
		return true;
	}
	tpm->base = r.base;
	tpm->size = r.size;
	return true;
}

static void
write_tpm(struct writer *w, const struct acpi_tpm *tpm)
{
	begin_at(w, "tpm", tpm->base);
	prop_str(w, "compatible", tpm->method == ACPI_TPM_CRB ? "tcg,tpm-crb" : "tcg,tpm-tis-mmio");
	prop_reg(w, tpm->base, tpm->size);
	if (tpm->method == ACPI_TPM_CRB) {
		prop_u32(w, "pie,control-offset", (uint32_t)(tpm->control - tpm->base));
	}
	end(w);
}

static void
write_buttons(struct writer *w, const struct buttons *b)
{
	static const char compatible[] = "arm,pl061\0arm,primecell";
	struct cells irq = { .n = 0 }, pins = { .n = 0 };
	gic_specifier(&irq, b->gsiv, b->edge);
	cell(&pins, b->pins);
	cell(&pins, b->level);
	cell(&pins, b->low);
	cell(&pins, b->both);
	begin_at(w, "gpio", b->base);
	prop(w, "compatible", compatible, sizeof(compatible));
	prop_reg(w, b->base, 0x1000);
	prop_cells(w, "interrupts", &irq);
	/* Masks: the pins, then those that tell by level, by low or falling, by both edges. */
	prop_cells(w, "pie,power-button", &pins);
	end(w);
}

static void
write_gic(struct writer *w, const struct gic *g)
{
	struct cells reg = { .n = 0 };
	cell64(&reg, g->dist);
	cell64(&reg, GICD_SIZE);
	for (unsigned i = 0; i < g->nredist; i++) {
		cell64(&reg, g->redist[i].base);
		cell64(&reg, g->redist[i].size);
	}
	begin_at(w, "interrupt-controller", g->dist);
	prop_str(w, "compatible", "arm,gic-v3");
	prop_u32(w, "#interrupt-cells", 3);
	prop_u32(w, "#address-cells", 2);
	prop_u32(w, "#size-cells", 2);
	prop_u32(w, "#redistributor-regions", g->nredist);
	prop(w, "ranges", "", 0);
	prop(w, "interrupt-controller", "", 0);
	prop_cells(w, "reg", &reg);
	prop_u32(w, "phandle", PHANDLE_GIC);
	for (unsigned i = 0; i < g->nits; i++) {
		begin_at(w, "msi-controller", g->its[i].base);
		prop_str(w, "compatible", "arm,gic-v3-its");
		prop(w, "msi-controller", "", 0);
		prop_u32(w, "#msi-cells", 1);
		prop_reg(w, g->its[i].base, ITS_SIZE);
		prop_u32(w, "phandle", PHANDLE_ITS + i);
		end(w);
	}
	end(w);
}

/*
 * The IORT's ways from a PCI function to the ITS: the function's number on
 * its segment to a device ID, through an SMMU's stream ID if there is one.
 */
#define IORT_ITS     0
#define IORT_ROOT    2
#define IORT_SMMU    3
#define IORT_SMMU3   4
#define IORT_SINGLE  1u

/* The IORT node at off; NULL if it is not all in the table. */
static const uint8_t *
iort_node(const uint8_t *t, uint32_t len, uint32_t off)
{
	if (off < SDT_HEADER || off > len || len - off < 16) {
		return NULL;
	}
	const uint8_t *n = t + off;
	uint32_t size = le16(n + 1), maps = le32(n + 8), at = le32(n + 12);
	if (size < 16 || size > len - off || (maps && (at > size || maps > (size - at) / 20))) {
		return NULL;
	}
	return n;
}

/* The msi-map: { first, ITS, device ID, count } each. */
struct msi_map {
	struct {
		uint32_t first, its, id, count;
	} e[MAX_MSI_MAP];
	unsigned n, dropped, elsewhere;
};

static void
add_msi(struct msi_map *map, uint32_t first, uint32_t its, uint32_t id, uint32_t count)
{
	for (unsigned i = 0; i < map->n; i++) {
		if (map->e[i].its == its && map->e[i].first + map->e[i].count == first && map->e[i].id + map->e[i].count == id) {
			map->e[i].count += count;       /* it goes on where another ends */
			return;
		}
	}
	if (map->n == MAX_MSI_MAP) {
		map->dropped++;
		return;
	}
	map->e[map->n].first = first;
	map->e[map->n].its = its;
	map->e[map->n].id = id;
	map->e[map->n++].count = count;
}

/* Which ITS of the GIC a group node of the IORT means: the first of its list that is there. */
static bool
iort_its(const uint8_t *node, const struct gic *g, uint32_t *phandle)
{
	uint32_t n = (uint32_t)(le16(node + 1) - 20) / 4;
	n = MIN(n, le32(node + 16));
	for (uint32_t i = 0; i < n; i++) {
		for (unsigned k = 0; k < g->nits; k++) {
			if (g->its[k].id == le32(node + 20 + 4 * i)) {
				*phandle = PHANDLE_ITS + k;
				return true;
			}
		}
	}
	return false;
}

/* Adds to map for the IDs in to in + count - 1 that leave node n. */
static void
iort_follow(const uint8_t *t, uint32_t len, const uint8_t *n, uint64_t rid, uint64_t in, uint64_t count,
    const struct gic *g, struct msi_map *map, unsigned depth)
{
	for (uint32_t i = 0; i < le32(n + 8) && map->dropped + map->elsewhere < 10000; i++) {
		const uint8_t *e = n + le32(n + 12) + 20 * i;
		uint64_t from = le32(e), to = from + le32(e + 4) + 1, out = le32(e + 8);    /* one less is given */
		const uint8_t *next = iort_node(t, len, le32(e + 12));
		uint64_t lo = MAX(from, in), hi = MIN(to, in + count);
		if ((le32(e + 16) & IORT_SINGLE) || lo >= hi || !next) {
			continue;
		}
		uint64_t first = rid + (lo - in), id = out + (lo - from);
		uint32_t its;
		if (next[0] == IORT_ITS && le16(next + 1) >= 24) {
			if (iort_its(next, g, &its)) {
				add_msi(map, (uint32_t)first, its, (uint32_t)id, (uint32_t)(hi - lo));
			} else {
				map->elsewhere++;
			}
		} else if ((next[0] == IORT_SMMU || next[0] == IORT_SMMU3) && depth < 2) {
			iort_follow(t, len, next, first, id, hi - lo, g, map, depth + 1);
		}
	}
}

/* The msi-map of a segment; false if no table tells, and the numbers are the device IDs. */
static bool
iort_msi_map(const struct acpi_machine *m, const struct gic *g, uint16_t segment, struct msi_map *map)
{
	uint32_t len;
	const uint8_t *t = acpi_table(m, "IORT", &len), *n;
	if (!t || len < 48) {
		return false;
	}
	bool found = false;
	uint32_t off = le32(t + 40);
	for (uint32_t i = 0; i < le32(t + 36) && (n = iort_node(t, len, off)); i++, off += le16(n + 1)) {
		if (n[0] == IORT_ROOT && le16(n + 1) >= 32 && le32(n + 28) == segment) {
			found = true;
			iort_follow(t, len, n, 0, 0, 0x10000, g, map, 0);
		}
	}
	return found;
}

static void
write_pci(struct writer *w, const struct acpi_machine *m, const struct gic *g, const struct acpi_pci *h)
{
	struct cells ranges = { .n = 0 }, buses = { .n = 0 };
	static struct msi_map map;
	unsigned roots = 0;
	for (unsigned i = 0; i < m->nroots; i++) {
		roots += m->roots[i].segment == h->segment;
	}
	for (unsigned i = 0; i < m->nwindows && i < ACPI_MAX_WINDOWS; i++) {
		const struct acpi_window *win = &m->windows[i];
		if (win->segment != h->segment || !win->size ||
		    (roots > 1 && (win->bus < h->first_bus || win->bus > h->last_bus))) {
			continue;
		}
		bool above4g = win->pci + win->size > 0x100000000ULL;
		cell(&ranges, (above4g ? 0x03000000u : 0x02000000u) | (win->prefetchable ? 0x40000000u : 0));
		cell64(&ranges, win->pci);
		cell64(&ranges, win->cpu);
		cell64(&ranges, win->size);
	}
	cell(&buses, h->first_bus);
	cell(&buses, h->last_bus);
	begin_at(w, "pcie", h->ecam);
	prop_str(w, "compatible", "pci-host-ecam-generic");
	prop_str(w, "device_type", "pci");
	prop_u32(w, "#address-cells", 3);
	prop_u32(w, "#size-cells", 2);
	prop_reg(w, h->ecam, ((uint64_t)h->last_bus - h->first_bus + 1) << 20);
	prop_cells(w, "bus-range", &buses);
	prop_u32(w, "linux,pci-domain", h->segment);
	prop_cells(w, "ranges", &ranges);
	/* The firmware has set the BARs, and other tables may name them: keep them. */
	prop_u32(w, "linux,pci-probe-only", 1);
	prop(w, "dma-coherent", "", 0);
	map.n = map.dropped = map.elsewhere = 0;
	if (g->nits && iort_msi_map(m, g, h->segment, &map)) {
		put32(w, 3);
		put32(w, 16 * map.n);
		put32(w, string_offset(w, "msi-map"));
		for (unsigned i = 0; i < map.n; i++) {
			put32(w, map.e[i].first);
			put32(w, map.e[i].its);
			put32(w, map.e[i].id);
			put32(w, map.e[i].count);
		}
		if (!map.n) {
			note(m, "PCI segment %u: the IORT names no ITS for it%s; its devices have no message interrupts",
			    h->segment, map.elsewhere ? " that the MADT has" : "");
		}
		if (map.dropped) {
			note(m, "PCI segment %u: %u of its message interrupt ranges are left out", h->segment, map.dropped);
		}
	} else if (g->nits) {
		prop_u32(w, "msi-parent", PHANDLE_ITS);
	}
	end(w);
}

/* An OEM name field: up to n characters, without the spaces and NULs at its end. */
static void
oem_name(char *out, const uint8_t *p, unsigned n)
{
	while (n && (p[n - 1] == ' ' || p[n - 1] == 0)) {
		n--;
	}
	for (unsigned i = 0; i < n; i++) {
		out[i] = p[i] >= 0x20 && p[i] <= 0x7e ? (char)p[i] : '-';
	}
	out[n] = 0;
}

size_t
acpi_to_fdt(const struct acpi_machine *m, void *buf, size_t size, const char **error)
{
	static struct writer w;
	static struct gic g;
	uint32_t madt_len, fadt_len, gtdt_len = 0;
	memset(&w, 0, sizeof(w));
	memset(&g, 0, sizeof(g));
	*error = NULL;

	const uint8_t *madt = acpi_table(m, "APIC", &madt_len);
	const uint8_t *fadt = acpi_table(m, "FACP", &fadt_len);
	const uint8_t *gtdt = acpi_table(m, "GTDT", &gtdt_len);
	if (!madt || !fadt) {
		*error = "no ACPI MADT or FADT";
		return 0;
	}
	scan_redist(madt, madt_len, &g);
	if (!g.dist || g.version == 1 || g.version == 2 || !g.nredist) {
		*error = "no GICv3 in the ACPI MADT";
		return 0;
	}
	if (g.too_many) {
		*error = "too many GIC redistributor ranges";
		return 0;
	}
	if (!g.ncpus) {
		*error = "no CPUs in the ACPI MADT";
		return 0;
	}
	/* ARM_BOOT_ARCH: bit 0 PSCI, bit 1 by HVC. */
	uint16_t arm_boot = fadt_len >= 131 ? le16(fadt + 129) : 0;
	if (!(arm_boot & 1)) {
		*error = "no PSCI in the ACPI FADT";
		return 0;
	}
	if (!m->nram) {
		*error = "no RAM";
		return 0;
	}

	w.buf = buf;
	w.size = size;
	w.at = FDT_HEADER + FDT_RESERVE;
	if (size < w.at) {
		*error = "no room for the device tree";
		return 0;
	}
	memset(buf, 0, w.at);

	begin(&w, "");
	prop_u32(&w, "#address-cells", 2);
	prop_u32(&w, "#size-cells", 2);
	prop_u32(&w, "interrupt-parent", PHANDLE_GIC);
	char vendor[8], table[12], model[160];
	const char *names[2] = { m->vendor, m->product };
	oem_name(vendor, fadt + 10, 6);
	oem_name(table, fadt + 16, 8);
	if (!names[0] || !*names[0] || !names[1] || !*names[1]) {
		names[0] = vendor;
		names[1] = table;
	}
	/* What the kernel for such machines matches, and what it is. */
	prop_str(&w, "compatible", "pie,sbsa");
	snprintf(model, sizeof(model), "%s %s", names[0], names[1]);
	prop_str(&w, "model", model);
	prop_str(&w, "pie,firmware-vendor", names[0]);
	prop_str(&w, "pie,firmware-product", names[1]);
	if (m->asset && *m->asset) {
		prop_str(&w, "pie,firmware-asset", m->asset);
	}
	if (g.more_its) {
		note(m, "%u interrupt translators beyond the first %u are left out", g.more_its, MAX_ITS);
	}

	struct acpi_uart uart = m->uart.base ? m->uart : spcr_uart(m);
	begin(&w, "chosen");
	if (uart.base) {
		char path[48];
		snprintf(path, sizeof(path), "/serial@%lx", (unsigned long)uart.base);
		prop_str(&w, "stdout-path", path);
	}
	if (m->bootargs) {
		prop_str(&w, "bootargs", m->bootargs);
	}
	if (m->initrd_end > m->initrd_start) {
		struct cells c = { .n = 0 };
		cell64(&c, m->initrd_start);
		prop_cells(&w, "linux,initrd-start", &c);
		c.n = 0;
		cell64(&c, m->initrd_end);
		prop_cells(&w, "linux,initrd-end", &c);
	}
	if (m->seed_size) {
		prop(&w, "rng-seed", m->seed, m->seed_size);
	}
	if (m->disk.known) {
		struct cells c = { .n = 0 };
		cell(&c, m->disk.segment);
		cell(&c, (uint32_t)m->disk.bus << 16 | (uint32_t)m->disk.device << 8 | m->disk.function);
		cell(&c, m->disk.nsid);
		prop_cells(&w, "pieboot,start-disk", &c);
	}
	end(&w);

	for (unsigned i = 0; i < m->nram; i++) {
		begin_at(&w, "memory", m->ram[i].base);
		prop_str(&w, "device_type", "memory");
		prop_reg(&w, m->ram[i].base, m->ram[i].size);
		end(&w);
	}

	begin(&w, "cpus");
	prop_u32(&w, "#address-cells", 2);
	prop_u32(&w, "#size-cells", 0);
	each_madt(madt, madt_len, write_cpu, &w);
	end(&w);

	static const char psci[] = "arm,psci-1.0\0arm,psci-0.2";
	begin(&w, "psci");
	prop(&w, "compatible", psci, sizeof(psci));
	prop_str(&w, "method", arm_boot & 2 ? "hvc" : "smc");
	end(&w);

	write_timer(&w, gtdt, gtdt ? gtdt_len : 0);
	if (g.pmu >= 16) {
		struct cells c = { .n = 0 };
		gic_specifier(&c, g.pmu, g.pmu_edge);
		begin(&w, "pmu");
		prop_str(&w, "compatible", "arm,armv8-pmuv3");
		prop_cells(&w, "interrupts", &c);
		end(&w);
	}
	write_gic(&w, &g);
	if (uart.base) {
		write_uart(&w, &uart);
	}
	struct buttons buttons;
	if (find_buttons(m, fadt, fadt_len, &buttons)) {
		write_buttons(&w, &buttons);
	}
	struct acpi_tpm tpm;
	if (acpi_tpm(m, &tpm) && tpm.base) {
		write_tpm(&w, &tpm);
	}
	struct acpi_pci hosts[ACPI_MAX_PCI];
	unsigned nhosts = acpi_pci_hosts(m, hosts, ACPI_MAX_PCI);
	for (unsigned i = 0; i < nhosts; i++) {
		write_pci(&w, m, &g, &hosts[i]);
	}
	end(&w);
	put32(&w, 9);

	uint32_t struct_end = (uint32_t)w.at;
	put_bytes(&w, w.strings, w.nstrings);
	if (w.full) {
		*error = "no room for the device tree";
		return 0;
	}
	uint32_t total = (uint32_t)w.at;
	const uint32_t header[10] = {
		0xd00dfeed, total, FDT_HEADER + FDT_RESERVE, struct_end, FDT_HEADER, 17, 16, 0,
		(uint32_t)w.nstrings, struct_end - FDT_HEADER - FDT_RESERVE,
	};
	w.at = 0;
	for (unsigned i = 0; i < 10; i++) {
		put32(&w, header[i]);
	}
	return total;
}
