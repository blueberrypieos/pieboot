/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * Starting as a UEFI program (start.S has the PE header), on servers and on
 * boards whose firmware starts \EFI\BOOT\BOOTAA64.EFI. UEFI loads a program
 * anywhere in RAM, with the MMU on. This makes what the rest of pieboot
 * expects of its firmware: reads the bundle and the boot-args, finds or makes
 * a device tree, leaves the firmware's boot services, copies pieboot low into
 * RAM, and starts it there as a Linux loader would, with the MMU off and
 * x0 = the device tree.
 *
 * From the FAT partition it was started from:
 *
 *   \xnu.bundle    the kernels (mkbundle.py). \xnu.bundle.old, if that is
 *                  missing or damaged.
 *   \cmdline.txt   boot-args, one line; may be left out
 *   \dtbs\*.dtb    device trees of boards, for all that the card may be in
 *
 * The device tree, the first of these that there is:
 *
 *   1. the file in \dtbs that fits the firmware's own device tree best, or
 *      the names in SMBIOS (fdtedit.h says when one fits);
 *   2. the firmware's own;
 *   3. one made from the ACPI tables (acpi.c);
 *   4. the file in \dtbs that pieboot.dtb=NAME in cmdline.txt names, for
 *      firmware that says nothing about its board.
 *
 * RAM is the device tree's, or, if it does not say, the firmware's list.
 *
 * A trial start, to try a kernel without risking the one that works:
 *
 *   \trial\armed        asks for one trial start. It is deleted first, so
 *                       the next start, after a reset too, is a normal one.
 *   \trial\xnu.bundle, \trial\cmdline.txt, \trial\board.dtb
 *                       each used in place of the normal one, if there.
 *
 * If armed can't be deleted, or a file in \trial is bad, the normal files
 * start. A trial that pieboot cannot start restarts the machine; once the
 * firmware is left, that takes PSCI. One that hangs needs a reset by hand.
 */
#include "acpi.h"
#include "bundle.h"
#include "devpath.h"
#include "efi.h"
#include "fdtedit.h"
#include "lib.h"
#include "macho.h"
#include "smbios.h"

extern uint8_t __image_start[] __attribute__((visibility("hidden")));
extern uint8_t __image_file_end[] __attribute__((visibility("hidden")));
extern uint8_t __image_end[] __attribute__((visibility("hidden")));

/* start.S: MMU and caches off, then to pieboot's entry in the copy at image. */
__attribute__((noreturn)) void efi_leave(void *fdt, uint64_t image);

/* update-boot knows pieboot's file by this, whatever its version. */
__attribute__((used)) static const char marker[] = "PIEBOOT-UEFI-LOADER";

#define PAGE             4096ULL
#define COPY_ALIGN       0x10000ULL
#define SZ_2M            0x200000ULL
#define FDT_ROOM         0x40000ULL     /* for a tree made from ACPI tables */
#define CMDLINE_MAX      4096
#define DTB_MAX          (4ULL << 20)
#define BUNDLE_MAX       (1ULL << 30)
#define READ_CHUNK       (8ULL << 20)
#define MAX_DTBS         64
#define NAME_MAX         128
#define KERNEL_RAM_MAX   5              /* the kernel takes four gaps (main.c) */
#define FIRST_RAM_MIN    (256ULL << 20)
#define CLEAN_MAX        (2ULL << 30)
#define PAUSE_FAIL       15000000
#define PAUSE_WARN       3000000

_Static_assert(KERNEL_RAM_MAX <= 8, "main.c's MAX_RAM_RANGES");

static struct efi_system_table *st;
static struct efi_boot_services *bs;

/* --- messages ------------------------------------------------------------------- */

static void
say(const char *s)
{
	efi_char line[128];
	unsigned n = 0;
	while (st->con_out && *s) {
		if (*s == '\n') {
			line[n++] = '\r';
		}
		line[n++] = (uint8_t)*s++;
		if (n > 120 || !*s) {
			line[n] = 0;
			st->con_out->output_string(st->con_out, line);
			n = 0;
		}
	}
}

__attribute__((format(printf, 1, 2))) static void
sayf(const char *fmt, ...)
{
	char buf[384];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	say(buf);
}

static void
say_note(const char *line)
{
	sayf("pieboot: %s\n", line);
}

__attribute__((noreturn)) static void
reset(void)
{
	st->runtime->reset_system(EFI_RESET_COLD, EFI_LOAD_ERROR, 0, NULL);
	for (;;) {
		__asm__ volatile ("wfe");
	}
}

/* The message stays up for a while, then the firmware goes on. After a trial start again: that is a normal one. */
__attribute__((format(printf, 1, 2))) static efi_status
fail(const char *fmt, ...)
{
	char buf[384];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	sayf("pieboot: %s\n", buf);
	bs->stall(PAUSE_FAIL);
	if (trial_start) {
		reset();
	}
	return EFI_LOAD_ERROR;
}

/* --- files ------------------------------------------------------------------------ */

