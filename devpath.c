/* SPDX-License-Identifier: BSD-2-Clause */
/* UEFI device paths: UEFI 2.10, 10.3. */

#include "devpath.h"

#define NODE(type, subtype) ((type) << 8 | (subtype))

bool
devpath_own_disk(const uint8_t *path, uint32_t *nsid)
{
	bool partition = false;

	*nsid = 0;
	for (;;) {
		unsigned length = path[2] | path[3] << 8;
		switch (NODE(path[0], path[1])) {
		case NODE(0x7f, 0xff):          /* the end */
			return length == 4;
		case NODE(3, 0x17):             /* NVMe: namespace, EUI-64 */
			if (length != 16 || *nsid || partition) {
				return false;
			}
			*nsid = path[4] | path[5] << 8 | path[6] << 16 | (uint32_t)path[7] << 24;
			if (!*nsid || *nsid == 0xffffffff) {
				return false;
			}
			break;
		case NODE(4, 1):                /* a partition */
			if (length != 42 || partition) {
				return false;
			}
			partition = true;
			break;
		default:
			return false;
		}
		path += length;
	}
}
