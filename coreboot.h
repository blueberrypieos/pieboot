/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef PIEBOOT_COREBOOT_H
#define PIEBOOT_COREBOOT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct cb_framebuffer {
	uint64_t base;
	uint32_t width, height, stride;
	uint8_t bpp;
	bool swapped;
};

bool cb_find_framebuffer(const uint8_t *p, size_t size, struct cb_framebuffer *fb, uint64_t *forward,
    const char **why, const char **doubt);

struct ramoops_sizes {
	uint64_t size;
	uint32_t record, console, ftrace, pmsg;
};

bool ramoops_console(const struct ramoops_sizes *r, uint64_t *offset, uint64_t *size);

#endif
