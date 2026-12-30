/* SPDX-License-Identifier: BSD-2-Clause */
/* Names from the SMBIOS tables (DMTF DSP0134), which UEFI firmware has. */
#ifndef PIEBOOT_SMBIOS_H
#define PIEBOOT_SMBIOS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SMBIOS_SYSTEM           1       /* structure types, and offsets of strings in them */
#define SMBIOS_SYSTEM_VENDOR    4
#define SMBIOS_SYSTEM_PRODUCT   5
#define SMBIOS_BOARD            2
#define SMBIOS_BOARD_ASSET      8

/*
 * Where the structures are, from an entry point, of either kind; false if it
 * is damaged. The entry point has 31 bytes at least.
 */
bool smbios_table(const uint8_t *entry, uint64_t *address, uint32_t *size);

/*
 * The string that the byte at offset of the first structure of a type names,
 * unchanged, into out. False, and out empty, if there is none, it is empty,
 * too long, or not printable ASCII.
 */
bool smbios_string(const uint8_t *table, uint32_t size, uint8_t type, uint8_t offset, char *out, size_t room);

#endif
