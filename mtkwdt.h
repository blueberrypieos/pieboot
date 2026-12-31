/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef PIEBOOT_MTKWDT_H
#define PIEBOOT_MTKWDT_H

#include <stdbool.h>
#include <stdint.h>

#define MTKWDT_SECONDS 31

bool mtkwdt_start(uint64_t base);
bool mtkwdt_external(uint64_t base);
void mtkwdt_renew(uint64_t base);
bool mtkwdt_stop(uint64_t base);
#endif
