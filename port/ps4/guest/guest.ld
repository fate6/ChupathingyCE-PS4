/*
GUEST.LD

Layout of the PS4 guest image (tools/ps4_build.py): x32 code (x86-64
instructions, 32-bit pointers) linked to run at HALO_GUEST_IMAGE_BASE
(port/android/include/halo_android_abi.h), with the image header first. The
host maps the loadable segments at these addresses (port/ps4/host/host_loader.c).
*/

ENTRY(__guest_header)

SECTIONS
{
	. = 0x88000000;
	.guest_header : { KEEP(*(.guest_header)) }
	.text : { *(.text .text.*) }
	.rodata : { *(.rodata .rodata.*) }
	. = ALIGN(0x10000);
	.data : { *(.data .data.*) *(.data.rel.ro .data.rel.ro.*) *(.got) *(.got.plt) }
	.guest_init : {
		__guest_init_start = .;
		KEEP(*(SORT_BY_INIT_PRIORITY(.init_array.*)))
		KEEP(*(.init_array))
		__guest_init_end = .;
	}
	.bss : { *(.bss .bss.*) *(COMMON) }
	. = ALIGN(0x4000);
	__guest_image_end = .;
	/DISCARD/ : { *(.comment) *(.note.*) *(.fini_array .fini_array.*) *(.eh_frame) *(.eh_frame_hdr) }
}
