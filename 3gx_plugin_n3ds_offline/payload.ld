OUTPUT_FORMAT("elf32-littlearm", "elf32-bigarm", "elf32-littlearm")
OUTPUT_ARCH(arm)

SECTIONS
{
	. = PAYLOAD_BASE;
	PROVIDE(__payload_load_addr = .);

	.payload_header : ALIGN(4)
	{
		KEEP(*(.payload_header))
	}

	.text ALIGN(4) :
	{
		*(.text)
		*(.text.*)
		*(.glue_7)
		*(.glue_7t)
		*(.stub)
		*(.gnu.warning)
		*(.gnu.linkonce.t*)
		. = ALIGN(4);
	}

	.rodata ALIGN(4) :
	{
		*(.rodata)
		*(.roda)
		*(.rodata.*)
		*all.rodata*(*)
		*(.gnu.linkonce.r*)
		. = ALIGN(4);
	}

	.ARM.extab : { *(.ARM.extab* .gnu.linkonce.armextab.*) }
	__exidx_start = .;
	.ARM.exidx : { *(.ARM.exidx* .gnu.linkonce.armexidx.*) }
	__exidx_end = .;

	.data ALIGN(4) :
	{
		*(.data)
		*(.data.*)
		*(.gnu.linkonce.d*)
		. = ALIGN(4);
	}

	.init_array ALIGN(4) :
	{
		PROVIDE(__payload_init_array_start = .);
		KEEP(*(SORT(.init_array.*)))
		KEEP(*(.init_array))
		PROVIDE(__payload_init_array_end = .);
	}

	. = ALIGN(4);
	PROVIDE(__payload_image_size = . - __payload_load_addr);

	PROVIDE(__payload_bss_start = .);
	.bss ALIGN(4) (NOLOAD) :
	{
		*(.dynbss)
		*(.bss)
		*(.bss.*)
		*(.gnu.linkonce.b*)
		*(COMMON)
		. = ALIGN(4);
	}
	PROVIDE(__payload_bss_end = .);

	/DISCARD/ : { *(.group .comment .note .fini_array .fini_array.*) }
}
