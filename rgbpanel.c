/* SPDX-License-Identifier: BSD-2-Clause */
#include "rgbpanel.h"
#include "fdt.h"

static bool
string_is(const struct fdt_prop *p, const char *s)
{
	return p && p->len == strlen(s) + 1 && !memcmp(p->val, s, p->len);
}

bool
rgb_node_enabled(const struct fdt_node *node)
{
	if (!node) {
		return false;
	}
	const struct fdt_prop *p = fdt_prop(node, "status");
	return !p || string_is(p, "okay") || string_is(p, "ok");
}

static bool
read_mode(const uint8_t *bytes, struct dsi_mode *m)
{
	uint32_t c[9];
	for (unsigned i = 0; i < 9; i++) {
		c[i] = be32(bytes + i * 4);
	}
	if (!c[0] || c[0] > 600000 || !c[1] || c[1] > 4096 || c[2] < c[1] || c[3] <= c[2] || c[4] <= c[3] ||
	    c[4] > 8191 || !c[5] || c[6] < c[5] || c[7] <= c[6] || c[8] <= c[7] || c[8] > 4095 ||
	    c[4] - c[2] > 4096 || c[8] - c[6] > 4096 || c[3] - c[2] > 1024 || c[7] - c[6] > 1024) {
		return false;
	}
	*m = (struct dsi_mode){ c[0], (uint16_t)c[1], (uint16_t)c[2], (uint16_t)c[3], (uint16_t)c[4],
		(uint16_t)c[5], (uint16_t)c[6], (uint16_t)c[7], (uint16_t)c[8], false, false };
	return true;
}

static bool
mode_flags(const struct fdt_prop *p, struct dsi_mode *m)
{
	static const char *const names[] = { "hsync-high", "hsync-low", "vsync-high", "vsync-low" };
	unsigned bits = 0;
	if (p) {
		if (!p->len || p->val[p->len - 1]) {
			return false;
		}
		for (size_t off = 0; off < p->len;) {
			size_t n = strnlen((const char *)p->val + off, p->len - off);
			unsigned i;
			for (i = 0; i < 4; i++) {
				if (strlen(names[i]) == n && !memcmp(p->val + off, names[i], n)) {
					break;
				}
			}
			if (i == 4) {
				return false;
			}
			bits |= 1u << i;
			off += n + 1;
		}
	}
	if ((bits & 3) == 3 || (bits & 12) == 12) {
		return false;
	}
	m->hsync_low = (bits & 2) != 0;
	m->vsync_low = (bits & 8) != 0;
	return true;
}

static bool
read_gpio(const struct fdt *fdt, const struct fdt_node *node, const char *name, struct rgb_gpio *out)
{
	const struct fdt_prop *p = fdt_prop(node, name);
	if (!p || p->len != 16) {
		return false;
	}
	uint32_t handle = be32(p->val), cells, bank = be32(p->val + 4), pin = be32(p->val + 8);
	uint32_t flags = be32(p->val + 12);
	struct fdt_node *pio = handle ? fdt_find_phandle(fdt->root, handle) : NULL;
	const struct fdt_prop *gpio_cells = fdt_prop(pio, "#gpio-cells");
	uint64_t base, size;
	if (!rgb_node_enabled(pio) || !fdt_is_compatible(pio, "allwinner,sun50i-h616-pinctrl") ||
	    !fdt_prop(pio, "gpio-controller") || !gpio_cells || gpio_cells->len != 4 ||
	    !fdt_prop_u32(pio, "#gpio-cells", &cells) || cells != 3 ||
	    !fdt_reg(pio, 0, &base, &size) || base != RGB_PIO_BASE || size < 9 * 0x24 || bank > 8 || pin > 31 ||
	    flags > 1) {
		return false;
	}
	*out = (struct rgb_gpio){ (uint8_t)bank, (uint8_t)pin, flags == 1 };
	return true;
}

bool
rgb_entry_next(const struct rgb_panel *panel, size_t *off, struct rgb_entry *entry)
{
	if (*off > panel->init_len || panel->init_len - *off < 3) {
		return false;
	}
	const uint8_t *p = panel->init + *off;
	if (p[1] > RGB_MAX_PARAMS || p[2] > RGB_MAX_DELAY_MS || panel->init_len - *off - 3 < p[1]) {
		return false;
	}
	*entry = (struct rgb_entry){ p[0], p[1], p[2], p + 3 };
	*off += 3 + p[1];
	return true;
}

uint16_t
rgb_entry_word(const struct rgb_entry *entry, unsigned index)
{
	return index ? 0x100u | entry->params[index - 1] : entry->command;
}

