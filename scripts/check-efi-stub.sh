#!/bin/bash
#
# Copyright (C) 2026 Greg Burd
#
# This work is open source software, licensed under the terms of the
# BSD license as described in the LICENSE file in the top-level directory.
#
# Check, at build time, the properties of preboot.elf (the arm64 Image and
# PE/COFF header plus the UEFI stub) that would otherwise only show up as a
# firmware boot that does nothing.  The PE header declares ImageBase 0 and no
# relocations, so an absolute address in the stub would point at the link
# address, not where firmware loaded the image.
#
# --self-test runs every check against input that must fail it, and against
# input that must pass it.

set -u

# The toolchain prefix comes from the environment, as for the main build: it
# is empty for a native build.
cross_prefix="${CROSS_PREFIX:-}"

nm="${cross_prefix}nm"
readelf="${cross_prefix}readelf"

fail() {
    echo "check-efi-stub: FAIL: $*" >&2
    exit 1
}

# 1. No absolute addresses in the stub's object file.  The static link of
#    preboot.elf resolves an R_AARCH64_ABS64/ABS32 against address 0 and
#    leaves no relocation behind, so it is checked on efi-stub.o, where the
#    relocation is still visible.  PC-relative relocations are fine.
check_no_abs_relocs() {
    local f=$1 n
    $readelf -r "$f" > /dev/null 2>&1 || return 1
    n=$($readelf -r "$f" 2>/dev/null | grep -cE 'R_AARCH64_ABS(64|32|16)' || true)
    [ "$n" -eq 0 ] || return 1
    return 0
}

# 2. No .data, .bss or .got: objcopy -O binary lays the image out by section
#    address, so such a section would move the kernel ELF away from
#    image_start + 0x10000, where prestart looks for it, or be lost.
check_no_data_sections() {
    local f=$1 bad
    bad=$($readelf -S "$f" 2>/dev/null |
          grep -oE '\.(data|bss|got|got\.plt|plt|data\.rel\.ro)\b' || true)
    [ -z "$bad" ] || return 1
    return 0
}

# 3. The image starts with "MZ" (the ccmp instruction in preboot.S), or
#    firmware will not load it.
check_mz_magic() {
    local f=$1 magic
    magic=$($readelf -x .text "$f" 2>/dev/null |
            awk '/0x00000000/ {print $2; exit}')
    [ "$magic" = "4d5a40fa" ] || return 1
    return 0
}

# 4. The arm64 Image magic "ARM\x64" is still at offset 0x38, for QEMU
#    -kernel and Firecracker.  It is the fourth word of readelf's 0x30 row.
check_arm64_magic() {
    local f=$1 word
    word=$($readelf -x .text "$f" 2>/dev/null |
           awk '/0x00000030/ {print $4; exit}')
    [ "$word" = "41524d64" ] || return 1
    return 0
}

# 5. The EFI code is at or above 0x1000: "scripts/imgedit.py setargs"
#    writes up to max_cmdline bytes of command line at offset 0x200.
check_efi_code_above_cmdline() {
    local f=$1 addr
    addr=$($nm "$f" 2>/dev/null | awk '/ osv_efi_pe_entry$/ {print $1; exit}')
    [ -n "$addr" ] || return 1
    [ $((0x$addr)) -ge 4096 ] || return 1
    return 0
}

run_checks() {
    local f=$1 o=$2
    check_no_abs_relocs "$o"          || fail "$o has absolute relocations"
    check_no_data_sections "$f"       || fail "$f has a .data/.bss/.got section"
    check_mz_magic "$f"               || fail "$f does not start with MZ (4d5a40fa)"
    check_arm64_magic "$f"            || fail "$f lacks the arm64 Image magic at 0x38"
    check_efi_code_above_cmdline "$f" || fail "osv_efi_pe_entry is below 0x1000, the cmdline window"
}

