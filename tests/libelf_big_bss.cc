/*
 * Copyright (C) 2026 Nadav Har'El
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

// A library with 1 TB of .bss, for tst-elf-reuse-address. The .bss is never
// touched, so loading it only takes 1 TB of addresses, not of memory.

__attribute__((used)) static char big[1UL << 40];

extern "C" int libelf_big_bss_marker()
{
    return 42;
}
