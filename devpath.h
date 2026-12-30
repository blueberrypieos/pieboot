/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef PIEBOOT_DEVPATH_H
#define PIEBOOT_DEVPATH_H

#include <stdbool.h>
#include <stdint.h>

/*
 * Whether path, a UEFI device path from a PCI function on, is one disk or a
 * partition of it that has the function to itself: an NVMe namespace, or the
 * function is the disk. Not a disk on USB, SATA or SCSI, where the function
 * may have others. nsid is the NVMe namespace, or 0.
 */
bool devpath_own_disk(const uint8_t *path, uint32_t *nsid);

#endif
