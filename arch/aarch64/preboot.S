/*
 * Copyright (C) 2014 Huawei Technologies Duesseldorf GmbH
 *
 * Copyright (C) 2026 Greg Burd
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

image_start = .
cmdline_addr = . + 0x200 // 512 bytes after start of image
target = . + 0x10000     // start of the ELF in physical memory

.text
.align 16

_head:
	/* The image is both an arm64 Image (Documentation/arm64/booting.rst in
	 * Linux: a branch at 0, the load offset at 0x08, the image size at
	 * 0x10, the "ARM\x64" magic at 0x38, entered at 0 with x0 = DTB) and a
	 * PE/COFF EFI application ("MZ" at 0, the PE header offset at 0x3c),
	 * as Linux's arm64 Image is.  The first instruction is a no-op whose
	 * encoding starts with "MZ"; 0x3c was a reserved Image field.  So QEMU
	 * -kernel, Firecracker and UEFI firmware all boot the same file.
	 */
	ccmp	x18, #0, #0xd, pl	// "MZ@." to a PE loader, a no-op to us
	b	prestart		// Image entry, x0 = DTB
	.long 0x00080000	// image load offset
	.long 0x00000000
	.long 0			// image size will be populated by Makefile
	.long 0
	.long 0			// unused informative flags, Xen/QEMU
	.long 0			//    image loaders ignore this field
	.long 0			// reserved
	.long 0			// reserved
	.long 0			// reserved
	.long 0			// reserved
	.long 0			// reserved
	.long 0			// reserved
	.byte 0x41		// magic number, "ARM\x64"
	.byte 0x52
	.byte 0x4d
	.byte 0x64
	.long pe_header - _head	// PE header offset, per PE/COFF

	/* PE/COFF headers.  The size fields are filled in by
	 * "scripts/imgedit.py setsize_aarch64" once the kernel ELF is appended.
	 * Headers, code base and the one section all start at file offset
	 * 0x1000 at RVA 0x1000, so the file maps one to one into memory and
	 * prestart still finds the kernel ELF at image_start + 0x10000.
	 */
	.align 3
pe_header:
	.ascii "PE"
	.short 0
coff_header:
	.short 0xaa64			// IMAGE_FILE_MACHINE_ARM64
	.short 1			// NumberOfSections
	.long 0				// TimeDateStamp
	.long 0				// PointerToSymbolTable
	.long 0				// NumberOfSymbols
	.short section_table - optional_header	// SizeOfOptionalHeader
	.short 0x0206			// EXECUTABLE_IMAGE | LINE_NUMS_STRIPPED
					//   | DEBUG_STRIPPED
optional_header:
	.short 0x020b			// PE32+
	.byte 0x02			// MajorLinkerVersion
	.byte 0x14			// MinorLinkerVersion
	.long 0				// SizeOfCode              (imgedit)
	.long 0				// SizeOfInitializedData
	.long 0				// SizeOfUninitializedData
	.long osv_efi_pe_entry - _head	// AddressOfEntryPoint
	.long 0x1000			// BaseOfCode
	/* PE32+ has no BaseOfData field. */

extra_header_fields:
	.quad 0				// ImageBase, 0 = load anywhere
	.long 0x1000			// SectionAlignment
	.long 0x200			// FileAlignment
	.short 0			// MajorOperatingSystemVersion
	.short 0			// MinorOperatingSystemVersion
	.short 0			// MajorImageVersion
	.short 0			// MinorImageVersion
	.short 0			// MajorSubsystemVersion
	.short 0			// MinorSubsystemVersion
	.long 0				// Win32VersionValue

	.long 0				// SizeOfImage             (imgedit)
	.long 0x1000			// SizeOfHeaders
	.long 0				// CheckSum
	.short 10			// Subsystem: EFI application
	.short 0			// DllCharacteristics
	.quad 0				// SizeOfStackReserve
	.quad 0				// SizeOfStackCommit
	.quad 0				// SizeOfHeapReserve
	.quad 0				// SizeOfHeapCommit
	.long 0				// LoaderFlags
	.long 6				// NumberOfRvaAndSizes

	.quad 0				// ExportTable
	.quad 0				// ImportTable
	.quad 0				// ResourceTable
	.quad 0				// ExceptionTable
	.quad 0				// CertificationTable
	.quad 0				// BaseRelocationTable

section_table:
	/* One section for the stub and the kernel ELF.  No .reloc: the stub
	 * has no relocations (scripts/check-efi-stub.sh) and ImageBase is 0.
	 */
	.ascii ".text\0\0\0"
	.long 0				// VirtualSize             (imgedit)
	.long 0x1000			// VirtualAddress
	.long 0				// SizeOfRawData           (imgedit)
	.long 0x1000			// PointerToRawData
	.long 0				// PointerToRelocations
	.long 0				// PointerToLineNumbers
	.short 0			// NumberOfRelocations
	.short 0			// NumberOfLineNumbers
	.long 0xe0000020		// CODE | EXECUTE | READ | WRITE
					//   (the kernel ELF's data lives in
					//    this section too)

	/* 112 bytes of PE32+ optional header plus 6 data directories. */
	.if (section_table - optional_header) != 160
	.err	// SizeOfOptionalHeader is not 112 + 6*8; see the comment above
	.endif

