/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef PIEBOOT_RGBPANEL_H
#define PIEBOOT_RGBPANEL_H

#include "dsipanel.h"

#define RGB_PIO_BASE             0x0300b000ull
#define RGB_MAX_PARAMS           64u
#define RGB_MAX_DELAY_MS         250u
#define RGB_MAX_ENTRIES          1024u
#define RGB_MAX_INIT_BYTES       65536u
#define RGB_MAX_WAIT_MS          5000u
#define RGB_MAX_MODES            64u

struct fdt;
struct fdt_node;

enum rgb_pin { RGB_CS, RGB_SCK, RGB_SDA, RGB_RESET, RGB_ENABLE, RGB_PINS };

struct rgb_gpio {
	uint8_t bank, pin;
	bool active_low;
};

struct rgb_panel {
	const char *name;
	struct dsi_mode mode;
	struct rgb_gpio pins[RGB_PINS];
	unsigned phase, entries;
	bool rgb666;
	const uint8_t *init;
	size_t init_len;
};

struct rgb_entry {
	uint8_t command, count, delay_ms;
	const uint8_t *params;
};

bool rgb_node_enabled(const struct fdt_node *node);
bool rgb_panel_parse(const struct fdt *fdt, const struct fdt_node *entry, uint32_t clock_khz, struct rgb_panel *out,
    const char **why);
bool rgb_entry_next(const struct rgb_panel *panel, size_t *off, struct rgb_entry *entry);
uint16_t rgb_entry_word(const struct rgb_entry *entry, unsigned index);
unsigned rgb_init_send(const struct rgb_panel *panel, void (*word)(void *, uint16_t),
    void (*delay_ms)(void *, unsigned), void *arg);

#endif
