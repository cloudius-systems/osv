/*
 * Copyright (C) 2014 Huawei Technologies Duesseldorf GmbH
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

#include <osv/mmu.hh>
#include <osv/prio.hh>
#include <osv/sched.hh>
#include <osv/debug.h>
#include <osv/irqlock.hh>
#include <osv/kernel_config_logger_debug.h>

#include "arch-cpu.hh"
#include "exceptions.hh"

#define ACCESS_FLAG_FAULT_LEVEL_3(esr)            ((esr & 0b0111111) == 0x0b) // 0xb = 0b1011 indicates level 3

TRACEPOINT(trace_mmu_vm_access_flag_fault, "addr=%p", void *);

template <typename T>
T* phys_to_virt_cast(mmu::phys pa)
{
    void *virt = mmu::phys_mem + pa;
    return static_cast<T*>(virt);
}

static void handle_access_flag_fault(exception_frame *ef, u64 addr) {
    trace_mmu_vm_access_flag_fault((void*)addr);

    // The access bit of a PTE (Page Table Entry) at level 3 got cleared and we need
    // to set it to handle this page fault. Therefore we need to do a page walk
    // to navigate down to the level 3 and identify relevant PTE.

    // Start with root PTE
    auto root_pt = mmu::get_root_pt(addr);
    auto root_ptep = mmu::hw_ptep<4>::force(root_pt);

    // Identify PTEP (PTE Pointer) at level 0 (the template parameter is reversed)
    // First identify the ptep table at this level
    auto l3_ptep_table = mmu::hw_ptep<3>::force(phys_to_virt_cast<mmu::pt_element<3>>(root_ptep.read().next_pt_addr()));
    // Then access ptep at the index encoded in the virtual address
    auto l3_ptep = l3_ptep_table.at(mmu::pt_index(reinterpret_cast<void*>(addr), 3));

    // Identify PTEP at level 1 (first identify the ptep table and then the relevant ptep)
    auto l2_ptep_table = mmu::hw_ptep<2>::force(phys_to_virt_cast<mmu::pt_element<2>>(l3_ptep.read().next_pt_addr()));
    auto l2_ptep = l2_ptep_table.at(mmu::pt_index(reinterpret_cast<void*>(addr), 2));

    // Identify PTEP at level 2 (first identify the ptep table and then the relevant ptep)
    auto l1_ptep_table = mmu::hw_ptep<1>::force(phys_to_virt_cast<mmu::pt_element<1>>(l2_ptep.read().next_pt_addr()));
    auto l1_ptep = l1_ptep_table.at(mmu::pt_index(reinterpret_cast<void*>(addr), 1));

    // The fault came from a level 3 entry, so this entry was a table when the
    // access faulted.  munmap() or madvise(MADV_DONTNEED) of the whole 2 MiB
    // range empties it meanwhile (see unpopulate), and a new mapping may put a
    // 2 MiB block there.  Then there is no table to follow; the retried access
    // faults again against the new entry.
    auto l1_pte = l1_ptep.read();
    if (!l1_pte.valid() || l1_pte.large()) {
        return;
    }

    // Identify PTEP at level 3 (first identify the ptep table and then the relevant ptep)
    auto l0_ptep_table = mmu::hw_ptep<0>::force(phys_to_virt_cast<mmu::pt_element<0>>(l1_pte.next_pt_addr()));
    auto l0_ptep = l0_ptep_table.at(mmu::pt_index(reinterpret_cast<void*>(addr), 0));

    // Read leaf PTE
    auto leaf_pte = l0_ptep.read();

    // The access faulted on an entry that the MMU finds valid (bit 0 set; a
    // PROT_NONE entry has it clear and the reserved-bit mark set instead).  If
    // the entry is no longer such, another CPU changed it since: clear_pte()
    // emptied it, or mprotect() took all access away.  Leave it alone.  Setting
    // the access flag in an empty entry would make one that the MMU still
    // faults on but that is not empty, which populate() and pagecache::get()
    // take for a mapped page, so the access would fault forever.
    if (!leaf_pte.valid() || leaf_pte.rsvd_bit(0)) {
        return;
    }

    auto new_pte = leaf_pte;
    new_pte.set_accessed(true);
    if (mmu::is_page_fault_write(ef->esr)) {
        new_pte.set_dirty(true);
    }

    // If another CPU changed the entry since it was read here, keep the
    // change: the faulting access is retried against the new entry.
    l0_ptep.compare_exchange(leaf_pte, new_pte);
    mmu::synchronize_page_table_modifications();
}

void page_fault(exception_frame *ef)
{
    sched::fpu_lock fpu;
    SCOPE_LOCK(fpu);
#if CONF_logger_debug
    debug_early_entry("page_fault");
#endif
    u64 addr;
    asm volatile ("mrs %0, far_el1" : "=r"(addr));
#if CONF_logger_debug
    debug_early_u64("faulting address ", (u64)addr);
    debug_early_u64("elr exception ra ", (u64)ef->elr);
#endif

    if (fixup_fault(ef)) {
#if CONF_logger_debug
        debug_early("fixed up with fixup_fault\n");
#endif
        return;
    }

    if (!ef->elr) {
        abort("trying to execute null pointer");
    }

    if (ACCESS_FLAG_FAULT_LEVEL_3(ef->esr)) {
        return handle_access_flag_fault(ef, addr);
    }

    /* vm_fault might sleep, so check that the thread is preemptable,
     * and that interrupts in the saved pstate are enabled.
     * Then enable interrupts for the vm_fault.
     */
    assert(sched::preemptable());
    assert(!(ef->spsr & processor::daif_i));

    DROP_LOCK(irq_lock) {
        mmu::vm_fault(addr, ef);
    }