struct file {
	uint8_t *data;
	size_t size, pages;
};

static uint64_t
alloc(uint64_t bytes)
{
	uint64_t pa = 0;
	return bs->allocate_pages(EFI_ALLOCATE_ANY, EFI_LOADER_DATA, ALIGN_UP(bytes, PAGE) / PAGE, &pa) ? 0 : pa;
}

static void
drop(struct file *f)
{
	if (f->data) {
		bs->free_pages((uint64_t)(uintptr_t)f->data, f->pages);
	}
	*f = (struct file){ 0 };
}

/* Reads a file whole into pages of its own, with a NUL after it. EFI_SUCCESS, or why not; out is empty then. */
static efi_status
read_file(struct efi_file *dir, const efi_char *name, uint64_t max, struct file *out)
{
	static const struct efi_guid guid = EFI_FILE_INFO_GUID;
	static uint64_t buf[128];
	struct efi_file_info *info = (struct efi_file_info *)buf;
	struct efi_file *f;
	size_t n = sizeof(buf);

	*out = (struct file){ 0 };
	efi_status s = dir->open(dir, &f, name, EFI_FILE_READ, 0);
	if (s) {
		return s;
	}
	s = f->get_info(f, &guid, &n, info);
	if (!s && ((info->attribute & EFI_FILE_DIRECTORY) || info->file_size > max)) {
		s = EFI_LOAD_ERROR;
	}
	uint64_t size = s ? 0 : info->file_size, at = s ? 0 : alloc(size + 1);
	if (!s && !at) {
		s = EFI_LOAD_ERROR;
	}
	if (!s) {
		*out = (struct file){ (uint8_t *)(uintptr_t)at, size, ALIGN_UP(size + 1, PAGE) / PAGE };
	}
	for (uint64_t done = 0; !s && done < size; done += n) {
		n = MIN(size - done, READ_CHUNK);
		s = f->read(f, &n, out->data + done);
		if (!s && !n) {
			s = EFI_LOAD_ERROR;
		}
	}
	if (s) {
		drop(out);
	} else {
		out->data[size] = 0;
	}
	f->close(f);
	return s;
}

static bool
exists(struct efi_file *root, const efi_char *name)
{
	struct efi_file *f;
	if (root->open(root, &f, name, EFI_FILE_READ, 0)) {
		return false;
	}
	f->close(f);
	return true;
}

/* The root of the volume with the bundle: the one pieboot came from, else any. */
static struct efi_file *
find_root(efi_handle self, efi_handle *volume)
{
	static const struct efi_guid image_guid = EFI_LOADED_IMAGE_GUID, fs_guid = EFI_SIMPLE_FS_GUID;
	struct efi_loaded_image *image = NULL;
	efi_handle *handles = NULL;
	size_t n = 0;

	if (bs->handle_protocol(self, &image_guid, (void **)&image)) {
		image = NULL;
	}
	if (bs->locate_handle_buffer(EFI_BY_PROTOCOL, &fs_guid, NULL, &n, &handles)) {
		n = 0;
	}
	for (size_t i = 0; i <= n; i++) {
		efi_handle h = i ? handles[i - 1] : image ? image->device : NULL;
		struct efi_simple_fs *fs;
		struct efi_file *root;
		if (!h || bs->handle_protocol(h, &fs_guid, (void **)&fs) || fs->open_volume(fs, &root)) {
			continue;
		}
		if (exists(root, u"\\xnu.bundle") || exists(root, u"\\xnu.bundle.old")) {
			*volume = h;
			return root;
		}
		root->close(root);
	}
	return NULL;
}

/* --- the bundle and the boot-args --------------------------------------------------- */

/* NULL, or what is wrong with the bundle. */
static const char *
read_bundle(struct efi_file *root, const efi_char *name, struct file *out)
{
	static struct payload pl;
	static void *head;
	if (!head) {
		head = balloc(MACHO_HEAD);
	}
	if (read_file(root, name, BUNDLE_MAX, out)) {
		return "it cannot be read";
	}
	const char *why = bundle_open(out->data, out->size, &pl);
	if (!why) {
		why = bundle_check(&pl);
	}
	if (!why) {
		why = macho_check(&pl, head);
	}
	if (why) {
		drop(out);
	}
	return why;
}

/*
 * Whether this start is a trial. Only if armed is gone for sure: a trial
 * that hangs must not come back.
 */
static bool
take_trial(struct efi_file *root)
{
	struct efi_file *f;

	if (!exists(root, u"\\trial\\armed")) {
		return false;
	}
	efi_status s = root->open(root, &f, u"\\trial\\armed", EFI_FILE_READ | EFI_FILE_WRITE, 0);
	if (!s) {
		s = f->delete(f);
	}
	if (s || exists(root, u"\\trial\\armed")) {
		say("pieboot: \\trial\\armed can't be deleted; not a trial\n");
		bs->stall(PAUSE_WARN);
		return false;
	}
	return true;
}

