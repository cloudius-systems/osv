/*
 * Copyright (C) 2026 Greg Burd
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

SECTIONS
{
        /* objcopy -O binary turns this into preboot.bin, the start of
         * loader.img, laid out by section address: .rodata stays in .text so
         * no hole moves the kernel ELF away from image_start + 0x10000, and
         * there is no .data or .bss (scripts/check-efi-stub.sh checks).
         */
        . = 0;
        .text : {
                *(.text)
                *(.text.*)
                *(.rodata)
                *(.rodata.*)
        }

        /DISCARD/ : {
                *(.comment)
                *(.note*)
                *(.eh_frame*)
                *(.interp)
        }
}
