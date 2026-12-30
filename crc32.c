/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * CRC-32, polynomial 0x04c11db7 reflected: with the CPU's instructions where
 * it has them (every board's so far), else with a table. Plain C otherwise,
 * no hardware: a host test builds it too.
 */
#include "crc32.h"

static uint32_t
by_table(uint32_t crc, const uint8_t *p, size_t n)
{
	static uint32_t table[256];
	if (!table[1]) {
		for (uint32_t i = 0; i < 256; i++) {
			uint32_t v = i;
			for (int k = 0; k < 8; k++) {
				v = v & 1 ? v >> 1 ^ 0xedb88320u : v >> 1;
			}
			table[i] = v;
		}
	}
	while (n--) {
		crc = table[(crc ^ *p++) & 0xff] ^ crc >> 8;
	}
	return crc;
}

#ifdef __aarch64__
__attribute__((target("crc"))) static uint32_t
by_cpu(uint32_t crc, const uint8_t *p, size_t n)
{
	for (; n && (uintptr_t)p & 7; n--) {
		crc = __builtin_arm_crc32b(crc, *p++);
	}
	for (; n >= 8; n -= 8, p += 8) {
		crc = __builtin_arm_crc32d(crc, *(const uint64_t *)(const void *)p);
	}
	while (n--) {
		crc = __builtin_arm_crc32b(crc, *p++);
	}
	return crc;
}

static int
cpu_has_crc(void)
{
	uint64_t v;
	__asm__ ("mrs %0, id_aa64isar0_el1" : "=r"(v));
	return (v >> 16 & 0xf) != 0;
}
#endif

uint32_t
crc32(uint32_t crc, const uint8_t *p, size_t n)
{
	crc = ~crc;
#ifdef __aarch64__
	if (cpu_has_crc()) {
		return ~by_cpu(crc, p, n);
	}
#endif
	return ~by_table(crc, p, n);
}