/* The trial's files: none of them, if one is bad. */
static void
read_trial(struct efi_file *root, struct file *bundle, struct file *args, struct file *tree)
{
	const char *why = NULL;
	efi_status s;

	if (exists(root, u"\\trial\\xnu.bundle") && (why = read_bundle(root, u"\\trial\\xnu.bundle", bundle))) {
		sayf("pieboot: \\trial\\xnu.bundle: %s\n", why);
	}
	if (!why && (s = read_file(root, u"\\trial\\cmdline.txt", CMDLINE_MAX - 1, args)) && s != EFI_NOT_FOUND) {
		why = "\\trial\\cmdline.txt cannot be read";
	}
	if (!why && (s = read_file(root, u"\\trial\\board.dtb", DTB_MAX, tree)) && s != EFI_NOT_FOUND) {
		why = "\\trial\\board.dtb cannot be read";
	}
	if (!why && tree->data && !fdt_total_size(tree->data, tree->size)) {
		why = "\\trial\\board.dtb is not a device tree, or is damaged";
	}
	if (!why && !bundle->data && !args->data && !tree->data) {
		why = "\\trial has no files";
	}
	if (why) {
		sayf("pieboot: not a trial: %s; the normal files start\n", why);
		drop(bundle);
		drop(args);
		drop(tree);
		bs->stall(PAUSE_WARN);
		return;
	}
	trial_start = true;
	say("pieboot: a trial start; the next one is normal again\n");
}

/* --- names and tables -------------------------------------------------------------- */

static const void *
config_table(const struct efi_guid *guid)
{
	for (size_t i = 0; i < st->ntables; i++) {
		if (!memcmp(&st->tables[i].guid, guid, sizeof(*guid))) {
			return st->tables[i].table;
		}
	}
	return NULL;
}

static char vendor[NAME_MAX], product[NAME_MAX], asset[NAME_MAX];

static void
read_smbios(void)
{
	static const struct efi_guid v3 = EFI_SMBIOS3_GUID, v2 = EFI_SMBIOS_GUID;
	const uint8_t *entry = config_table(&v3);
	uint64_t at;
	uint32_t size;
	if (!entry || !smbios_table(entry, &at, &size)) {
		entry = config_table(&v2);
		if (!entry || !smbios_table(entry, &at, &size)) {
			return;
		}
	}
	const uint8_t *t = (const uint8_t *)(uintptr_t)at;
	smbios_string(t, size, SMBIOS_SYSTEM, SMBIOS_SYSTEM_VENDOR, vendor, sizeof(vendor));
	smbios_string(t, size, SMBIOS_SYSTEM, SMBIOS_SYSTEM_PRODUCT, product, sizeof(product));
	smbios_string(t, size, SMBIOS_BOARD, SMBIOS_BOARD_ASSET, asset, sizeof(asset));
}

/* --- device trees ------------------------------------------------------------------- */

static efi_char dtb_names[MAX_DTBS][NAME_MAX];
static unsigned ndtbs;

static bool
is_dtb(const efi_char *name)
{
	size_t n = 0;
	while (name[n]) {
		n++;
	}
	return n > 4 && n < NAME_MAX && name[0] != '.' && name[n - 4] == '.' && (name[n - 3] | 0x20) == 'd' &&
	       (name[n - 2] | 0x20) == 't' && (name[n - 1] | 0x20) == 'b';
}

/* \dtbs, and the names of its .dtb files in dtb_names. */
static struct efi_file *
open_dtbs(struct efi_file *root)
{
	static uint64_t buf[128];
	struct efi_file_info *info = (struct efi_file_info *)buf;
	struct efi_file *dir;
	unsigned more = 0;

	if (root->open(root, &dir, u"\\dtbs", EFI_FILE_READ, 0)) {
		return NULL;
	}
	for (;;) {
		size_t n = sizeof(buf);
		if (dir->read(dir, &n, info) || !n) {
			break;
		}
		if ((info->attribute & EFI_FILE_DIRECTORY) || !is_dtb(info->name)) {
			continue;
		}
		if (ndtbs == MAX_DTBS) {
			more++;
			continue;
		}
		for (size_t i = 0; (dtb_names[ndtbs][i] = info->name[i]); i++) {
		}
		ndtbs++;
	}
	if (more) {
		sayf("pieboot: \\dtbs has %u files more than the %u that pieboot looks at\n", more, MAX_DTBS);
	}
	return dir;
}

/* A file name for a message, or to compare. */
static const char *
plain(const efi_char *name)
{
	static char out[NAME_MAX];
	size_t i = 0;
	for (; name[i] && i < sizeof(out) - 1; i++) {
		out[i] = name[i] < 0x7f ? (char)name[i] : '?';
	}
	out[i] = 0;
	return out;
}

