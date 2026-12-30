/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * A flattened device tree made from ACPI tables, for firmware that has no
 * device tree (UEFI servers and virtual machines). Plain data in, plain data
 * out: acpi-test.c runs it on the build host (make test).
 */
#ifndef PIEBOOT_ACPI_H
#define PIEBOOT_ACPI_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define ACPI_MAX_RAM      64
#define ACPI_MAX_WINDOWS  16
#define ACPI_MAX_PCI      8

struct acpi_range {
	uint64_t base, size;
};

/* A memory window of a PCI host: size bytes at the CPU's address cpu are pci on the bus. */
struct acpi_window {
	uint64_t cpu, pci, size;
	uint16_t segment;
	uint8_t bus;                    /* its root's first */
	bool prefetchable;
};

/* A PCI host: buses first_bus to last_bus of a segment, their configuration space at ecam. */
struct acpi_pci {
	uint64_t ecam;
	uint16_t segment;
	uint8_t first_bus, last_bus;
};

struct acpi_uart {
	uint64_t base;                  /* 0: none */
	bool pl011;                     /* else a 16550 */
	uint8_t shift;                  /* 16550: registers are 1 << shift bytes apart */
	uint8_t width;                  /* 16550: bytes per access */
};

/* The start methods of a TPM that the kernel can use, from the TPM2 table. */
#define ACPI_TPM_MMIO     6             /* registers with a FIFO */
#define ACPI_TPM_CRB      7             /* a control area and buffers */

struct acpi_tpm {
	uint32_t method;
	uint64_t control;               /* as in the table: the control area's address, may be 0 */
	uint64_t base, size;            /* the registers; 0: it cannot be used */
};

/* A disk that has a PCI function to itself. */
struct acpi_disk {
	bool known;
	uint16_t segment;
	uint8_t bus, device, function;
	uint32_t nsid;                  /* the NVMe namespace, or 0 */
};

/* What the tables do not say, from the firmware (efi.c). */
struct acpi_machine {
	const void *rsdp;
	/* Physical addresses are used as they are, but for the test, which moves them. */
	const void *(*map)(uint64_t pa, size_t size);
	struct acpi_range ram[ACPI_MAX_RAM];
	unsigned nram;
	struct acpi_window windows[ACPI_MAX_WINDOWS];
	unsigned nwindows;
	struct acpi_pci roots[ACPI_MAX_PCI];    /* as the firmware's driver has them, ecam not set */
	unsigned nroots;
	struct acpi_uart uart;          /* one found another way; replaces the SPCR's */
	const char *bootargs;
	uint64_t initrd_start, initrd_end;
	const uint8_t *seed;
	unsigned seed_size;
	const char *vendor, *product;   /* the machine's names, from SMBIOS; NULL or empty: the FADT's */
	const char *asset;              /* the board's asset tag; NULL or empty: none */
	struct acpi_disk disk;          /* the one with the bundle */
	void (*note)(const char *line); /* is told what is left out; may be NULL */
};

/* The table with this signature, its checksum right; NULL if there is none. */
const void *acpi_table(const struct acpi_machine *m, const char *signature, uint32_t *length);

/* The PCI hosts, at most max: the MCFG's, one with several roots in it split into those. */
unsigned acpi_pci_hosts(const struct acpi_machine *m, struct acpi_pci *h, unsigned max);

/* The TPM of the TPM2 table, also one that cannot be used; false if there is none. */
bool acpi_tpm(const struct acpi_machine *m, struct acpi_tpm *tpm);

/* Where the GIC's redistributors may be, at most max ranges: to be shown. */
unsigned acpi_redistributors(const struct acpi_machine *m, struct acpi_range *r, unsigned max);

/* RAM ranges sorted, joined, and at most max of them: the smallest are left out. */
unsigned acpi_tidy_ram(struct acpi_range *r, unsigned n, unsigned max);

/*
 * The RAM ranges the kernel can use, at most max: whole 64 KB pages, and the
 * first, which the kernel goes into, of at least first bytes if any is.
 */
unsigned acpi_usable_ram(struct acpi_range *r, unsigned n, unsigned max, uint64_t first);

/* The bytes in n ranges. */
uint64_t acpi_ram_size(const struct acpi_range *r, unsigned n);

/*
 * The device tree into buf. Its size, or 0 with *error set when the tables
 * lack something the kernel needs, or buf is too small.
 */
size_t acpi_to_fdt(const struct acpi_machine *m, void *buf, size_t size, const char **error);

#endif
