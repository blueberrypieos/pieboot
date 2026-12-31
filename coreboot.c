/* SPDX-License-Identifier: BSD-2-Clause */
#include "coreboot.h"

#define HDR_BYTES       4
#define HDR_TABLE_BYTES 12
#define HDR_TABLE_SUM   16
#define HDR_ENTRIES     20
#define HDR_SIZE        24
#define TAG_FORWARD     0x11
#define TAG_FRAMEBUFFER 0x12
#define FB_BASE         8
#define FB_WIDTH        16
#define FB_HEIGHT       20
#define FB_STRIDE       24
#define FB_BPP          28
#define FB_RED_POS      29
#define FB_RED_SIZE     30
#define FB_GREEN_POS    31
#define FB_GREEN_SIZE   32
#define FB_BLUE_POS     33
#define FB_BLUE_SIZE    34
#define FB_SIZE         35

static uint32_t
le32(const uint8_t *p)
{
	return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint64_t
le64(const uint8_t *p)
{
	return le32(p) | (uint64_t)le32(p + 4) << 32;
}

static uint16_t
checksum(const uint8_t *p, uint32_t size)
{
	uint64_t sum = 0;
	while (size >= 2) {
		sum += p[0] | p[1] << 8;
		p += 2;
		size -= 2;
	}
	if (size) {
		sum += *p;
	}
	while (sum >> 16) {
		sum = (sum & 0xffff) + (sum >> 16);
	}
	return (uint16_t)~sum;
}

static bool
framebuffer(const uint8_t *r, struct cb_framebuffer *fb, const char **why)
{
	fb->base = le64(r + FB_BASE);
	fb->width = le32(r + FB_WIDTH);
	fb->height = le32(r + FB_HEIGHT);
	fb->stride = le32(r + FB_STRIDE);
	fb->bpp = r[FB_BPP];
	if (!fb->width || !fb->height) {
		*why = "the firmware left the display off";
		return false;
	}
	bool rgb888 = r[FB_RED_SIZE] == 8 && r[FB_GREEN_SIZE] == 8 && r[FB_BLUE_SIZE] == 8 && r[FB_GREEN_POS] == 8;
	bool bgrx = r[FB_RED_POS] == 16 && r[FB_BLUE_POS] == 0, rgbx = r[FB_RED_POS] == 0 && r[FB_BLUE_POS] == 16;
	if (fb->bpp != 32 || !rgb888 || !(bgrx || rgbx)) {
		*why = "its framebuffer's pixels are not 8 bits a colour in 32";
		return false;
	}
	if (fb->width < 8 || fb->height < (fb->width >= 1600 ? 32u : 16u)) {
		*why = "its framebuffer is too small for text";
		return false;
	}
	if (fb->width > 16384 || fb->height > 16384 || fb->stride < fb->width * 4 || fb->stride > 131072 ||
	    fb->stride % 4 || fb->base % 4 || fb->base > UINT64_MAX - (uint64_t)fb->stride * fb->height) {
		*why = "its framebuffer record makes no sense";
		return false;
	}
	fb->swapped = rgbx;
	return true;
}

bool
cb_find_framebuffer(const uint8_t *p, size_t size, struct cb_framebuffer *fb, uint64_t *forward, const char **why,
    const char **doubt)
{
	*forward = 0;
	*doubt = NULL;
	*why = "no coreboot table where the device tree says";
	if (size < HDR_SIZE || p[0] != 'L' || p[1] != 'B' || p[2] != 'I' || p[3] != 'O') {
		return false;
	}
	uint32_t header = le32(p + HDR_BYTES), bytes = le32(p + HDR_TABLE_BYTES);
	if (header < HDR_SIZE || header > size || bytes > size - header) {
		*why = "the coreboot table is cut short";
		return false;
	}
	const uint8_t *r = p + header, *first = NULL;
	bool sums = !checksum(p, header) && checksum(r, bytes) == le32(p + HDR_TABLE_SUM);
	uint32_t entries = 0;
	bool whole = true;
	while (bytes) {
		uint32_t tag = bytes < 8 ? 0 : le32(r), len = bytes < 8 ? 0 : le32(r + 4);
		if (len < 8 || len > bytes) {
			whole = false;
			break;
		}
		if (!first && ((tag == TAG_FRAMEBUFFER && len >= FB_SIZE) ||
		    (tag == TAG_FORWARD && len >= 16 && le64(r + 8)))) {
			first = r;
		}
		r += len;
		bytes -= len;
		entries++;
	}
	if (!sums) {
		*doubt = "the coreboot table has a bad checksum";
	} else if (!whole || entries != le32(p + HDR_ENTRIES)) {
		*doubt = "the coreboot table's entry count does not match its records";
	}
	if (first) {
		if (le32(first) == TAG_FRAMEBUFFER) {
			return framebuffer(first, fb, why);
		}
		*forward = le64(first + 8);
		*why = NULL;
		return false;
	}
	*why = whole ? "the coreboot table has no framebuffer record" : "the coreboot table has a bad record";
	return false;
}

static uint64_t
power_of_two(uint32_t v)
{
	uint64_t p = v ? 1 : 0;
	while (p && p * 2 <= v) {
		p *= 2;
	}
	return p;
}

bool
ramoops_console(const struct ramoops_sizes *r, uint64_t *offset, uint64_t *size)
{
	uint64_t record = power_of_two(r->record), console = power_of_two(r->console);
	uint64_t rest = console + power_of_two(r->ftrace) + power_of_two(r->pmsg);
	if (!console || rest > r->size) {
		return false;
	}
	uint64_t records = r->size - rest, n = record ? records / record : 0;
	*offset = n ? n * (records / n & ~1ULL) : 0;
	*size = console;
	return *offset % 4 == 0;
}