/* The file in \dtbs that fits the machine best, into out. */
static void
fitting_dtb(struct efi_file *dir, const struct machine_names *names, struct file *out)
{
	unsigned best = 0, equal = 0, which = 0;
	for (unsigned i = 0; dir && i < ndtbs; i++) {
		struct file f;
		if (read_file(dir, dtb_names[i], DTB_MAX, &f)) {
			sayf("pieboot: \\dtbs\\%s cannot be read\n", plain(dtb_names[i]));
			continue;
		}
		unsigned fits = 0;
		if (!fdt_total_size(f.data, f.size)) {
			sayf("pieboot: \\dtbs\\%s is not a device tree\n", plain(dtb_names[i]));
		} else {
			fits = fdt_fits(f.data, names);
		}
		if (fits > best) {
			drop(out);
			*out = f;
			best = fits;
			which = i;
			equal = 0;
			continue;
		}
		if (fits && fits == best) {
			equal++;
		}
		drop(&f);
	}
	if (equal) {
		sayf("pieboot: %u files in \\dtbs fit this machine as well as \\dtbs\\%s; none is used\n", equal,
		    plain(dtb_names[which]));
		drop(out);
	} else if (best) {
		sayf("pieboot: device tree \\dtbs\\%s\n", plain(dtb_names[which]));
	}
}

/* The file that pieboot.dtb=NAME in the boot-args names, into out. */
static void
named_dtb(struct efi_file *dir, const char *args, struct file *out)
{
	static const char key[] = "pieboot.dtb=";
	const size_t k = sizeof(key) - 1;
	for (const char *p = args; p && *p; p++) {
		if ((p != args && p[-1] != ' ') || strncmp(p, key, k)) {
			continue;
		}
		const char *want = p + k;
		size_t n = 0;
		while (want[n] && want[n] != ' ') {
			n++;
		}
		for (unsigned i = 0; dir && i < ndtbs; i++) {
			const char *name = plain(dtb_names[i]);
			if (strlen(name) == n && !strncmp(name, want, n) && !read_file(dir, dtb_names[i], DTB_MAX, out)) {
				if (fdt_total_size(out->data, out->size)) {
					sayf("pieboot: device tree \\dtbs\\%s, by pieboot.dtb\n", name);
					return;
				}
				drop(out);
			}
		}
		say("pieboot: \\dtbs has no device tree that pieboot.dtb names\n");
		return;
	}
}

/* The framebuffer that is on screen, if it can be written as memory. */
static void
framebuffer(struct fdt_boot *b)
{
	static const struct efi_guid guid = EFI_GOP_GUID;
	efi_handle *handles = NULL;
	size_t n = 0;

	if (bs->locate_handle_buffer(EFI_BY_PROTOCOL, &guid, NULL, &n, &handles)) {
		return;
	}
	for (size_t i = 0; i < n; i++) {
		struct efi_gop *gop;
		if (bs->handle_protocol(handles[i], &guid, (void **)&gop) || !gop->mode || !gop->mode->info ||
		    !gop->mode->fb_base || gop->mode->info->format != EFI_PIXEL_BGRX) {
			continue;
		}
		b->fb_base = gop->mode->fb_base;
		b->fb_width = gop->mode->info->width;
		b->fb_height = gop->mode->info->height;
		b->fb_stride = gop->mode->info->pixels_per_line * 4;
		return;
	}
}

/* --- PCI ---------------------------------------------------------------------------- */

#define PCI_ID_AMAZON_UART 0x82501d0fu

/*
 * The memory windows of the PCI host, which ACPI has only in the DSDT's
 * bytecode: the firmware's own driver lists them as address space
 * descriptors. A descriptor's addresses are the CPU's (UEFI 2.10, 14.2), the
 * translation what to add for the PCI ones.
 */
static void
pci_windows(struct acpi_machine *m, struct efi_pci_root *r)
{
	const uint8_t *d = NULL;
	if (r->configuration(r, (void **)&d) || !d) {
		return;
	}
	struct acpi_pci root = { .segment = (uint16_t)r->segment, .last_bus = 255 };
	for (const uint8_t *b = d; b[0] == 0x8a; b += 46) {
		uint64_t range[2];
		memcpy(range, b + 14, sizeof(range));
		if (b[3] == 2) {                /* bus numbers */
			root.first_bus = (uint8_t)range[0];
			root.last_bus = (uint8_t)range[1];
		}
	}
	if (m->nroots < ACPI_MAX_PCI) {
		m->roots[m->nroots++] = root;
	}
	for (; d[0] == 0x8a; d += 46) {
		struct { uint64_t min, max, offset, length; } a;
		memcpy(&a, d + 14, sizeof(a));
		if (d[3] != 0 || !a.length || m->nwindows == ACPI_MAX_WINDOWS) {
			continue;
		}
		m->windows[m->nwindows++] = (struct acpi_window){
			.cpu = a.min, .pci = a.min + a.offset, .size = a.length,
			.segment = root.segment, .bus = root.first_bus, .prefetchable = (d[5] & 6) == 6,
		};
	}
}

/*
 * Amazon EC2's serial port is a PCI function, and on some instances the SPCR
 * has a wrong address for it: it is where its BAR says. The firmware may
 * leave its memory off.
 */
