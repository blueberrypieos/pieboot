/* SPDX-License-Identifier: BSD-2-Clause */
/* The parts of the UEFI specification that efi.c uses, version 2.10. */
#ifndef PIEBOOT_EFI_H
#define PIEBOOT_EFI_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef uint64_t efi_status;
typedef void *efi_handle;
typedef uint16_t efi_char;

#define EFI_SUCCESS             0ULL
#define EFI_ERR(n)              (0x8000000000000000ULL | (n))
#define EFI_LOAD_ERROR          EFI_ERR(1)
#define EFI_BUFFER_TOO_SMALL    EFI_ERR(5)
#define EFI_NOT_FOUND           EFI_ERR(14)

struct efi_guid {
	uint32_t a;
	uint16_t b, c;
	uint8_t d[8];
};

#define EFI_LOADED_IMAGE_GUID \
	{ 0x5b1b31a1, 0x9562, 0x11d2, { 0x8e, 0x3f, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b } }
#define EFI_SIMPLE_FS_GUID \
	{ 0x964e5b22, 0x6459, 0x11d2, { 0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b } }
#define EFI_GOP_GUID \
	{ 0x9042a9de, 0x23dc, 0x4a38, { 0x96, 0xfb, 0x7a, 0xde, 0xd0, 0x80, 0x51, 0x6a } }
#define EFI_DTB_TABLE_GUID \
	{ 0xb1b621d5, 0xf19c, 0x41a5, { 0x83, 0x0b, 0xd9, 0x15, 0x2c, 0x69, 0xaa, 0xe0 } }
#define EFI_FILE_INFO_GUID \
	{ 0x09576e92, 0x6d3f, 0x11d2, { 0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b } }

#define EFI_ACPI_20_GUID \
	{ 0x8868e871, 0xe4f1, 0x11d3, { 0xbc, 0x22, 0x00, 0x80, 0xc7, 0x3c, 0x88, 0x81 } }
#define EFI_SMBIOS_GUID \
	{ 0xeb9d2d31, 0x2d88, 0x11d3, { 0x9a, 0x16, 0x00, 0x90, 0x27, 0x3f, 0xc1, 0x4d } }
#define EFI_SMBIOS3_GUID \
	{ 0xf2fd1544, 0x9794, 0x4a2c, { 0x99, 0x2e, 0xe5, 0xbb, 0xcf, 0x20, 0xe3, 0x94 } }
#define EFI_RNG_GUID \
	{ 0x3152bca5, 0xeade, 0x433d, { 0x86, 0x2e, 0xc0, 0x1c, 0xdc, 0x29, 0x1f, 0x44 } }
#define EFI_DEVICE_PATH_GUID \
	{ 0x09576e91, 0x6d3f, 0x11d2, { 0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b } }
#define EFI_PCI_IO_GUID \
	{ 0x4cf5b200, 0x68b8, 0x4ca5, { 0x9e, 0xec, 0xb2, 0x3e, 0x3f, 0x50, 0x02, 0x9a } }
#define EFI_PCI_ROOT_BRIDGE_IO_GUID \
	{ 0x2f707ebb, 0x4a1a, 0x11d4, { 0x9a, 0x38, 0x00, 0x90, 0x27, 0x3f, 0xc1, 0x4d } }

struct efi_text_out {
	void *reset;
	efi_status (*output_string)(struct efi_text_out *, const efi_char *);
	/* More, unused. */
};

enum { EFI_LOADER_CODE = 1, EFI_LOADER_DATA = 2, EFI_CONVENTIONAL_MEMORY = 7, EFI_ACPI_RECLAIM = 9 };
enum { EFI_ALLOCATE_ANY, EFI_ALLOCATE_MAX, EFI_ALLOCATE_ADDRESS };
enum { EFI_BY_PROTOCOL = 2 };

struct efi_memory_descriptor {
	uint32_t type, pad;
	uint64_t physical_start, virtual_start, pages, attribute;
};

struct efi_table_header {
	uint64_t signature;
	uint32_t revision, size, crc32, reserved;
};

struct efi_boot_services {
	struct efi_table_header hdr;
	void *raise_tpl, *restore_tpl;
	efi_status (*allocate_pages)(int how, int type, size_t pages, uint64_t *address);
	efi_status (*free_pages)(uint64_t address, size_t pages);
	efi_status (*get_memory_map)(size_t *size, void *map, size_t *key, size_t *desc_size, uint32_t *version);
	efi_status (*allocate_pool)(int type, size_t size, void **buffer);
	efi_status (*free_pool)(void *buffer);
	void *create_event, *set_timer, *wait_for_event, *signal_event, *close_event, *check_event;
	void *install_protocol, *reinstall_protocol, *uninstall_protocol;
	efi_status (*handle_protocol)(efi_handle, const struct efi_guid *, void **interface);
	void *reserved, *register_protocol_notify, *locate_handle;
	/* The nearest handle with the protocol, and what is left of the path below it. */
	efi_status (*locate_device_path)(const struct efi_guid *, const uint8_t **path, efi_handle *);
	void *install_configuration_table;
	void *load_image, *start_image, *exit, *unload_image;
	efi_status (*exit_boot_services)(efi_handle image, size_t key);
	void *get_next_monotonic_count;
	efi_status (*stall)(size_t microseconds);
	efi_status (*set_watchdog_timer)(size_t timeout, uint64_t code, size_t size, efi_char *data);
	void *connect_controller, *disconnect_controller;
	void *open_protocol, *close_protocol, *open_protocol_information;
	void *protocols_per_handle;
	efi_status (*locate_handle_buffer)(int how, const struct efi_guid *, void *key, size_t *count,
	    efi_handle **handles);
	efi_status (*locate_protocol)(const struct efi_guid *, void *registration, void **interface);
	/* More, unused. */
};

