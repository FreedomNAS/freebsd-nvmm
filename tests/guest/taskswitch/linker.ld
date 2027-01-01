ENTRY(_start)
SECTIONS
{
	. = 1M;
	.text : { *(.multiboot) *(.text*) *(.rodata*) }
	.data : { *(.data*) }
	.bss : { *(.bss*) *(COMMON) }
	/DISCARD/ : { *(.note*) *(.comment*) *(.eh_frame*) }
}
