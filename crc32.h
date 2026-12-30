/* SPDX-License-Identifier: BSD-2-Clause */
/* The CRC-32 of zlib and Ethernet, for bundles (bundle.c). */
#ifndef PIEBOOT_CRC32_H
#define PIEBOOT_CRC32_H

#include <stdint.h>
#include <stddef.h>

/* The checksum of n bytes at p, going on from crc; 0 to start. */
uint32_t crc32(uint32_t crc, const uint8_t *p, size_t n);

#endif