static void
pci_uart(struct acpi_machine *m, struct efi_pci_root *r)
{
	for (uint64_t dev = 0; dev < 32 && !m->uart.base; dev++) {
		uint64_t at = dev << 16;
		uint32_t id = 0, command = 0, bar = 0, high = 0;
		if (r->pci_read(r, 2, at, 1, &id) || id != PCI_ID_AMAZON_UART ||
		    r->pci_read(r, 2, at | 0x04, 1, &command) || r->pci_read(r, 2, at | 0x10, 1, &bar)) {
			continue;
		}
		if ((bar & 1) || ((bar & 6) == 4 && r->pci_read(r, 2, at | 0x14, 1, &high))) {
			continue;
		}
		uint64_t pci = (uint64_t)high << 32 | (bar & ~0xfu);
		command = (command & 0xffff) | 2;
		if (!pci || r->pci_write(r, 2, at | 0x04, 1, &command)) {
			continue;
		}
		uint64_t cpu = pci;
		for (unsigned i = 0; i < m->nwindows; i++) {
			if (pci >= m->windows[i].pci && pci - m->windows[i].pci < m->windows[i].size) {
				cpu = m->windows[i].cpu + (pci - m->windows[i].pci);
			}
		}
		m->uart = (struct acpi_uart){ .base = cpu, .width = 1 };
	}
}

static void
pci_scan(struct acpi_machine *m)
{
	static const struct efi_guid guid = EFI_PCI_ROOT_BRIDGE_IO_GUID;
	efi_handle *handles;
	size_t n = 0;
	if (bs->locate_handle_buffer(EFI_BY_PROTOCOL, &guid, NULL, &n, &handles)) {
		return;
	}
	for (size_t i = 0; i < n; i++) {
		struct efi_pci_root *r;
		if (!bs->handle_protocol(handles[i], &guid, (void **)&r)) {
			pci_windows(m, r);
			if (r->segment == 0) {
				pci_uart(m, r);
			}
		}
	}
}

/* The disk of the volume, if it has a PCI function to itself. */
static void
find_disk(struct acpi_machine *m, efi_handle volume)
{
	static const struct efi_guid path_guid = EFI_DEVICE_PATH_GUID, pci_guid = EFI_PCI_IO_GUID;
	const uint8_t *path = NULL;
	struct efi_pci *pci;
	efi_handle function;
	size_t segment, bus, device, fn;
	uint32_t nsid;

	if (bs->handle_protocol(volume, &path_guid, (void **)&path) || !path ||
	    bs->locate_device_path(&pci_guid, &path, &function) || !devpath_own_disk(path, &nsid) ||
	    bs->handle_protocol(function, &pci_guid, (void **)&pci) ||
	    pci->get_location(pci, &segment, &bus, &device, &fn) ||
	    segment > 0xffff || bus > 0xff || device > 0x1f || fn > 7) {
		say("pieboot: this disk has no PCI function to itself; the kernel looks for its root on all disks\n");
		return;
	}
	m->disk = (struct acpi_disk){ .known = true, .segment = (uint16_t)segment, .bus = (uint8_t)bus,
		.device = (uint8_t)device, .function = (uint8_t)fn, .nsid = nsid };
	sayf("pieboot: started from the disk at PCI %u:%u:%u.%u, namespace %u\n", m->disk.segment, m->disk.bus,
	    m->disk.device, m->disk.function, m->disk.nsid);
}

/* --- memory --------------------------------------------------------------------------- */

struct memory_map {
	uint8_t *buf;
	size_t room, size, key, entry;
};

#define EACH(map, d) \
	for (const struct efi_memory_descriptor *d = (const void *)(map)->buf; \
	    (const uint8_t *)d + (map)->entry <= (map)->buf + (map)->size; \
	    d = (const void *)((const uint8_t *)d + (map)->entry))

static efi_status
get_map(struct memory_map *map)
{
	uint32_t version;
	map->size = map->room;
	return bs->get_memory_map(&map->size, map->buf, &map->key, &map->entry, &version);
}

/*
 * RAM the kernel may have. That includes the firmware's runtime services and
 * the ACPI tables: the kernel uses neither.
 */
static bool
is_ram(uint32_t type)
{
	return (type >= EFI_LOADER_CODE && type <= EFI_CONVENTIONAL_MEMORY) || type == EFI_ACPI_RECLAIM;
}

static uint64_t
end_of(const struct efi_memory_descriptor *d)
{
	return d->physical_start + d->pages * PAGE;
}

/* The RAM ranges for the kernel; all: how much there was. */
static void
find_ram(struct acpi_range *ram, unsigned *nram, const struct memory_map *map, uint64_t *all)
{
	unsigned n = 0;
	*all = 0;
	EACH(map, d) {
		if (!is_ram(d->type)) {
			continue;
		}
		uint64_t size = d->pages * PAGE;
		struct acpi_range *last = n ? &ram[n - 1] : NULL;
		*all += size;
		if (last && last->base + last->size == d->physical_start) {
			last->size += size;
		} else {
			if (n == ACPI_MAX_RAM) {
				n = acpi_tidy_ram(ram, n, ACPI_MAX_RAM - 1);
			}
			ram[n++] = (struct acpi_range){ d->physical_start, size };
		}
	}
	*nram = acpi_usable_ram(ram, n, KERNEL_RAM_MAX, FIRST_RAM_MIN);
}

