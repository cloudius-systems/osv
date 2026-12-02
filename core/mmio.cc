/*
 * Copyright (C) 2013 Cloudius Systems, Ltd.
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

#include <osv/types.h>
#include <osv/mmu.hh>
#include <osv/mmio.hh>

using namespace mmu;

// A device that reads memory after an MMIO write (a doorbell) must see every
// earlier store to that memory.  x86 keeps stores in order; arm64 needs a
// barrier to order Normal memory stores before a Device memory store, which
// Linux's writel() also issues.
static inline void mmio_wmb()
{
#ifdef __aarch64__
    asm volatile("dmb oshst" ::: "memory");
#endif
}

void mmio_setb(mmioaddr_t addr, u8 val)
{
    mmio_wmb();
    *reinterpret_cast<volatile u8*>(addr) = val;
}

void mmio_setw(mmioaddr_t addr, u16 val)
{
    mmio_wmb();
    *reinterpret_cast<volatile u16*>(addr) = val;
}

void mmio_setl(mmioaddr_t addr, u32 val)
{
    mmio_wmb();
    *reinterpret_cast<volatile u32*>(addr) = val;
}

void mmio_setq(mmioaddr_t addr, u64 val)
{
    mmio_wmb();
    *reinterpret_cast<volatile u64*>(addr) = val;
}

u8 mmio_getb(mmioaddr_t addr)
{
    return (*reinterpret_cast<volatile u8*>(addr));
}

u16 mmio_getw(mmioaddr_t addr)
{
    return (*reinterpret_cast<volatile u16*>(addr));
}

u32 mmio_getl(mmioaddr_t addr)
{
    return (*reinterpret_cast<volatile u32*>(addr));
}

u64 mmio_getq(mmioaddr_t addr)
{
    return (*reinterpret_cast<volatile u64*>(addr));
}

mmioaddr_t mmio_map(u64 paddr, size_t size_bytes, const char* name)
{
    char* map_to = mmu::phys_mem + paddr;
    linear_map(map_to, paddr, size_bytes, name);
    return map_to;
}

void mmio_unmap(mmioaddr_t addr, size_t size_bytes)
{
    // FIXME: implement
}
