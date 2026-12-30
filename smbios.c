/* SPDX-License-Identifier: BSD-2-Clause */
/* See smbios.h. Plain data in and out, no hardware: a host test builds it too. */
#include "smbios.h"
#include "lib.h"

static uint32_t
le32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static bool
sums_to_zero(const uint8_t *p, unsigned n)
{
	uint8_t sum = 0;
	while (n--) {
		sum = (uint8_t)(sum + *p++);
	}
	return !sum;
}

bool
smbios_table(const uint8_t *entry, uint64_t *address, uint32_t *size)
{
	if (!memcmp(entry, "_SM3_", 5)) {
		if (entry[6] < 24 || entry[6] > 31 || !sums_to_zero(entry, entry[6])) {
			return false;
		}
		*size = le32(entry + 12);
		*address = le32(entry + 16) | (uint64_t)le32(entry + 20) << 32;
	} else if (!memcmp(entry, "_SM_", 4)) {
		if (entry[5] < 30 || entry[5] > 31 || !sums_to_zero(entry, entry[5])) {
			return false;
		}
		*size = (uint32_t)entry[22] | (uint32_t)entry[23] << 8;
		*address = le32(entry + 24);
	} else {
		return false;
	}
	return *address && *size && *size <= 1u << 20;
}

bool
smbios_string(const uint8_t *t, uint32_t size, uint8_t type, uint8_t offset, char *out, size_t room)
{
	uint32_t at = 0;

	out[0] = 0;
	/* A structure: type, length, handle, then the rest of the length, its strings, and one that is empty. */
	while (at < size && size - at >= 4 && t[at + 1] >= 4 && t[at + 1] <= size - at) {
		uint8_t length = t[at + 1], want = 0;
		bool found = t[at] == type;
		if (found && offset < length) {
			want = t[at + offset];
		}
		uint32_t s = at + length;
		for (uint8_t i = 1;; i++) {
			uint32_t start = s;
			while (s < size && t[s]) {
				s++;
			}
			if (s >= size) {
				return false;
			}
			uint32_t n = s++ - start;
			if (!n) {
				/* Without any strings, there are two zeroes. */
				if (i == 1 && s < size && !t[s]) {
					s++;
				}
				break;
			}
			if (i != want) {
				continue;
			}
			if (n >= room) {
				return false;
			}
			for (uint32_t k = 0; k < n; k++) {
				if (t[start + k] < 0x20 || t[start + k] > 0x7e) {
					return false;
				}
			}
			memcpy(out, t + start, n);
			out[n] = 0;
			return true;
		}
		if (found || t[at] == 127) {            /* 127: the end */
			return false;
		}
		at = s;
	}
	return false;
}