/*
 * Free pages for bytes at a multiple of align, in [from, to): as low as they
 * go, or at the start of the largest free block. 0 if there are none.
 */
static uint64_t
take_pages(const struct memory_map *map, uint64_t bytes, uint64_t align, uint64_t from, uint64_t to, bool largest)
{
	uint64_t best = 0, best_room = 0;
	EACH(map, d) {
		uint64_t base = ALIGN_UP(MAX(d->physical_start, MAX(from, align)), align), end = MIN(end_of(d), to);
		if (d->type != EFI_CONVENTIONAL_MEMORY || base >= end || end - base < bytes) {
			continue;
		}
		if (!best || (largest ? end - base > best_room : base < best)) {
			best = base;
			best_room = end - base;
		}
	}
	if (!best || bs->allocate_pages(EFI_ALLOCATE_ADDRESS, EFI_LOADER_DATA, ALIGN_UP(bytes, PAGE) / PAGE, &best)) {
		return 0;
	}
	return best;
}

/* --- leaving ---------------------------------------------------------------------------- */

/*
 * Ends the boot services. If that fails, nothing can be said any more and
 * the firmware is half gone: start again. The map's key goes stale with
 * any allocation, some of them the firmware's own.
 */
static void
exit_firmware(efi_handle self, struct memory_map *map)
{
	for (int i = 0; i < 8; i++) {
		if (get_map(map)) {
			break;
		}
		if (!bs->exit_boot_services(self, map->key)) {
			return;
		}
	}
	reset();
}

/*
 * Copies pieboot to image and starts it there. pieboot and the start of the
 * kernel run with the caches off. Nothing the firmware left in them may land
 * on what they write: write back and drop all of the RAM from there on, where
 * they go, and what is read.
 */
__attribute__((noreturn)) static void
start(const struct memory_map *map, uint64_t image, uint64_t fdt, uint64_t fdt_size, uint64_t initrd,
    uint64_t initrd_end)
{
	uint64_t file = (uint64_t)(__image_file_end - __image_start);
	memcpy((void *)(uintptr_t)image, __image_start, file);
	memset((void *)(uintptr_t)(image + file), 0, (uint64_t)(__image_end - __image_start) - file);
	dcache_clean_invalidate(fdt, fdt + fdt_size);
	dcache_clean_invalidate(initrd, initrd_end);
	EACH(map, d) {
		uint64_t from = MAX(d->physical_start, image), to = MIN(end_of(d), image + CLEAN_MAX);
		if (is_ram(d->type) && from < to) {
			dcache_clean_invalidate(from, to);
		}
	}
	efi_leave((void *)(uintptr_t)fdt, image);
}

/* --- with a device tree -------------------------------------------------------------------- */

static bool
sm8250(const void *tree)
{
	uint32_t len;
	const char *c = fdt_root_prop(tree, "compatible", &len);
	for (uint32_t i = 0; c && i < len; i += strnlen(c + i, len - i) + 1) {
		if (!strncmp(c + i, "qcom,sm8250", len - i) || !strncmp(c + i, "qcom,kona", len - i)) {
			return true;
		}
	}
	return false;
}

/* Starts with tree, which is checked. Comes back only if that fails. */
static efi_status
start_with_tree(efi_handle self, const void *tree, struct fdt_boot *b, const struct file *bundle,
    struct memory_map *map)
{
	static struct acpi_range ram[ACPI_MAX_RAM];
	static struct fdt_range given[KERNEL_RAM_MAX];
	struct fdt_range low;
	uint32_t len;

	if (get_map(map)) {
		return fail("the firmware does not list its memory");
	}
	if (!fdt_has_memory(tree, &low)) {
		uint64_t all;
		find_ram(ram, &b->nram, map, &all);
		if (!b->nram) {
			return fail("no RAM");
		}
		for (unsigned i = 0; i < b->nram; i++) {
			given[i] = (struct fdt_range){ ram[i].base, ram[i].size };
		}
		b->ram = given;
		low = given[0];
		sayf("pieboot: the device tree does not say where RAM is: %u ranges from the firmware, %lu of %lu MB\n",
		    b->nram, (unsigned long)(acpi_ram_size(ram, b->nram) >> 20), (unsigned long)(all >> 20));
	}
	framebuffer(b);