unsigned
rgb_init_send(const struct rgb_panel *panel, void (*word)(void *, uint16_t),
    void (*delay_ms)(void *, unsigned), void *arg)
{
	size_t off = 0;
	unsigned sent = 0;
	struct rgb_entry entry;
	while (sent < RGB_MAX_ENTRIES && rgb_entry_next(panel, &off, &entry)) {
		for (unsigned i = 0; i <= entry.count; i++) {
			word(arg, rgb_entry_word(&entry, i));
		}
		if (entry.delay_ms) {
			delay_ms(arg, entry.delay_ms);
		}
		sent++;
	}
	return off == panel->init_len ? sent : 0;
}

bool
rgb_panel_parse(const struct fdt *fdt, const struct fdt_node *entry, uint32_t clock_khz, struct rgb_panel *out,
    const char **why)
{
	*why = NULL;
	memset(out, 0, sizeof(*out));
	struct fdt_node *panel = fdt_path(fdt, "/panel");
	if (!rgb_node_enabled(panel) || !fdt_is_compatible(panel, "pie,spi9-rgb-panel") || !rgb_node_enabled(entry) ||
	    entry->parent != panel || strncmp(entry->name, "pie,panel-", 10)) {
		*why = "no usable pie,panel-* node under /panel";
		return false;
	}
	const struct fdt_prop *modes = fdt_prop(entry, "pie,modes");
	if (!modes || !modes->len || modes->len % 36 || modes->len / 36 > RGB_MAX_MODES) {
		*why = "pie,modes needs 1 to 64 modes of 9 cells";
		return false;
	}
	uint64_t best = UINT64_MAX;
	for (uint32_t off = 0; off < modes->len; off += 36) {
		struct dsi_mode m;
		if (!read_mode(modes->val + off, &m)) {
			*why = "pie,modes exceeds the LCD timing fields or is out of order";
			return false;
		}
		if (clock_khz && m.clock_khz != clock_khz) {
			continue;
		}
		uint64_t refresh = (uint64_t)m.clock_khz * 1000000 / ((uint32_t)m.htotal * m.vtotal);
		uint64_t distance = refresh > 60000 ? refresh - 60000 : 60000 - refresh;
		if (distance < best) {
			out->mode = m;
			best = distance;
		}
	}
	if (best == UINT64_MAX) {
		*why = "pie,modes has no mode at the pixel clock the SoC makes";
		return false;
	}
	if (!mode_flags(fdt_prop(entry, "pie,mode-flags"), &out->mode)) {
		*why = "pie,mode-flags has an unknown or contradictory flag";
		return false;
	}
	uint32_t degrees;
	const struct fdt_prop *phase = fdt_prop(entry, "pie,dclk-phase");
	if (!phase || phase->len != 4 || !fdt_prop_u32(entry, "pie,dclk-phase", &degrees) ||
	    degrees > 270 || degrees % 90) {
		*why = "pie,dclk-phase needs 0, 90, 180 or 270 degrees";
		return false;
	}
	out->phase = degrees / 90;
	if (!string_is(fdt_prop(entry, "pie,dither"), "rgb666")) {
		*why = "pie,dither needs rgb666";
		return false;
	}
	out->rgb666 = true;
	const struct fdt_prop *init = fdt_prop(entry, "pie,init");
	if (!init || !init->len || init->len > RGB_MAX_INIT_BYTES) {
		*why = "pie,init is empty or too large";
		return false;
	}
	out->init = init->val;
	out->init_len = init->len;
	size_t off = 0;
	unsigned wait_ms = 0;
	struct rgb_entry cmd;
	while (rgb_entry_next(out, &off, &cmd)) {
		wait_ms += cmd.delay_ms;
		if (++out->entries > RGB_MAX_ENTRIES || wait_ms > RGB_MAX_WAIT_MS) {
			*why = "pie,init exceeds the entry or total wait limit";
			return false;
		}
	}
	if (off != out->init_len) {
		*why = "pie,init has a truncated entry, too many parameters or a delay above 250 ms";
		return false;
	}
	static const char *const names[RGB_PINS] = {
		"pie,cs-gpios", "pie,sck-gpios", "pie,sda-gpios", "reset-gpios", "enable-gpios",
	};
	for (unsigned i = 0; i < RGB_PINS; i++) {
		if (!read_gpio(fdt, panel, names[i], &out->pins[i])) {
			*why = "panel GPIOs need a 3-cell specifier at the H616 PIO";
			return false;
		}
		for (unsigned j = 0; j < i; j++) {
			if (out->pins[i].bank == out->pins[j].bank && out->pins[i].pin == out->pins[j].pin) {
				*why = "panel GPIOs overlap";
				return false;
			}
		}
	}
	out->name = entry->name;
	return true;
}
