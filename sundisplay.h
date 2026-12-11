/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef PIEBOOT_SUNDISPLAY_H
#define PIEBOOT_SUNDISPLAY_H

#include "fdt.h"
#include "place.h"

bool sun_display_board(const struct fdt *fdt);
bool sun_display(struct fdt *fdt, const char *opts, bool verbose, struct place_range ram,
    const struct place_range *busy, unsigned nbusy, uint64_t *base, uint64_t *size);

#endif