# Self-test: each check against input built to fail exactly it, then all of
# them against a minimal image that must pass.
self_test() {
    local tmp cc as ld rc=0
    tmp=$(mktemp -d) || return 1
    cc="${cross_prefix}gcc"
    as="${cross_prefix}as"
    ld="${cross_prefix}ld.bfd"

    expect_fail() {
        local name=$1 fn=$2 f=$3
        if $fn "$f"; then
            echo "self-test: FAIL: $name passed on known-bad input"
            rc=1
        else
            echo "self-test: ok: $name rejects known-bad input"
        fi
    }
    expect_pass() {
        local name=$1 fn=$2 f=$3
        if $fn "$f"; then
            echo "self-test: ok: $name accepts known-good input"
        else
            echo "self-test: FAIL: $name rejected known-good input"
            rc=1
        fi
    }

    # Known-bad 1: a global pointer initialised to another symbol's address is
    # the canonical way to get a relocation into an otherwise clean stub.
    cat > "$tmp/relocs.c" <<'EOF'
void target(void) {}
void (*p)(void) = target;
EOF
    $cc -ffreestanding -fpie -c -o "$tmp/relocs.o" "$tmp/relocs.c" 2>/dev/null
    expect_fail "no-abs-relocs" check_no_abs_relocs "$tmp/relocs.o"

    # Known-bad 2: a zero-initialised global lands in .bss.
    cat > "$tmp/bss.c" <<'EOF'
int zeroed[64];
void f(void) { zeroed[0] = 1; }
EOF
    $cc -ffreestanding -fpie -c -o "$tmp/bss.o" "$tmp/bss.c" 2>/dev/null
    expect_fail "no-data-sections" check_no_data_sections "$tmp/bss.o"

    # Known-bad 3 and 4: the real header with the magics deliberately wrong.
    cat > "$tmp/badmagic.S" <<'EOF'
.text
_head:
	b	1f
	.long 0x00080000
	.long 0
	.long 0
	.long 0
	.long 0
	.long 0
	.long 0
	.long 0
	.long 0
	.long 0
	.long 0
	.long 0
	.long 0xdeadbeef	// where "ARM\x64" belongs
	.long 0
1:	ret
EOF
    $as -o "$tmp/badmagic.o" "$tmp/badmagic.S" 2>/dev/null
    $ld -o "$tmp/badmagic.elf" "$tmp/badmagic.o" 2>/dev/null
    expect_fail "mz-magic" check_mz_magic "$tmp/badmagic.elf"
    expect_fail "arm64-magic" check_arm64_magic "$tmp/badmagic.elf"

    # Known-bad 5: the entry symbol inside the command-line window.
    cat > "$tmp/lowentry.S" <<'EOF'
.text
.globl osv_efi_pe_entry
osv_efi_pe_entry:
	ret
EOF
    $as -o "$tmp/lowentry.o" "$tmp/lowentry.S" 2>/dev/null
    printf 'SECTIONS { . = 0x200; .text : { *(.text) } }\n' > "$tmp/low.ld"
    $ld -o "$tmp/lowentry.elf" -T "$tmp/low.ld" "$tmp/lowentry.o" 2>/dev/null
    expect_fail "efi-code-above-cmdline" check_efi_code_above_cmdline "$tmp/lowentry.elf"

    # Known-good: linked the way the real stub is (an unlinked .o always
    # has .data, .bss and relocation sections).
    cat > "$tmp/clean.S" <<'EOF'
.text
_head:
	ccmp	x18, #0, #0xd, pl
	b	1f
	.long 0x00080000
	.long 0
	.long 0
	.long 0
	.long 0
	.long 0
	.long 0
	.long 0
	.long 0
	.long 0
	.long 0
	.long 0
	.byte 0x41
	.byte 0x52
	.byte 0x4d
	.byte 0x64
	.long 0
1:	ret
	.org 0x1000
.globl osv_efi_pe_entry
osv_efi_pe_entry:
	ret
EOF
    $as -o "$tmp/clean.o" "$tmp/clean.S" 2>/dev/null
    printf 'SECTIONS { . = 0; .text : { *(.text) } /DISCARD/ : { *(.eh_frame*) *(.note*) *(.comment) } }\n' > "$tmp/clean.ld"
    $ld -o "$tmp/clean.elf" -T "$tmp/clean.ld" "$tmp/clean.o" 2>/dev/null
    printf 'int f(int x) { return x + 1; }\n' > "$tmp/pic.c"
    $cc -ffreestanding -fpie -c -o "$tmp/pic.o" "$tmp/pic.c" 2>/dev/null
    expect_pass "no-abs-relocs" check_no_abs_relocs "$tmp/pic.o"
    expect_pass "no-data-sections" check_no_data_sections "$tmp/clean.elf"
    expect_pass "mz-magic" check_mz_magic "$tmp/clean.elf"
    expect_pass "arm64-magic" check_arm64_magic "$tmp/clean.elf"
    expect_pass "efi-code-above-cmdline" check_efi_code_above_cmdline "$tmp/clean.elf"

    rm -f "$tmp"/*
    rmdir "$tmp"
    return $rc
}

if [ "${1:-}" = "--self-test" ]; then
    self_test
    exit $?
fi

elf="${1:-}" obj="${2:-}"
[ -n "$elf" ] && [ -n "$obj" ] || {
    echo "usage: [CROSS_PREFIX=...] $0 preboot.elf efi-stub.o" >&2
    echo "       [CROSS_PREFIX=...] $0 --self-test" >&2
    exit 2
}
run_checks "$elf" "$obj"