#if CONF_logger_debug
    debug_early("leaving page_fault()\n");
#endif
}

namespace mmu {

void flush_tlb_all() {
    asm volatile("dsb sy; tlbi vmalle1is; dsb sy; isb;");
}

void flush_tlb_all_cpus() {
    flush_tlb_all();   // the broadcast tlbi already reaches every CPU
}

void flush_tlb_local() {
    asm volatile("dsb sy; tlbi vmalle1; dsb sy; isb;");
}

static pt_element<4> page_table_root[2] __attribute__((init_priority((int)init_prio::pt_root)));
u64 mem_addr;

extern "C" { /* see boot.S */
    extern u64 smpboot_ttbr0;
    extern u64 smpboot_ttbr1;
}

void switch_to_runtime_page_tables()
{
    auto pt_ttbr0 = smpboot_ttbr0 = mmu::page_table_root[0].next_pt_addr();
    auto pt_ttbr1 = smpboot_ttbr1 = mmu::page_table_root[1].next_pt_addr();
    asm volatile("msr ttbr0_el1, %0; isb;" ::"r" (pt_ttbr0));
    asm volatile("msr ttbr1_el1, %0; isb;" ::"r" (pt_ttbr1));
    mmu::flush_tlb_all();
}

pt_element<4> *get_root_pt(uintptr_t virt)
{
    return &page_table_root[virt >> 63];
}

bool is_page_fault_insn(unsigned int esr) {
    unsigned int ec = esr >> 26;
    return ec == 0x20 || ec == 0x21;
}

bool is_page_fault_write(unsigned int esr) {
    unsigned int ec = esr >> 26;
    if ((ec != 0x24 && ec != 0x25) || !(esr & 0x40)) {
        return false;
    }
    // A data abort from a cache maintenance instruction (CM, bit 8) always
    // reports WnR (bit 6), though only DC IVAC needs write permission.  So
    // its translation or access flag fault is a read; an instruction that
    // needs write permission then takes a permission fault, a write.
    // Linux's is_write_abort() treats every cache maintenance abort as a
    // read: EL0 cannot execute DC IVAC, and the kernel never issues it where
    // it could fault.  An OSv application runs at EL1, where DC IVAC is
    // allowed, so a cache maintenance permission fault stays a write here.
    bool cache_maintenance = esr & 0x100;
    bool permission_fault = (esr & 0x3c) == 0x0c;
    return !cache_maintenance || permission_fault;
}

bool is_page_fault_write_exclusive(unsigned int esr) {
    return is_page_fault_write(esr);
}

bool fast_sigsegv_check(uintptr_t addr, exception_frame* ef) {
    return false;
}

void synchronize_cpu_caches(void *v, size_t size) {
    // The aarch64 qualifies as Modified Harvard architecture and defines separate
    // cpu instruction and data caches - I-cache and D-cache. Therefore it is necessary
    // to synchronize both caches by cleaning data cache and invalidating instruction
    // cache after loading code into memory before letting it be executed.
    // For more details of why and when it is necessary please read this excellent article -
    // https://community.arm.com/developer/ip-products/processors/b/processors-ip-blog/posts/caches-and-self-modifying-code
    // or this paper - https://hal.inria.fr/hal-02509910/document.
    //
    // So when OSv dynamic linker, being part of the kernel code, loads pages
    // of executable sections of ELF segments into memory, we need to clean D-cache
    // in order push code (as data) into next cache level (L2) and invalidate
    // the I-cache right before it gets executed.
    //
    // In order to achieve the above we delegate to the __clear_cache builtin.
    // The __clear_cache does following in terms of ARM64 assembly:
    //
    // For each D-cache line in the range (v, v + size):
    //   DC CVAU, Xn ; Clean data cache by virtual address (VA) to PoU
    // DSB ISH       ; Ensure visibility of the data cleaned from cache
    // For each I-cache line in the range (v, v + size):
    //   IC IVAU, Xn ; Invalidate instruction cache by VA to PoU
    // DSB ISH       ; Ensure completion of the invalidations
    // ISB           ; Synchronize the fetched instruction stream
    //
    // Please note that that both DC CVAU and IC CVAU are broadcast to all cores in the
    // same Inner Sharebility domain (which all OSv memory is mapped as) so that all
    // caches in all cores should eventually see and execute same code.
    //
    // For more details about what this built-in does, please read this gcc documentation -
    // https://gcc.gnu.org/onlinedocs/gcc/Other-Builtins.html
    __builtin___clear_cache((char*)v, (char*)(v + size));
}
}