	/*
	 * pieboot, the device tree and the bundle, one after the other. The
	 * kernel goes above pieboot in the first RAM range, so as low there as
	 * they fit. On the Snapdragon 865 the firmware has the start of RAM and
	 * any range will do: at the start of the largest free block below 4 GB.
	 */
	uint64_t image_size = ALIGN_UP((uint64_t)(__image_end - __image_start), PAGE);
	uint64_t fdt_room = ALIGN_UP(fdt_edit_size(tree, b), PAGE);
	uint64_t size = image_size + fdt_room + ALIGN_UP(bundle->size, PAGE);
	uint64_t image = sm8250(tree) ? take_pages(map, size, SZ_2M, 0, 1ULL << 32, true) :
	    take_pages(map, size, SZ_2M, low.base, low.base + low.size, false);
	if (!image) {
		return fail("no room in RAM for %lu MB", (unsigned long)(size >> 20));
	}
	uint64_t fdt = image + image_size;
	b->initrd_start = fdt + fdt_room;
	b->initrd_end = b->initrd_start + bundle->size;
	memcpy((void *)(uintptr_t)b->initrd_start, bundle->data, ALIGN_UP(bundle->size, 8));
	if (!fdt_edit(tree, b, (void *)(uintptr_t)fdt, fdt_room)) {
		return fail("the device tree cannot be edited");
	}
	const char *model = fdt_root_prop(tree, "model", &len);
	sayf("pieboot: %.*s: pieboot 0x%lx, device tree 0x%lx, bundle 0x%lx, screen 0x%lx\n",
	    model ? (int)MIN(len, 80) : 0, model ? model : "", (unsigned long)image, (unsigned long)fdt,
	    (unsigned long)b->initrd_start, (unsigned long)b->fb_base);

	exit_firmware(self, map);
	if (b->fb_base) {
		dcache_clean_invalidate(b->fb_base, b->fb_base + (uint64_t)b->fb_stride * b->fb_height);
	}
	start(map, image, fdt, fdt_room, b->initrd_start, b->initrd_end);
}

/* --- with ACPI tables ------------------------------------------------------------------------ */

static const void *
identity(uint64_t pa, size_t size)
{
	return (const void *)(uintptr_t)pa;
}

static void
describe(const struct acpi_machine *m)
{
	for (unsigned i = 0; i < m->nwindows; i++) {
		sayf("pieboot: PCI window 0x%lx-0x%lx%s\n", (unsigned long)m->windows[i].cpu,
		    (unsigned long)(m->windows[i].cpu + m->windows[i].size), m->windows[i].prefetchable ? ", prefetchable" : "");
	}
	struct acpi_pci hosts[ACPI_MAX_PCI];
	unsigned nhosts = acpi_pci_hosts(m, hosts, ACPI_MAX_PCI);
	for (unsigned i = 0; i < nhosts; i++) {
		sayf("pieboot: PCI segment %u, buses %u to %u, at 0x%lx\n", hosts[i].segment, hosts[i].first_bus,
		    hosts[i].last_bus, (unsigned long)hosts[i].ecam);
	}
	struct acpi_range redist[4];
	unsigned nredist = acpi_redistributors(m, redist, 4);
	for (unsigned i = 0; i < nredist; i++) {
		sayf("pieboot: GIC redistributors 0x%lx-0x%lx\n", (unsigned long)redist[i].base,
		    (unsigned long)(redist[i].base + redist[i].size));
	}
	struct acpi_tpm tpm;
	if (acpi_tpm(m, &tpm)) {
		sayf("pieboot: TPM, start method %u, control area 0x%lx, registers 0x%lx-0x%lx%s\n", tpm.method,
		    (unsigned long)tpm.control, (unsigned long)tpm.base, (unsigned long)(tpm.base + tpm.size),
		    tpm.base ? "" : ": not used");
	}
	if (m->uart.base) {
		sayf("pieboot: PCI serial port at 0x%lx\n", (unsigned long)m->uart.base);
	}
}

/* Starts with a tree made from the ACPI tables. Comes back with why that fails. */
static const char *
start_with_acpi(efi_handle self, struct acpi_machine *m, struct memory_map *map)
{
	const char *error;
	uint32_t len;
	uint64_t all;

	if (!m->rsdp || !acpi_table(m, "APIC", &len)) {
		return "no ACPI tables of an Arm machine";
	}
	pci_scan(m);
	uint64_t fdt = alloc(FDT_ROOM);
	if (!fdt || get_map(map)) {
		return "no memory for a device tree";
	}
	find_ram(m->ram, &m->nram, map, &all);
	/* Once now, while there is a console to say what is wrong. */
	size_t size = acpi_to_fdt(m, (void *)(uintptr_t)fdt, FDT_ROOM, &error);
	if (!size) {
		return error;
	}
	uint64_t image = take_pages(map, (uint64_t)(__image_end - __image_start), COPY_ALIGN, m->ram[0].base,
	    m->ram[0].base + m->ram[0].size, false);
	if (!image) {
		return "no room low in RAM";
	}
	describe(m);
	uint64_t used = acpi_ram_size(m->ram, m->nram);
	sayf("pieboot: RAM: %lu of %lu MB, in %u ranges\n", (unsigned long)(used >> 20), (unsigned long)(all >> 20), m->nram);
	if (all - used > all / 64) {
		say("pieboot: the rest is in more ranges than the kernel takes, and is not used\n");
	}
	sayf("pieboot: bundle 0x%lx-0x%lx, device tree of %lu bytes, moving to 0x%lx\n", (unsigned long)m->initrd_start,
	    (unsigned long)m->initrd_end, (unsigned long)size, (unsigned long)image);

	exit_firmware(self, map);
	m->note = NULL;
	find_ram(m->ram, &m->nram, map, &all);
	if (!acpi_to_fdt(m, (void *)(uintptr_t)fdt, FDT_ROOM, &error)) {
		reset();
	}
	start(map, image, fdt, FDT_ROOM, m->initrd_start, m->initrd_end);
}