struct efi_runtime_services {
	struct efi_table_header hdr;
	void *get_time, *set_time, *get_wakeup_time, *set_wakeup_time;
	void *set_virtual_address_map, *convert_pointer;
	void *get_variable, *get_next_variable_name, *set_variable, *get_next_high_monotonic_count;
	void (*reset_system)(int type, efi_status status, size_t size, const void *data);
	/* More, unused. */
};
enum { EFI_RESET_COLD };

struct efi_system_table {
	struct efi_table_header hdr;
	efi_char *vendor;
	uint32_t revision;
	efi_handle con_in_handle;
	void *con_in;
	efi_handle con_out_handle;
	struct efi_text_out *con_out;
	efi_handle std_err_handle;
	void *std_err;
	struct efi_runtime_services *runtime;
	struct efi_boot_services *boot;
	size_t ntables;
	struct {
		struct efi_guid guid;
		void *table;
	} *tables;
};

struct efi_loaded_image {
	uint32_t revision;
	efi_handle parent;
	struct efi_system_table *system;
	efi_handle device;
	/* More, unused. */
};

struct efi_file {
	uint64_t revision;
	efi_status (*open)(struct efi_file *, struct efi_file **out, const efi_char *name, uint64_t mode,
	    uint64_t attributes);
	efi_status (*close)(struct efi_file *);
	efi_status (*delete)(struct efi_file *);        /* also closes it */
	efi_status (*read)(struct efi_file *, size_t *size, void *buffer);
	void *write, *get_position;
	efi_status (*set_position)(struct efi_file *, uint64_t);
	efi_status (*get_info)(struct efi_file *, const struct efi_guid *, size_t *size, void *buffer);
	/* More, unused. */
};
#define EFI_FILE_READ           1ULL
#define EFI_FILE_WRITE          2ULL
#define EFI_FILE_DIRECTORY      0x10ULL

struct efi_file_info {
	uint64_t size, file_size, physical_size;
	uint8_t times[48];
	uint64_t attribute;
	efi_char name[];
};

struct efi_simple_fs {
	uint64_t revision;
	efi_status (*open_volume)(struct efi_simple_fs *, struct efi_file **root);
};

enum { EFI_PIXEL_RGBX, EFI_PIXEL_BGRX };

struct efi_gop {
	void *query_mode, *set_mode, *blt;
	struct {
		uint32_t max_mode, mode;
		struct {
			uint32_t version, width, height, format;
			uint32_t masks[4];
			uint32_t pixels_per_line;
		} *info;
		size_t info_size;
		uint64_t fb_base;
		size_t fb_size;
	} *mode;
};

struct efi_rng {
	void *get_info;
	efi_status (*get_rng)(struct efi_rng *, const struct efi_guid *algorithm, size_t size, uint8_t *out);
};

/* Width 2 is 32 bits; an address is register | function << 8 | device << 16 | bus << 24. */
struct efi_pci_root {
	efi_handle parent;
	void *poll_mem, *poll_io, *mem_read, *mem_write, *io_read, *io_write;
	efi_status (*pci_read)(struct efi_pci_root *, int width, uint64_t address, size_t count, void *buffer);
	efi_status (*pci_write)(struct efi_pci_root *, int width, uint64_t address, size_t count, void *buffer);
	void *copy_mem, *map, *unmap, *allocate_buffer, *free_buffer, *flush, *get_attributes, *set_attributes;
	efi_status (*configuration)(struct efi_pci_root *, void **resources);
	uint32_t segment;
};

/* A PCI function that has a driver of the firmware's. */
struct efi_pci {
	void *poll_mem, *poll_io, *mem_read, *mem_write, *io_read, *io_write, *pci_read, *pci_write;
	void *copy_mem, *map, *unmap, *allocate_buffer, *free_buffer, *flush;
	efi_status (*get_location)(struct efi_pci *, size_t *segment, size_t *bus, size_t *device, size_t *function);
	/* More, unused. */
};

_Static_assert(offsetof(struct efi_boot_services, handle_protocol) == 152, "EFI_BOOT_SERVICES");
_Static_assert(offsetof(struct efi_boot_services, locate_device_path) == 184, "EFI_BOOT_SERVICES");
_Static_assert(offsetof(struct efi_pci, get_location) == 112, "EFI_PCI_IO_PROTOCOL");
_Static_assert(offsetof(struct efi_boot_services, exit_boot_services) == 232, "EFI_BOOT_SERVICES");
_Static_assert(offsetof(struct efi_boot_services, locate_handle_buffer) == 312, "EFI_BOOT_SERVICES");
_Static_assert(offsetof(struct efi_boot_services, locate_protocol) == 320, "EFI_BOOT_SERVICES");
_Static_assert(offsetof(struct efi_runtime_services, reset_system) == 104, "EFI_RUNTIME_SERVICES");
_Static_assert(offsetof(struct efi_pci_root, segment) == 144, "EFI_PCI_ROOT_BRIDGE_IO_PROTOCOL");
_Static_assert(offsetof(struct efi_system_table, con_out) == 64, "EFI_SYSTEM_TABLE");
_Static_assert(offsetof(struct efi_system_table, tables) == 112, "EFI_SYSTEM_TABLE");
_Static_assert(offsetof(struct efi_file, delete) == 24, "EFI_FILE_PROTOCOL");
_Static_assert(offsetof(struct efi_file_info, name) == 80, "EFI_FILE_INFO");

#endif
