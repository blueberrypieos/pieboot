/* SPDX-License-Identifier: BSD-2-Clause */
/* LZ4 blocks: the kernels of a version 3 bundle (bundle.c). */
#ifndef PIEBOOT_LZ4_H
#define PIEBOOT_LZ4_H

#include <stdint.h>
#include <stddef.h>

#define LZ4_RENEW       0x100000

/*
 * Unpacks the block of n bytes at src into dst. It stops when room bytes are
 * written: with less room than the block has, that is its start. The bytes
 * written, or -1 for a damaged block. Never reads or writes out of bounds.
 * With words, copies use unaligned 8-byte accesses: only for normal memory.
 * renew, if not NULL, is called at least every 3 * LZ4_RENEW bytes written.
 */
int64_t lz4_unpack(const uint8_t *src, size_t n, uint8_t *dst, size_t room, int words, void (*renew)(void));

#endif
