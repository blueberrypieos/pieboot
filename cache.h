/* SPDX-License-Identifier: BSD-2-Clause */
/* Work with the caches on (cache.c). */
#ifndef PIEBOOT_CACHE_H
#define PIEBOOT_CACHE_H

#include <stdbool.h>
#include <stdint.h>
#include "place.h"

/*
 * Calls work(arg) with the MMU and the caches on. It may use pieboot's own
 * code and memory, and the n ranges, which must be RAM: nothing else is
 * mapped, so no console, no watchdog and no other device. What it writes is
 * in memory when this returns. false, and work not called, on a CPU or at an
 * exception level this does not do.
 */
bool with_caches(void (*work)(void *arg), void *arg, const struct place_range *ranges, unsigned n);

#endif
