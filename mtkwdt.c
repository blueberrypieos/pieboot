/* SPDX-License-Identifier: BSD-2-Clause */
#include "mtkwdt.h"

#define WDT_MODE        0x00
#define WDT_MODE_KEY    0x22000000u
#define WDT_MODE_EN     (1u << 0)
#define WDT_MODE_EXRST  (1u << 2)
#define WDT_MODE_IRQ    (1u << 3)
#define WDT_MODE_DUAL   (1u << 6)
#define WDT_LENGTH      0x04
#define WDT_LENGTH_KEY  0x8u
#define WDT_LENGTH_SECOND 11
#define WDT_RESTART     0x08
#define WDT_RESTART_KEY 0x1971u

static volatile uint32_t *
reg(uint64_t base, uint32_t off)
{
	return (volatile uint32_t *)(uintptr_t)(base + off);
}

static uint32_t
mode(uint64_t base)
{
	return *reg(base, WDT_MODE) & 0x00ffffffu;
}

void
mtkwdt_renew(uint64_t base)
{
	*reg(base, WDT_RESTART) = WDT_RESTART_KEY;
}

bool
mtkwdt_start(uint64_t base)
{
	*reg(base, WDT_LENGTH) = MTKWDT_SECONDS << WDT_LENGTH_SECOND | WDT_LENGTH_KEY;
	mtkwdt_renew(base);
	uint32_t m = (mode(base) & ~(WDT_MODE_IRQ | WDT_MODE_DUAL)) | WDT_MODE_EXRST | WDT_MODE_EN;
	*reg(base, WDT_MODE) = WDT_MODE_KEY | m;
	return (mode(base) & (WDT_MODE_EN | WDT_MODE_IRQ | WDT_MODE_DUAL)) == WDT_MODE_EN;
}

bool
mtkwdt_external(uint64_t base)
{
	return mode(base) & WDT_MODE_EXRST;
}

bool
mtkwdt_stop(uint64_t base)
{
	*reg(base, WDT_MODE) = WDT_MODE_KEY | (mode(base) & ~WDT_MODE_EN);
	return !(mode(base) & WDT_MODE_EN);
}
