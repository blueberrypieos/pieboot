/* SPDX-License-Identifier: BSD-2-Clause */
#include "mtkovl.h"

#define OVL_EN          0x00c
#define OVL_NEXT        0x1000
#define OVL_SRC_CON     0x02c
#define OVL_SRC_SIZE(n) (0x038 + 0x20 * (n))
#define OVL_PITCH(n)    (0x044 + 0x20 * (n))
#define OVL_ADDR(n)     (0xf40 + 0x20 * (n))

#define GPIO_DIR_SET    0x004
#define GPIO_DOUT_SET   0x104

static uint32_t
rd(uint64_t base, uint32_t off)
{
	return *(volatile uint32_t *)(uintptr_t)(base + off);
}

void
mtkovl_resume(uint64_t base)
{
	if (rd(base, OVL_EN) & 1) {
		return;
	}
	*(volatile uint32_t *)(uintptr_t)(base + OVL_EN) = 1;
	*(volatile uint32_t *)(uintptr_t)(base + OVL_NEXT + OVL_EN) = 1;
}

void
mtk_gpio_high(uint64_t base, uint32_t pins)
{
	*(volatile uint32_t *)(uintptr_t)(base + GPIO_DOUT_SET) = pins;
	*(volatile uint32_t *)(uintptr_t)(base + GPIO_DIR_SET) = pins;
}

uint64_t
mtkovl_address(uint64_t base, uint32_t width, uint32_t height, uint32_t stride)
{
	for (unsigned n = 0; n < MTKOVL_LAYERS; n++) {
		uint32_t size = rd(base, OVL_SRC_SIZE(n)), addr = rd(base, OVL_ADDR(n));
		if ((rd(base, OVL_SRC_CON) >> n & 1) && size == (height << 16 | width) &&
		    (rd(base, OVL_PITCH(n)) & 0xffff) == stride && addr >= 0x40000000 && addr % 4 == 0 &&
		    (uint64_t)stride * height <= (1ULL << 32) - addr) {
			return addr;
		}
	}
	return 0;
}
