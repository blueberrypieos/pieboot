/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef PIEBOOT_MTKOVL_H
#define PIEBOOT_MTKOVL_H

#include <stdint.h>

#define MTKOVL_LAYERS 4

uint64_t mtkovl_address(uint64_t base, uint32_t width, uint32_t height, uint32_t stride);

void mtkovl_resume(uint64_t base);
void mtk_gpio_high(uint64_t base, uint32_t pins);

#endif