/* --- main ------------------------------------------------------------------------------- */

efi_status efi_main(efi_handle self, struct efi_system_table *table);

efi_status
efi_main(efi_handle self, struct efi_system_table *table)
{
	static const struct efi_guid acpi_guid = EFI_ACPI_20_GUID, rng_guid = EFI_RNG_GUID, dtb_guid = EFI_DTB_TABLE_GUID;
	static struct acpi_machine m;
	static struct memory_map map;
	static struct fdt_boot b;
	static uint8_t seed[64];
	struct file bundle = { 0 }, args = { 0 }, tree = { 0 };

	st = table;
	bs = st->boot;
	say("pieboot: started by UEFI\n");
	bs->set_watchdog_timer(0, 0, 0, NULL);

	efi_handle volume;
	struct efi_file *root = find_root(self, &volume);
	if (!root) {
		return fail("no xnu.bundle on the file system pieboot was started from, nor on another");
	}
	if (take_trial(root)) {
		read_trial(root, &bundle, &args, &tree);
	}
	if (!bundle.data) {
		const char *why = read_bundle(root, u"\\xnu.bundle", &bundle);
		if (why) {
			sayf("pieboot: xnu.bundle: %s; trying xnu.bundle.old\n", why);
			why = read_bundle(root, u"\\xnu.bundle.old", &bundle);
		}
		if (why) {
			return fail("xnu.bundle.old: %s", why);
		}
	}
	if (!args.data) {
		efi_status s = read_file(root, u"\\cmdline.txt", CMDLINE_MAX - 1, &args);
		if (s && s != EFI_NOT_FOUND) {
			return fail("cmdline.txt cannot be read, or is longer than %u bytes", CMDLINE_MAX - 1);
		}
	}
	for (size_t i = 0; i < args.size; i++) {        /* its first line */
		if (args.data[i] == '\r' || args.data[i] == '\n') {
			args.data[i] = 0;
		}
	}
	const char *bootargs = (const char *)args.data;

	struct efi_rng *rng;
	if (!bs->locate_protocol(&rng_guid, NULL, (void **)&rng) && !rng->get_rng(rng, NULL, sizeof(seed), seed)) {
		m.seed = b.seed = seed;
		m.seed_size = b.seed_size = sizeof(seed);
	}
	/* Room for the memory map as it is now, and more: allocations add entries. */
	get_map(&map);
	map.room = map.size + 64 * map.entry;
	map.buf = (uint8_t *)(uintptr_t)alloc(map.room);
	if (!map.buf) {
		return fail("no memory");
	}

	read_smbios();
	const void *own = config_table(&dtb_guid);
	if (own && !fdt_total_size(own, DTB_MAX)) {
		say("pieboot: the firmware's device tree is damaged\n");
		own = NULL;
	}
	uint32_t len;
	const char *compatible = own ? fdt_root_prop(own, "compatible", &len) : NULL;
	sayf("pieboot: machine \"%s %s\"%s%.*s\n", vendor, product, compatible ? ", device tree of " : "",
	    compatible ? (int)MIN(len, 80) : 0, compatible ? compatible : "");

	const struct machine_names names = { .tree = own, .vendor = vendor, .product = product };
	struct efi_file *dtbs = NULL;
	if (!tree.data) {
		dtbs = open_dtbs(root);
		fitting_dtb(dtbs, &names, &tree);
	}
	b.bootargs = bootargs;
	const char *why = "no device tree";
	if (!tree.data && !own) {
		m.map = identity;
		m.rsdp = config_table(&acpi_guid);
		m.initrd_start = (uint64_t)(uintptr_t)bundle.data;
		m.initrd_end = m.initrd_start + bundle.size;
		m.bootargs = bootargs;
		m.vendor = vendor;
		m.product = product;
		m.asset = asset;
		m.note = say_note;
		find_disk(&m, volume);
		why = start_with_acpi(self, &m, &map);
		named_dtb(dtbs, bootargs, &tree);
	}
	const void *chosen = tree.data ? tree.data : own;
	if (!chosen) {
		return fail("pieboot does not know this machine: %s, and no file in \\dtbs fits its names", why);
	}
	return start_with_tree(self, chosen, &b, &bundle, &map);
}
