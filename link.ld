/* SPDX-License-Identifier: BSD-2-Clause */
/* pieboot is linked at 0 as a static PIE and relocates itself (start.S). */
ENTRY(_start)

SECTIONS
{
	. = 0;
	__image_start = .;
	.head : { KEEP(*(.text.head)) }
	/* Two parts, code and data, on pages of their own for UEFI (the PE header in start.S). */
	. = ALIGN(4096);
	__text_start = .;
	.text : { *(.text .text.*) }
	.rodata : { *(.rodata .rodata.*) }
	. = ALIGN(4096);
	__data_start = .;
	.data.rel.ro : { *(.data.rel.ro .data.rel.ro.*) }
	.rela.dyn : {
		__rela_start = .;
		*(.rela .rela.*)
		__rela_end = .;
	}
	.data : { *(.data .data.*) }
	.got : { *(.got .got.*) }
	/* Up to the end of the page in the file too: the PE header counts whole pages. */
	.pad : { . += 4095 - (ABSOLUTE(.) & 4095); BYTE(0) }
	__image_file_end = .;
	.bss (NOLOAD) : {
		__bss_start = .;
		*(.bss .bss.* COMMON)
		. = ALIGN(16);
		__bss_end = .;
	}
	. = ALIGN(4096);
	__image_end = .;

	/* For the PE header. */
	__pe_text_size = ABSOLUTE(__data_start - __text_start);
	__pe_data_size = ABSOLUTE(__image_file_end - __data_start);
	__pe_bss_size = ABSOLUTE(__image_end - __image_file_end);
	__pe_data_vsize = ABSOLUTE(__image_end - __data_start);

	/DISCARD/ : { *(.comment) *(.note .note.*) *(.eh_frame) }
}