.globl prestart
.hidden prestart
prestart:
        mov     x5, x0     /* save device tree blob physical addr */
        adr     x4, cmdline_addr
        adr     x3, target /* elf header start */

        // load virtual address of the entry point from ELF header + 24 into x0
        ldr     w0, [x3, #24]
        ldr     w1, [x3, #28]
        orr     x0, x0, x1, LSL #32

        // calculate offset of elf entry point in physical memory relative to image_start
        and     x0, x0, #0x1fffff // offset in 2MB segment
        sub     x0, x0, #0x80000  // subtract the image load offset (see "image load offset" in the _head section above)

        // add the offset calculated above to the physical address of image_start
        adr     x1, image_start   // fetch physical address of the image_start
        add     x0, x0, x1        // add entry point offset to the image_start address

        // jump to elf entry point address in physical memory
        br      x0

	/* "scripts/imgedit.py setargs" writes up to max_cmdline bytes of
	 * command line at offset 0x200: prestart must end below it (.org
	 * cannot move backwards, so the assembler refuses otherwise), and the
	 * EFI code starts at 0x1000, which is also BaseOfCode.
	 */
	.org 0x200
	.org 0x1000

/* ------------------------------------------------------------------ *
 * UEFI entry path
 * ------------------------------------------------------------------ */
.globl osv_efi_pe_entry
.hidden osv_efi_pe_entry
.type osv_efi_pe_entry, "function"
osv_efi_pe_entry:
	/* Entered from firmware with x0 = image handle, x1 = system table,
	 * the MMU and caches on, at EL1 or EL2.  The image's own load address
	 * is taken PC-relatively, since the image is not relocated.
	 */
	stp	x29, x30, [sp, #-16]!
	mov	x29, sp
	adrp	x2, _head
	add	x2, x2, #:lo12:_head
	bl	osv_efi_main
	/* Reached only if the stub declined to boot: return its status. */
	ldp	x29, x30, [sp], #16
	ret

/* void osv_efi_enter_kernel(u64 image_base, u64 dtb, u64 image_size)
 *
 * Called after ExitBootServices.  Enters the relocated image the way an arm64
 * Image loader does: MMU and caches off, x0 = DTB, at the EL the firmware
 * gave us (start_elf drops from EL2 to EL1 itself).  Never returns.
 */
.globl osv_efi_enter_kernel
.hidden osv_efi_enter_kernel
.type osv_efi_enter_kernel, "function"
osv_efi_enter_kernel:
	mov	x19, x0			// image base
	mov	x20, x1			// dtb
	mov	x21, x2			// image size

	/* Clean the copied image, the DTB and the code from 0: to 3:, which
	 * runs with the MMU off, to the Point of Coherency: with the caches
	 * off, loads and instruction fetches read memory, not the cache.
	 */
	mov	x0, x19
	add	x1, x19, x21
	bl	dcache_clean_poc
	mov	x0, x20
	add	x1, x20, #0x10000	// the DTB buffer the stub filled
	bl	dcache_clean_poc
	adr	x0, 0f
	adr	x1, 3f
	bl	dcache_clean_poc
	dsb	sy
0:	mrs	x0, currentel
	ubfx	x0, x0, #2, #2
	cmp	x0, #2
	b.ne	1f
	mrs	x0, sctlr_el2
	bic	x0, x0, #(1 << 0)	// M: MMU off
	bic	x0, x0, #(1 << 2)	// C: D-cache off
	bic	x0, x0, #(1 << 12)	// I: I-cache off
	msr	sctlr_el2, x0
	b	2f
1:	mrs	x0, sctlr_el1
	bic	x0, x0, #(1 << 0)
	bic	x0, x0, #(1 << 2)
	bic	x0, x0, #(1 << 12)
	msr	sctlr_el1, x0
2:	isb
	ic	iallu
	dsb	nsh
	isb
	mov	x0, x20
	mov	x1, xzr
	mov	x2, xzr
	mov	x3, xzr
	br	x19
3:

/* Clean and invalidate [x0, x1) to the Point of Coherency.  Clobbers x0-x3. */
dcache_clean_poc:
	mrs	x3, ctr_el0
	ubfx	x3, x3, #16, #4		// DminLine: log2 of words per line
	mov	x2, #4
	lsl	x2, x2, x3		// line size in bytes
	sub	x3, x2, #1
	bic	x0, x0, x3
1:	dc	civac, x0
	add	x0, x0, x2
	cmp	x0, x1
	b.lo	1b
	ret
