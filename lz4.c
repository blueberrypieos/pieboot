/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * An LZ4 block decoder, from the description of the block format
 * (lz4_Block_format.md). A block is a list of sequences: a token whose high
 * four bits count literals and whose low four bits, plus 4, count the bytes
 * of a match; longer counts go on in bytes, up to one that is not 255; the
 * literals; and the match's distance back, 16 bits. The last sequence ends
 * after its literals.
 *
 * Plain C, no hardware: a host test builds it too.
 */
#include "lz4.h"

#ifdef __aarch64__
/* By hand, as the compiler splits what it cannot know to be aligned. */
static inline void
copy8(uint8_t *d, const uint8_t *s)
{
	uint64_t v;
	__asm__ volatile ("ldr %0, [%1]" : "=r"(v) : "r"(s) : "memory");
	__asm__ volatile ("str %0, [%1]" : : "r"(v), "r"(d) : "memory");
}
#else
#include <string.h>
static inline void
copy8(uint8_t *d, const uint8_t *s)
{
	uint64_t v;
	memcpy(&v, s, 8);
	memcpy(d, &v, 8);
}
#endif

/*
 * n bytes from s to d, in order. slack: up to 7 bytes more may be read and
 * written after them, so whole words will do; else single bytes. d may be
 * any distance past s: what is copied then repeats.
 */
static inline void
copy(uint8_t *d, const uint8_t *s, size_t n, int slack)
{
	uint8_t *end = d + n;
	if (slack && n) {
		size_t back = (size_t)(d - s);
		if (d > s && back < 8) {
			/* The first word in bytes. A multiple of the distance then is a word or more. */
			for (int i = 0; i < 8; i++) {
				d[i] = s[i];
				__asm__ volatile ("" : : : "memory");
			}
			size_t far = back;
			while (far < 8) {
				far += back;
			}
			d += 8;
			s = d - far;
		}
		for (; d < end; d += 8, s += 8) {
			copy8(d, s);
		}
		return;
	}
	while (d < end) {
		*d++ = *s++;
		__asm__ volatile ("" : : : "memory");   /* not a call to memcpy */
	}
}

/* copy(), with renew called after every LZ4_RENEW bytes. */
static inline void
copy_renew(uint8_t *d, const uint8_t *s, size_t n, int slack, void (*renew)(void))
{
	for (; renew && n > LZ4_RENEW; d += LZ4_RENEW, s += LZ4_RENEW, n -= LZ4_RENEW) {
		copy(d, s, LZ4_RENEW, slack);
		renew();
	}
	copy(d, s, n, slack);
}

/* A count that goes on after its four bits; false past the end. */
static inline int
more(const uint8_t *src, size_t n, size_t *at, size_t *count)
{
	uint8_t b;
	do {
		if (*at >= n) {
			return 0;
		}
		b = src[(*at)++];
		*count += b;
	} while (b == 255);
	return 1;
}

int64_t
lz4_unpack(const uint8_t *src, size_t n, uint8_t *dst, size_t room, int words, void (*renew)(void))
{
	size_t in = 0, out = 0, last = 0;

	if (!n) {
		return -1;
	}
	for (;;) {
		if (in >= n) {
			return -1;
		}
		if (renew && out - last >= LZ4_RENEW) {
			renew();
			last = out;
		}
		uint8_t token = src[in++];
		size_t count = token >> 4;
		if (count == 15 && !more(src, n, &in, &count)) {
			return -1;
		}
		if (count > n - in) {
			return -1;
		}
		if (count >= room - out) {
			copy_renew(dst + out, src + in, room - out, 0, renew);
			/* Full: either the block ends here too, or its start was asked for. */
			return (int64_t)room;
		}
		copy_renew(dst + out, src + in, count, words && n - in - count >= 8 && room - out - count >= 8, renew);
		in += count;
		out += count;
		if (in == n) {
			return (int64_t)out;
		}
		if (n - in < 2) {
			return -1;
		}
		size_t back = (size_t)src[in] | (size_t)src[in + 1] << 8;
		in += 2;
		if (!back || back > out) {
			return -1;
		}
		count = token & 15;
		if (count == 15 && !more(src, n, &in, &count)) {
			return -1;
		}
		count += 4;
		int full = count >= room - out;
		if (full) {
			count = room - out;
		}
		copy_renew(dst + out, dst + out - back, count, words && room - out - count >= 8, renew);
		out += count;
		if (full) {
			return (int64_t)out;
		}
	}
}
