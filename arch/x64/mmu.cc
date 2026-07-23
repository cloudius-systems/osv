/*
 * Copyright (C) 2013 Cloudius Systems, Ltd.
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

#include "arch-cpu.hh"
#include <osv/debug.hh>
#include <osv/sched.hh>
#include <osv/mmu.hh>
#include <osv/irqlock.hh>
#include <osv/interrupt.hh>
#include <osv/migration-lock.hh>
#include <osv/prio.hh>
#include <osv/elf.hh>
#include "exceptions.hh"
#include <algorithm>

void page_fault(exception_frame *ef)
{
    sched::fpu_lock fpu;
    SCOPE_LOCK(fpu);
    sched::exception_guard g;
    auto addr = processor::read_cr2();
    if (fixup_fault(ef)) {
        return;
    }
    auto pc = reinterpret_cast<void*>(ef->rip);
    if (!pc) {
        abort("trying to execute null pointer");
    }
    if (reinterpret_cast<void*>(addr & ~(mmu::page_size - 1)) == elf::missing_symbols_page_addr) {
        abort("trying to execute or access missing symbol");
    }
    // The following code may sleep. So let's verify the fault did not happen
    // when preemption was disabled, or interrupts were disabled.
    assert(sched::preemptable());
    assert(ef->rflags & processor::rflags_if);

    // And since we may sleep, make sure interrupts are enabled.
    DROP_LOCK(irq_lock) { // irq_lock is acquired by HW
        mmu::vm_fault(addr, ef);
    }
}

namespace mmu {

uint8_t phys_bits = max_phys_bits, virt_bits = 52;

void flush_tlb_local() {
    // TODO: we can use page_table_root instead of read_cr3(), can be faster
    // when shadow page tables are used.
    processor::write_cr3(processor::read_cr3());
}

// tlb_flush() does TLB flush on *all* processors, not returning before all
// processors confirm flushing their TLB. This is slow, but necessary for
// correctness so that, for example, after mprotect() returns, no thread on
// no cpu can write to the protected page.
mutex tlb_flush_mutex;
sched::thread_handle tlb_flush_waiter;
std::atomic<int> tlb_flush_pendingconfirms;

inter_processor_interrupt tlb_flush_ipi{IPI_TLB_FLUSH, [] {
        mmu::flush_tlb_local();
        if (tlb_flush_pendingconfirms.fetch_add(-1) == 1) {
            tlb_flush_waiter.wake_from_kernel_or_with_irq_disabled();
        }
}};

static void do_flush_tlb_all(bool lazy)
{
    static std::vector<sched::cpu*> ipis(sched::max_cpus);

    if (sched::cpus.size() <= 1) {
        mmu::flush_tlb_local();
        return;
    }

    SCOPE_LOCK(migration_lock);
    mmu::flush_tlb_local();
    std::lock_guard<mutex> guard(tlb_flush_mutex);
    tlb_flush_waiter.reset(*sched::thread::current());
    int count;
    // When an application thread flushes, a CPU running its idle thread
    // need not flush its TLB at once: it is marked, and flushes before it
    // switches to another thread or takes in a migrating one (see
    // cpu::handle_incoming_wakeups()), so this avoids waking idle CPUs.
    // Every other CPU must flush now, even one that runs a kernel thread:
    // kernel threads do access application memory - netisr, for example,
    // wakes threads through the wait records they keep on their stacks,
    // which are mmap()ed - and must not see it through a stale translation.
    if (lazy && sched::thread::current()->is_app()) {
        auto me = sched::cpu::current();
        // First mark every other cpu, and only after a full barrier check
        // which of them run their idle thread. With the store and exchange in
        // reschedule_from_interrupt(), this ensures that either we see that
        // the cpu left its idle thread, or it sees our mark and flushes;
        // otherwise (on x86, a store can be delayed past a later load) the
        // cpu could run a thread without having flushed its TLB. One barrier
        // for all cpus costs less than a locked store to each one.
        for (auto c : sched::cpus) {
            if (c != me) {
                c->lazy_flush_tlb.store(true, std::memory_order_relaxed);
            }
        }
        std::atomic_thread_fence(std::memory_order_seq_cst);
        ipis.clear();
        std::copy_if(sched::cpus.begin(), sched::cpus.end(), std::back_inserter(ipis),
                [me](sched::cpu* c) {
            if (c == me) {
                return false;
            }
            if (c->running_idle_thread.load(std::memory_order_relaxed)) {
                return false;
            }
            if (!c->lazy_flush_tlb.exchange(false, std::memory_order_relaxed)) {
                return false;
            }
            return true;
        });
        count = ipis.size();
    } else {
        count = sched::cpus.size() - 1;
    }
    tlb_flush_pendingconfirms.store(count);
    if (count == (int)sched::cpus.size() - 1) {
        tlb_flush_ipi.send_allbutself();
    } else {
        for (auto&& c: ipis) {
            tlb_flush_ipi.send(c);
        }
    }
    sched::thread::wait_until([] {
            return tlb_flush_pendingconfirms.load() == 0;
    });
    tlb_flush_waiter.clear();
}

void flush_tlb_all()
{
    do_flush_tlb_all(true);
}

void flush_tlb_all_cpus()
{
    do_flush_tlb_all(false);
}

#if CONF_fork
// The address space each CPU last loaded (its CR3), for flush_tlb_as().
static std::atomic<address_space *> loaded_as[sched::max_cpus];

void note_as_loaded(address_space *as, unsigned cpu)
{
    // Both stores precede the CR3 write, which serializes, so a flusher that
    // changed a PTE before this CPU walks it sees this CPU in the mask.
    loaded_as[cpu].store(as, std::memory_order_seq_cst);
    auto &w = as_cpu_mask(as)[cpu / 64];
    u64 bit = u64(1) << (cpu % 64);
    if (!(w.load(std::memory_order_seq_cst) & bit)) {
        w.fetch_or(bit, std::memory_order_seq_cst);
    }
}

// Flush [va, va + len) of a child address space here, and on each other CPU
// that may hold its entries: those in its mask that still have it loaded.
// OSv uses neither PCID nor global pages, so a CPU that has loaded another
// root since holds none of them; its bit is cleared, then rechecked, because
// it may be switching back meanwhile (note_as_loaded() skips a set bit).
void flush_tlb_as(address_space *as, uintptr_t va, size_t len)
{
    if (as == kernel_address_space()) {
        flush_tlb_all();
        return;
    }
    SCOPE_LOCK(migration_lock);
    if (len > 32 * page_size) {
        flush_tlb_local();
    } else {
        for (uintptr_t p = va; p < va + len; p += page_size) {
            asm volatile("invlpg (%0)" : : "r"(p) : "memory");
        }
    }
    if (sched::cpus.size() <= 1) {
        return;
    }
    std::atomic_thread_fence(std::memory_order_seq_cst);
    unsigned me = sched::cpu::current()->id;
    auto mask = as_cpu_mask(as);
    u64 targets[sched::max_cpus / 64] = {};
    int count = 0;
    for (unsigned w = 0; w < sched::max_cpus / 64; w++) {
        u64 bits = mask[w].load(std::memory_order_seq_cst);
        while (bits) {
            unsigned b = __builtin_ctzll(bits);
            u64 bit = u64(1) << b;
            bits &= bits - 1;
            unsigned c = w * 64 + b;
            if (c == me) {
                continue;
            }
            if (loaded_as[c].load(std::memory_order_seq_cst) != as) {
                mask[w].fetch_and(~bit, std::memory_order_seq_cst);
                if (loaded_as[c].load(std::memory_order_seq_cst) != as) {
                    continue;
                }
                mask[w].fetch_or(bit, std::memory_order_seq_cst);
            }
            targets[w] |= bit;
            count++;
        }
    }
    if (!count) {
        return;
    }
    std::lock_guard<mutex> guard(tlb_flush_mutex);
    tlb_flush_waiter.reset(*sched::thread::current());
    tlb_flush_pendingconfirms.store(count);
    for (unsigned w = 0; w < sched::max_cpus / 64; w++) {
        for (u64 bits = targets[w]; bits; bits &= bits - 1) {
            tlb_flush_ipi.send(sched::cpus[w * 64 + __builtin_ctzll(bits)]);
        }
    }
    sched::thread::wait_until([] {
            return tlb_flush_pendingconfirms.load() == 0;
    });
    tlb_flush_waiter.clear();
}
#endif

static pt_element<4> page_table_root __attribute__((init_priority((int)init_prio::pt_root)));

#if CONF_fork
// Virtual pointer to the current thread's PML4 (child AS's private PML4 when
// running in a forked child, else the kernel PML4).  Defined in core/mmu.cc.
pt_element<4> *current_pt_root();

pt_element<4> *get_root_pt(uintptr_t virt __attribute__((unused))) {
    return current_pt_root();
}

// Virtual pointer to the kernel (AS0) PML4.
pt_element<4> *kernel_pml4() {
    return &page_table_root;
}
#else
pt_element<4> *get_root_pt(uintptr_t virt __attribute__((unused))) {
    return &page_table_root;
}
#endif // CONF_fork

void switch_to_runtime_page_tables()
{
    processor::write_cr3(page_table_root.next_pt_addr());
}

#if CONF_fork
// Physical address of the kernel (AS0) PML4 -- the CR3 value that maps OSv
// text/data + the identity/phys ranges.  Used as the shared base for cloned
// child address spaces and as AS0's pt_root.
phys kernel_pt_root_phys()
{
    return page_table_root.next_pt_addr();
}
#endif // CONF_fork

enum {
    page_fault_prot  = 1ul << 0,
    page_fault_write = 1ul << 1,
    page_fault_user  = 1ul << 2,
    page_fault_rsvd  = 1ul << 3,
    page_fault_insn  = 1ul << 4,
};

bool is_page_fault_insn(unsigned int error_code) {
    return error_code & page_fault_insn;
}

bool is_page_fault_write(unsigned int error_code) {
    return error_code & page_fault_write;
}

bool is_page_fault_rsvd(unsigned int error_code) {
    return error_code & page_fault_rsvd;
}

/* Glauber Costa: if page faults because we are trying to execute code here,
 * we shouldn't be closing the balloon. We should [...] despair.
 * So by checking only for == page_fault_write, we are guaranteed to close
 * the balloon in the next branch - which although still bizarre, at least
 * will give us tracing information that I can rely on for debugging that.
 * (the reason for that is that there are only fixups for memcpy, and memcpy
 * can only be used to read or write).
 * The other bits like present and user should not matter in this case.
 */
bool is_page_fault_write_exclusive(unsigned int error_code) {
    return error_code == page_fault_write;
}

bool is_page_fault_prot_write(unsigned int error_code) {
    return (error_code & (page_fault_write | page_fault_prot)) == (page_fault_write | page_fault_prot);
}

bool fast_sigsegv_check(uintptr_t addr, exception_frame* ef)
{
    if (is_page_fault_rsvd(ef->get_error())) {
        return true;
    }

    struct check_cow : public virt_pte_visitor {
        bool _result = false;
        void pte(pt_element<0> pte) override {
            _result = !pte_is_cow(pte) && !pte.writable();
        }
        void pte(pt_element<1> pte) override {
            // large ptes are never cow yet
        }
    } visitor;

    // if page is present, but write protected without cow bit set
    // it means that this address belong to PROT_READ vma, so no need
    // to search vma to verify permission
    if (is_page_fault_prot_write(ef->get_error())) {
        virt_visit_pte_rcu(addr, visitor);
        return visitor._result;
    }

    return false;
}

// The x86_64 is considered to conform to the von Neumann architecture with unified
// data and instruction caches. Therefore we do not need to do anything as they are always in sync.
void synchronize_cpu_caches(void *v, size_t size) {}
}
