ENTRY(hook_ncmlog_init)

SECTIONS
{
    . = 0x20290000;

    .text : {
        KEEP(*(.entry))
        *(.text .text.*)
        *(.rodata .rodata.*)
        . = ALIGN(4);
    }

    _rx_end = .;

    /DISCARD/ : {
        *(.ARM.exidx* .ARM.extab*)
        *(.comment .note* .eh_frame* .interp .dynamic .dynsym .dynstr .hash .gnu.hash .rel* .got* .plt*)
    }
}

ASSERT(_rx_end <= 0x20298000, "RX code exceeds 32 KiB yunhai cave region");
