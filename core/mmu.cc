/*
 * Copyright (C) 2013 Cloudius Systems, Ltd.
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

#include <osv/mmu.hh>
#include <osv/stack_window.hh>
#include <osv/mempool.hh>
#include <osv/sched.hh>
#include "processor.hh"
#include <osv/debug.hh>
#include "exceptions.hh"
#include <string.h>
#include <unistd.h>
#include <iterator>
#include "libc/signal.hh"
#include <osv/align.hh>
#include <osv/ilog2.hh>
#include <osv/prio.hh>
#include <safe-ptr.hh>
#include "fs/vfs/vfs.h"
#include <osv/error.h>
#include <sys/mman.h>
#include <osv/trace.hh>
#include <stack>
#include <fs/fs.hh>
#include <osv/file.h>
#include "dump.hh"
#include <osv/rcu.hh>
#if CONF_fork
#include <osv/rcu-hashtable.hh>
#endif
#include <osv/rwlock.h>
#include <algorithm>
#include <numeric>
#include <set>
#include <vector>
#include <unordered_map>

#include <osv/kernel_config_memory_debug.h>
#include <osv/kernel_config_lazy_stack.h>
#include <osv/kernel_config_lazy_stack_invariant.h>
#include <osv/kernel_config_memory_jvm_balloon.h>
#include <osv/pagecache.hh>
#include <osv/kernel_config_fork.h>
#if CONF_fork
#include <osv/fork_arena.hh>
#include <osv/cow_count.hh>
#endif

// FIXME: Without this pragma, we get a lot of warnings that I don't know
// how to explain or fix. For now, let's just ignore them :-(
#pragma GCC diagnostic ignored "-Wstringop-overflow"

extern void* elf_start;
extern size_t elf_size;

extern const char text_start[], text_end[];

namespace mmu {

#if CONF_lazy_stack
// We need to ensure that lazy stack is populated deeply enough (2 pages)
// for all the cases when the vma_list_mutex is taken for write to prevent
// page faults triggered on stack. The page-fault handling logic would
// attempt to take same vma_list_mutex fo read and end up with a deadlock.
#define PREVENT_STACK_PAGE_FAULT \
    arch::ensure_next_two_stack_pages();
#else
#define PREVENT_STACK_PAGE_FAULT
#endif

struct vma_range_compare {
    bool operator()(const vma_range& a, const vma_range& b) const {
        return a.start() < b.start();
    }
};

//Set of all vma ranges - both linear and non-linear ones
typedef std::set<vma_range, vma_range_compare> vma_range_set_type;
__attribute__((init_priority((int)init_prio::vma_range_set)))
vma_range_set_type vma_range_set;
rwlock_t vma_range_set_mutex;

struct linear_vma_compare {
    bool operator()(const linear_vma* a, const linear_vma* b) const {
        return a->_virt_addr < b->_virt_addr;
    }
};

__attribute__((init_priority((int)init_prio::linear_vma_set)))
std::set<linear_vma*, linear_vma_compare> linear_vma_set;
rwlock_t linear_vma_set_mutex;

namespace bi = boost::intrusive;

class vma_compare {
public:
    bool operator ()(const vma& a, const vma& b) const {
        return a.addr() < b.addr();
    }
};

constexpr uintptr_t lower_vma_limit = 0x0;
constexpr uintptr_t upper_vma_limit = 0x400000000000;

typedef boost::intrusive::set<vma,
                              bi::compare<vma_compare>,
                              bi::member_hook<vma,
                                              bi::set_member_hook<>,
                                              &vma::_vma_list_hook>,
                              bi::optimize_size<true>
                              > vma_list_base;

struct vma_list_type : vma_list_base {
    // The edge markers are inserted into `into` (defaults to the global
    // vma_range_set / mutex).  A fork child's private vma_list points `into`
    // at the child's OWN range set so the child's edges never pollute the
    // global set (see clone_address_space / address_space child ctor).
    vma_list_type(vma_range_set_type *into = &vma_range_set,
                  rwlock_t *into_mutex = &vma_range_set_mutex) {
        // insert markers for the edges of allocatable area
        // simplifies searches
        auto lower_edge = new anon_vma(addr_range(lower_vma_limit, lower_vma_limit), 0, 0);
        insert(*lower_edge);
        auto upper_edge = new anon_vma(addr_range(upper_vma_limit, upper_vma_limit), 0, 0);
        insert(*upper_edge);

        WITH_LOCK(into_mutex->for_write()) {
            into->insert(vma_range(lower_edge));
            into->insert(vma_range(upper_edge));
        }
    }
};

__attribute__((init_priority((int)init_prio::vma_list)))
vma_list_type vma_list;

// protects vma list and page table modifications.
// anything that may add, remove, split vma, zaps pte or changes pte permission
// should hold the lock for write
rwlock_t vma_list_mutex;

#if CONF_fork
// -----------------------------------------------------------------------------
// Stage 2 fork: per-process address space object.
//
// An address_space bundles a page-table root (PML4) with its own vma_list.
// "AS0" (kernel_as) aliases the pre-existing global vma_list / vma_list_mutex
// and uses the arch page_table_root, so existing behaviour is unchanged: the
// kernel and the initial application run in AS0.
//
// A child address_space (clone_address_space, for fork) owns a private PML4
// whose *kernel half* (the PML4 slots that map OSv text/data and the
// identity/phys ranges) is shared with AS0, while its *application half* is a
// COW clone of the parent's page tables.  It also owns a private vma_list that
// is a structural copy of the parent's.
//
// PML4 slot layout on x86-64 (each slot spans 512 GB):
//   slot 0        : OSv kernel text/data (mapped at ~1 GB) -- SHARED
//   slots 1..127  : application VMA space (ELF at slot 32, mmap at slot 64) -- PRIVATE (COW)
//   slots 128..511: kernel identity / phys / mempool / debug maps -- SHARED
// Only slots 1..127 are cloned per child; the rest are shared by copying the
// parent's PML4 entries (pointing at the same lower-level tables).
constexpr unsigned pml4_app_first = 1;
constexpr unsigned pml4_app_last = 127;   // inclusive

struct address_space {
    vma_list_type *vmas;      // AS0: aliases global vma_list; child: owns_vmas
    rwlock_t *vmas_mutex;     // AS0: aliases global vma_list_mutex
    // Per-AS set of vma ranges used by the allocation path (find_hole etc.).
    // AS0 aliases the global vma_range_set / mutex; a child owns private ones
    // (owned_ranges/owned_ranges_mutex) so its post-fork mmap picks a hole from
    // -- and inserts into -- its OWN address space, not the global set.
    vma_range_set_type *ranges;   // AS0: aliases global vma_range_set
    rwlock_t *ranges_mutex;       // AS0: aliases global vma_range_set_mutex
    // Synthetic top-level entry (mirrors the arch page_table_root): its
    // next_pt_addr() is the physical address of this AS's PML4 page.  The page
    // table walk starts here via get_root_pt() (see map_range).  Null for AS0
    // (which uses the arch page_table_root).
    pt_element<4> *top;       // -> &_top for a child; nullptr for AS0
    pt_element<4> _top;       // storage for the synthetic entry (child only)
    phys pt_root;             // phys of PML4 page (CR3 value); 0 == arch root
    bool is_kernel;
    // The fork heap arena's per-process state (core/fork_arena.cc), created
    // on this address space's first arena allocation and freed with it.
    std::atomic<void*> fork_arena_state{nullptr};
    // CPUs that may hold TLB entries of this AS (see flush_tlb_as()).
    std::atomic<u64> cpu_mask[sched::max_cpus / 64] = {};
    // Lifetime (see as_hold() in mmu.hh).  users: threads in this AS plus
    // callers keeping its memory mapped; the last one retires it.  refs: the
    // object, one for the fork bookkeeping and one dropped at retirement.
    std::atomic<long> users{0};
    std::atomic<long> refs{2};

    // Storage owned by a child AS.
    std::unique_ptr<vma_list_type> owned_vmas;
    std::unique_ptr<rwlock_t> owned_mutex;
    std::unique_ptr<vma_range_set_type> owned_ranges;
    std::unique_ptr<rwlock_t> owned_ranges_mutex;

    // AS0 constructor: alias the globals.
    address_space(vma_list_type *l, rwlock_t *m, phys root, bool kernel)
        : vmas(l), vmas_mutex(m), ranges(&vma_range_set),
          ranges_mutex(&vma_range_set_mutex), top(nullptr), pt_root(root),
          is_kernel(kernel) {}

    // Child constructor: owns a fresh vma_list, mutex and PML4 page.  The
    // synthetic top entry points at the child PML4 (phys pml4_page_phys).
    address_space(phys pml4_page_phys)
        : pt_root(pml4_page_phys), is_kernel(false)
        , owned_mutex(new rwlock_t())
        , owned_ranges(new vma_range_set_type())
        , owned_ranges_mutex(new rwlock_t())
    {
        // The child's private vma_list must insert its edge markers into the
        // child's OWN range set, not the global one -- so build owned_ranges
        // first and hand it to the vma_list ctor.
        ranges = owned_ranges.get();
        ranges_mutex = owned_ranges_mutex.get();
        owned_vmas.reset(new vma_list_type(ranges, ranges_mutex));
        _top = make_intermediate_pte(hw_ptep<4>::force(&_top), pml4_page_phys);
        top = &_top;
        vmas = owned_vmas.get();
        vmas_mutex = owned_mutex.get();
    }
};

// AS0: kernel + initial application.  Aliases the global vma_list.  pt_root is
// filled in lazily (0 means "arch page_table_root", see pt_root_phys()).
__attribute__((init_priority((int)init_prio::vma_list)))
address_space kernel_as{&vma_list, &vma_list_mutex, 0, true};

address_space *kernel_address_space()
{
    return &kernel_as;
}

std::atomic<void*>& fork_arena_state(address_space *as)
{
    return as->fork_arena_state;
}

// The address space the current thread runs in: a fork child's private AS, or
// AS0 (kernel_as) for the kernel and the non-fork initial application.  The
// allocation/query path (find_hole, allocate, evacuate, protect, ...) resolves
// its vma_list / vma_range_set through this, so a fork child's post-fork mmap
// lands in -- and its later faults resolve against -- the child's OWN address
// space.  For AS0 the accessors below alias the global vma_list / vma_range_set,
// so the heavily-tested non-fork path is unchanged.
address_space *current_address_space()
{
    auto t = sched::thread::current();
    if (t) {
        auto as = t->address_space();
        if (as) {
            return as;
        }
    }
    return &kernel_as;
}

// Per-AS accessors used by the allocation/query path.  In a CONF_fork build
// they resolve to the current thread's address space; AS0 aliases the globals.
static inline vma_list_type &cur_vma_list()
{
    return *current_address_space()->vmas;
}
static inline rwlock_t &cur_vma_list_mutex()
{
    return *current_address_space()->vmas_mutex;
}
static inline vma_range_set_type &cur_vma_range_set()
{
    return *current_address_space()->ranges;
}
static inline rwlock_t &cur_vma_range_set_mutex()
{
    return *current_address_space()->ranges_mutex;
}

// Arch hook: physical address of the kernel PML4 (CR3 value for AS0).
phys kernel_pt_root_phys();
// Arch hook: virtual pointer to the kernel PML4 (for cloning kernel slots).
pt_element<4> *kernel_pml4();

std::atomic<u64> *as_cpu_mask(address_space *as)
{
    return as->cpu_mask;
}

phys pt_root_phys(address_space *as)
{
    if (as->pt_root) {
        return as->pt_root;
    }
    // AS0 (or any AS with pt_root not yet cached): the arch kernel root.
    return kernel_pt_root_phys();
}

// The PML4 (virtual pointer) that the current thread's page-table walks should
// use.  Returns the child AS's private PML4 when the current thread runs in a
// child address space, else the kernel PML4 (AS0).  Called from get_root_pt().
pt_element<4> *current_pt_root()
{
    auto t = sched::thread::current();
    if (t) {
        auto as = t->address_space();
        if (as && as->top) {
            return as->top;
        }
    }
    return kernel_pml4();
}

// --- fork COW page-table clone --------------------------------------------
//
// Number of live fork-child address spaces.  A wait_record placed on a SHARED
// kernel condvar/mutex is a stack local; with per-child same-VA private stacks,
// that stack VA resolves to DIFFERENT physical pages in different address
// spaces, so a thread in one AS that walks the queue and dereferences another
// thread's stack-resident wait_record reads the wrong page.  When any child AS
// is live, ANY thread's wait_record can be dereferenced cross-AS (the parent's
// by a child, a child's by the parent), so wait_records must come from the
// identity-mapped kernel heap (same VA->phys in every AS) -- see
// fork_child_needs_heap_wait_record() and include/osv/wait_record.hh.
std::atomic<int> live_child_address_spaces{0};

// Recursively clone the child's copy of an application-range subtree of the
// parent's page table, level by level, marking most private 4K leaf pages
// copy-on-write.
//
// IMPORTANT (OSv has no user/kernel stack split): OSv runs kernel code on the
// SAME stack the application uses.  A context switch (switch_to) writes to that
// stack with interrupts disabled, and OSv forbids page faults in that context.
// So we must NOT copy-on-write-protect any *stack* page -- write-protecting the
// running thread's live stack would fault the very next stack push with irqs
// off (assert(preemptable()) in page_fault).  The child already runs on its
// own private copied stack (see fork_thread), so stack pages are simply shared
// writable.  MAP_SHARED pages are likewise shared writable (sharing preserved).
// These "share, don't COW" address ranges are passed in via cow_share_ranges.
struct cow_range { uintptr_t start, end; };
static const std::vector<cow_range> *cow_share_ranges;
// Ranges (the FORKING thread's live stack) that must be PRIVATIZED into the
// child: fresh private physical pages that byte-copy the parent's page, mapped
// at the SAME VA in the child, writable and NOT COW (OSv runs kernel code with
// irqs off on the app stack, so a COW write-fault there is illegal) and NOT
// shared (so the child owns its stack and frees it on teardown).  This is what
// lets the child resume on the parent's exact rsp/rbp (same-VA stack) while
// having private stack memory -- see arch/x64/fork.cc.
static const std::vector<cow_range> *cow_privatize_ranges;

// Sorted, coalesced, disjoint views of the two range sets above.
//
// WHY: addr_is_shared()/addr_is_privatize() are called ONCE PER LEAF PTE by
// clone_pt_level0, and each was a LINEAR scan of its range vector.
// cow_share_ranges holds one entry per MAP_SHARED/stack vma PLUS one per LIVE
// THREAD (see the with_all_threads loop in clone_address_space).  OSv pins ~2
// threads per CPU (idle_thread, page_pool_l1_<id>) and a server app adds one or
// more per connection, so the scan length grows with both vCPU count and
// workload concurrency, making the whole clone walk O(PTEs x threads).  Sorting
// once per fork and binary searching makes it O(PTEs x log threads).
//
// CORRECTNESS: only HOW the "is this VA in the set?" predicate is computed
// changes -- not which VAs are selected, no PTE value, no lock, and no flush
// semantics.  Coalescing touching/overlapping ranges preserves the predicate
// exactly, since the union of the intervals is what the linear scan tested.
// Half-open [start, end) throughout, matching the original comparison
// (va >= start && va < end).
//
// SCOPE/LIFETIME: identical to the cow_share_ranges/cow_privatize_ranges
// pointers these cache -- written only by a thread inside clone_address_space
// between publishing and clearing those pointers, under the parent's
// vmas_mutex->for_write().  So this adds no new cross-thread sharing.  Kept
// static so their capacity is reused across forks: clear() preserves it, so
// steady-state rebuilds do not allocate (fewer allocations under the write lock
// than the existing per-fork push_back growth already performs).
static std::vector<cow_range> cow_share_sorted;
static std::vector<cow_range> cow_privatize_sorted;
// Held by clone_address_space() while it uses any of the above.
static mutex clone_ranges_lock;

// Memo of the last range that matched, per set.  A pure-function cache: a hit
// returns exactly what the search would have returned, a miss falls through to
// it.  This is what removes the dominant remaining per-PTE cost, because the
// clone walk ascends VAs and a single large range (e.g. a multi-GB MAP_SHARED
// segment) covers millions of consecutive PTEs.  start > end encodes "invalid".
static cow_range memo_share{1, 0};
static cow_range memo_privatize{1, 0};

// The part of the share ranges whose frames fork does not count (see the
// share branch of clone_pt_level0): OSv-allocated thread stacks (mmap_stack
// vmas) and the fork-shared module ranges.  Same lifetime and lock as the
// sorted views above.
static const std::vector<cow_range> *cow_nocount_ranges;
static std::vector<cow_range> cow_nocount_sorted;
static cow_range memo_nocount{1, 0};

static void build_sorted_ranges(const std::vector<cow_range> *src,
                                std::vector<cow_range> &dst)
{
    // The range sets are changing, so both memos are stale.
    memo_share = cow_range{1, 0};
    memo_privatize = cow_range{1, 0};
    memo_nocount = cow_range{1, 0};
    dst.clear();
    if (!src || src->empty()) return;
    dst.reserve(src->size());
    for (auto &r : *src) {
        if (r.end > r.start) dst.push_back(r);
    }
    std::sort(dst.begin(), dst.end(),
              [](const cow_range &a, const cow_range &b) {
                  return a.start < b.start;
              });
    // Coalesce overlapping/adjacent ranges so the result is strictly ordered
    // and disjoint, which is what makes the binary search below exact.
    size_t w = 0;
    for (size_t i = 1; i < dst.size(); i++) {
        if (dst[i].start <= dst[w].end) {
            if (dst[i].end > dst[w].end) dst[w].end = dst[i].end;
        } else {
            dst[++w] = dst[i];
        }
    }
    dst.resize(dst.empty() ? 0 : w + 1);
}

// The same predicate as the linear scan, in O(log n) on a sorted+disjoint set.
static inline bool sorted_ranges_contain(const std::vector<cow_range> &v,
                                         uintptr_t va, cow_range &memo)
{
    if (va >= memo.start && va < memo.end) return true;
    // First range with start > va; the only candidate is the one before it.
    auto it = std::upper_bound(v.begin(), v.end(), va,
                               [](uintptr_t a, const cow_range &r) {
                                   return a < r.start;
                               });
    if (it == v.begin()) return false;
    --it;
    if (va >= it->start && va < it->end) {
        memo = *it;
        return true;
    }
    return false;
}

// ---- fork: writable segments of in-app-slot kernel modules -----------------
//
// libsolaris.so (the OpenZFS kernel module) is loaded into the COW-cloned
// application VA slot (slot 32), not the shared kernel slots.  Its writable
// .data/.bss therefore diverge per fork child under COW -- but they hold GLOBAL
// ZFS state that BOTH a forked app thread (calling into ZFS) and AS0 ZFS kernel
// threads (txg_sync, dp_sync_taskq, block completion) must see identically:
// buf_hash_table (the ARC hash table pointer + mask), arc_anon / arc_mru /
// arc_mfu state, the dbuf hash, arc_stats, etc.  A child inserting an
// arc_buf_hdr into buf_hash_table.ht_table[] writes its private COW copy; the
// AS0 sync thread then reads an empty table and NULL-derefs in buf_hash_remove.
// So these ranges must be SHARED (mapped verbatim, never COW) across every fork
// address space, exactly like the kernel .data.  The ELF loader records each
// such writable module segment here (see elf.cc load_segment).  Fixed after
// load (libsolaris.so is mlocked and never unloaded), so this list is
// append-only and read lock-free during clone_address_space.
static std::vector<cow_range> fork_shared_module_ranges;
static mutex fork_shared_module_lock;


// A private page that fork makes copy-on-write is mapped by several address
// spaces at once.  cow_extra[pfn] counts its mappers beyond the first, so the
// last one to write or drop the frame keeps or frees it.  Without the count a
// COW write fault always copied and nothing ever freed the original, which
// leaked every page a parent wrote after each fork once the child was gone.
// Allocated at the first fork; frames outside it are never freed (the old
// behaviour).
static std::atomic<std::atomic<uint32_t> *> cow_extra{nullptr};
static size_t cow_extra_n;
static uintptr_t phys_mem_end;
static mutex cow_extra_lock;

static void cow_extra_init()
{
    if (cow_extra.load(std::memory_order_acquire)) {
        return;
    }
    SCOPE_LOCK(cow_extra_lock);
    if (cow_extra.load(std::memory_order_relaxed)) {
        return;
    }
    size_t n = phys_mem_end >> page_size_shift;
    size_t bytes = align_up(n * sizeof(std::atomic<uint32_t>), page_size);
    void *p = memory::alloc_phys_contiguous_aligned(bytes, page_size);
    memset(p, 0, bytes);
    cow_extra_n = n;
    cow_extra.store(static_cast<std::atomic<uint32_t> *>(p), std::memory_order_release);
}

static std::atomic<uint32_t> *cow_count(phys pa)
{
    auto t = cow_extra.load(std::memory_order_acquire);
    size_t pfn = pa >> page_size_shift;
    return (t && pfn < cow_extra_n) ? &t[pfn] : nullptr;
}

// A fork added a mapper of a COW frame.  Every free of a counted frame
// happens at zero, so a fresh frame starts at zero; a count left too high
// keeps the frame allocated until reboot; it never frees a frame in use.
static void cow_get(phys pa)
{
    auto c = cow_count(pa);
    if (c) {
        cow_count_add(*c);
    }
}

// Drop one mapper of a COW frame.  Returns true if another address space
// still maps it, false if the caller was the last and now owns the frame.
static bool cow_put(phys pa)
{
    auto c = cow_count(pa);
    if (!c) {
        return true;
    }
    return cow_count_drop(*c);
}

// The frame of a plain private leaf (neither COW, pte_shared nor page cache)
// is about to be freed by the one address space that maps it writable.  A
// fork may have counted a child's pte_shared mapping of it (a thread stack:
// see clone_pt_level0), and those counts are never dropped, so clear what is
// left; a frame must reach the allocator with no mappers counted, or its next
// owner can never free it.
static void cow_forget(phys pa)
{
    auto c = cow_count(pa);
    if (c) {
        c->store(0, std::memory_order_release);
    }
}

static bool addr_is_shared(uintptr_t va)
{
    if (!cow_share_ranges) return false;
    return sorted_ranges_contain(cow_share_sorted, va, memo_share);
}

static bool addr_is_privatize(uintptr_t va)
{
    if (!cow_privatize_ranges) return false;
    return sorted_ranges_contain(cow_privatize_sorted, va, memo_privatize);
}

static bool addr_is_nocount(uintptr_t va)
{
    if (!cow_nocount_ranges) return false;
    return sorted_ranges_contain(cow_nocount_sorted, va, memo_nocount);
}

// The parent's vma list while clone_address_space() walks its page tables,
// under the same lock and lifetime as cow_share_ranges.
static vma_list_type *cow_parent_vmas;
static bool parent_vma_writable(uintptr_t va); // defined below

// True if every address in [start, end) lies in one share range and none in a
// privatize range, so the per-leaf range tests below would all give the same
// answer for a page table covering it.
static bool range_wholly_shared(uintptr_t start, uintptr_t end)
{
    if (!addr_is_shared(start) || end > memo_share.end) {
        return false;
    }
    for (auto &r : cow_privatize_sorted) {
        if (r.start < end && start < r.end) {
            return false;
        }
    }
    return true;
}

// A leaf a fork already shares and that the clone below would copy unchanged
// into both tables: a writable frame owned by its file or the shared-anon
// registry (pte_shared), neither COW nor page cache.
static bool pte_plain_shared(pt_element<0> pte)
{
    return pte.writable() && pte.sw_bit(pte_shared) && !pte_is_cow(pte) &&
           !pte.sw_bit(pte_pagecache);
}

// A leaf the parent maps copy-on-write at @ppte is about to be shared with a
// fork child: it lies in a share range (a user-supplied thread stack that an
// earlier fork saw as private memory).  Make the parent map a frame it alone
// owns, with the COW bit clear, and return that PTE.  If another address
// space may still map the frame (its count is above zero, or the leaf is
// tagged pte_shared: a frame of a file, or a nested child's copy of another
// address space's stack frame), the parent takes a private copy, as its own
// write fault would; clearing COW in place instead would let the parent's
// later writes reach that other mapper.  The caller holds the parent's vma
// lock for write, so no fork can add a mapper meanwhile.
static pt_element<0> cow_break_for_share(pt_element<0> *ppte)
{
    pt_element<0> pte = *ppte;
    bool file_owned = pte.sw_bit(pte_shared);
    auto c = cow_count(pte.addr());
    if (!file_owned && c && c->load(std::memory_order_acquire) == 0) {
        return pte_mark_cow(pte, false);
    }
    void *old = phys_to_virt(pte.addr());
    void *priv = memory::alloc_page();
    memcpy(priv, old, page_size);
    pt_element<0> npte = pte_mark_cow(pte, false);
    npte.set_sw_bit(pte_shared, false);
    npte.set_addr(virt_to_phys(priv), false);
    // Other parent threads keep running and may hold a TLB entry for the old
    // frame.  Once the parent's mapping is dropped the other mapper may write
    // that frame in place, or free it, so install the copy and flush before
    // the drop, on every CPU now (the lazy flush_tlb_all() lets a CPU running
    // its idle thread flush at its next switch, and a freed frame must not
    // stay reachable from any).
    // A leaf pays this once: from then on the parent owns its frame and later
    // forks share it as it is.
    *ppte = npte;
    flush_tlb_all_cpus();
    if (!file_owned && !cow_put(pte.addr())) {
        // The other mappers dropped the frame while we copied it.
        memory::free_page(old);
    }
    return npte;
}

// The parent must hold vma_list_mutex for write while this runs.  base_virt is
// the virtual address that leaf entry 0 of this PT maps.
static void clone_pt_level0(pt_element<0> *parent_pt, pt_element<0> *child_pt,
                            uintptr_t base_virt)
{
    // Most of a forking server's leaves are in its shared memory, and after
    // its first fork each of them is plain shared, for which the
    // addr_is_shared() case below writes the parent's PTE back as it was and
    // copies it to the child.  When the range tests cannot differ within this
    // table, copy those directly and leave the rest to the per-leaf cases.
    bool shared = range_wholly_shared(base_virt, base_virt + huge_page_size);
    for (unsigned i = 0; i < pte_per_page; i++) {
        pt_element<0> ppte = parent_pt[i];
        if (ppte.empty()) {
            child_pt[i] = make_empty_pte<0>();
            continue;
        }
        if (shared && pte_plain_shared(ppte)) {
            child_pt[i] = ppte;
            continue;
        }
        uintptr_t va = base_virt + (uintptr_t)i * page_size;
        if (ppte.sw_bit(pte_pagecache)) {
            // A page-cache page (already read-only/COW for a private mapping,
            // or a MAP_SHARED write-cache page): the child maps it as the
            // parent does, and the page cache learns of the child's slot after
            // the walk (see child_pagecache_mappings).  Never make it
            // writable here: writes must reach the page cache through a fault.
            child_pt[i] = ppte;
        } else if (addr_is_privatize(va)) {
            // Forking thread's live stack: give the child its OWN physical
            // page (byte-copy of the parent's), mapped at the SAME VA, plain
            // writable (no COW bit, no shared bit).  The parent's PTE is left
            // untouched -- only the child diverges -- so the parent keeps
            // writing its own stack with irqs off and never faults, and the
            // child owns/frees this page on address-space teardown.
            void *child_page = memory::alloc_page();
            memcpy(child_page, phys_to_virt(ppte.addr()), page_size);
            pt_element<0> pv = ppte;
            if (pte_is_cow(pv)) {
                pv = pte_mark_cow(pv, false);
            }
            pv.set_writable(true);
            pv.set_addr(virt_to_phys(child_page), false);
            child_pt[i] = pv;
        } else if (addr_is_shared(va)) {
            // Stack / MAP_SHARED page: must stay genuinely shared in both
            // parent and child (never COW), so both sides see each other's
            // writes to the same phys page.  A COW bit here is left from an
            // earlier fork that found the page outside every share range (a
            // user-supplied thread stack, say): clear it, and let the vma's
            // protection decide whether the page is writable again.  Any other
            // leaf keeps the parent's write permission, so a read-only shared
            // mapping stays read-only on both sides.  Tag the child's copy
            // pte_shared so teardown does not free the jointly-owned frame.
            pt_element<0> sh = ppte;
            if (pte_is_cow(sh)) {
                sh = cow_break_for_share(&parent_pt[i]);
                sh.set_writable(parent_vma_writable(va));
            }
            // Count the child's mapping of a process frame whether or not it
            // was COW, and never drop it (teardown skips pte_shared leaves).
            // If a later fork no longer finds this address in a shared range
            // (a user-supplied thread stack that has since exited), the frame
            // becomes COW there, and the count must not miss this child.  A
            // frame the parent already tags pte_shared belongs to its file or
            // to the shared-anon registry, never to the fork paths: skip it.
            // So is a frame that can never become COW while it is mapped: an
            // mmap_stack vma (an OSv-allocated thread stack) is in the share
            // ranges for as long as it exists, and its munmap frees the frame.
            // A fork-shared module range stays in its list once added, even
            // when its memory is unmapped (a large ZFS allocation), so every
            // later fork shares that address and its frame never becomes COW.
            // Counting those would only add one per fork that nothing drops.
            if (!sh.sw_bit(pte_shared) && !addr_is_nocount(va)) {
                cow_get(sh.addr());
            }
            parent_pt[i] = sh;
            sh.set_sw_bit(pte_shared, true);
            child_pt[i] = sh;
        } else if (ppte.sw_bit(pte_shared)) {
            // A frame that belongs to its file (a MAP_PRIVATE mapping of a shm
            // or io_uring object, tagged by the file's map_page()): each side
            // copies it on its first write, but it is the file's to free, so
            // it is not counted and the fork paths never free it or write it
            // in place.  A frame some other address space owns jointly, or a
            // read-only one, is shared as-is.
            if (ppte.writable() || pte_is_cow(ppte)) {
                pt_element<0> cow = pte_mark_cow(ppte, true);
                parent_pt[i] = cow;
                child_pt[i] = cow;
            } else {
                child_pt[i] = ppte;
            }
        } else if (ppte.writable() && !pte_is_cow(ppte)) {
            // Private writable page: make it COW (write-protect + cow bit) in
            // BOTH parent and child.
            pt_element<0> cow = pte_mark_cow(ppte, true);
            parent_pt[i] = cow;
            child_pt[i] = cow;
            cow_get(ppte.addr());
        } else {
            // Read-only or already-COW private page: share the frame and count
            // the child as a mapper, so whichever side drops it last frees it.
            // A read-only page shared uncounted was freed by the parent's
            // munmap (or the child's) while the other side still mapped it.
            // Marking it COW keeps it read-only; a write to it is refused by
            // the vma's permission before the COW path could copy it.
            pt_element<0> cow = pte_mark_cow(ppte, true);
            parent_pt[i] = cow;
            child_pt[i] = cow;
            cow_get(ppte.addr());
        }
    }
}

// clone_pt_level<N> for N in 1..2, carrying base_virt so leaf pages can be
// tested against the share-ranges.  (gnu++14: no if constexpr, so explicit
// specialization.)
template<int N> void split_large_page(hw_ptep<N> ptep); // defined below
template<> void split_large_page(hw_ptep<1> ptep);      // defined below
template<int N>
static void clone_pt_level(pt_element<N> *parent_pt, pt_element<N> *child_pt,
                           uintptr_t base_virt);

template<>
void clone_pt_level<1>(pt_element<1> *parent_pt, pt_element<1> *child_pt,
                       uintptr_t base_virt)
{
    // Level 1 (PD): each entry spans 2 MB.
    const uintptr_t step = (uintptr_t)page_size * pte_per_page; // 2 MB
    for (unsigned i = 0; i < pte_per_page; i++) {
        pt_element<1> ppte = parent_pt[i];
        if (ppte.empty()) { child_pt[i] = make_empty_pte<1>(); continue; }
        if (ppte.large()) {
            // Never share a 2 MB page: split it to 4 K in the PARENT in place,
            // then fall through to the normal 4 K clone path, which makes the
            // per-page decision (private -> counted COW, MAP_SHARED -> stays
            // shared).  A writable one shared as-is would let the child's
            // writes reach the parent.  A read-only one would leave the child
            // mapping a frame nothing counts it on, and it would keep teardown
            // from treating every 2 MB leaf in a child as one the child
            // faulted in itself (see free_child_large_pages).
            // Cost: one 4 K page table per split page.
            split_large_page(hw_ptep<1>::force(&parent_pt[i]));
            ppte = parent_pt[i]; // re-read: now a non-large intermediate pte
        }
        void *child_sub = memory::alloc_page();
        memset(child_sub, 0, page_size);
        auto parent_sub = phys_cast<pt_element<0>>(ppte.next_pt_addr());
        clone_pt_level0(parent_sub, static_cast<pt_element<0>*>(child_sub),
                        base_virt + (uintptr_t)i * step);
        pt_element<1> cpte = ppte;
        cpte.set_addr(virt_to_phys(child_sub), false);
        child_pt[i] = cpte;
    }
}

template<>
void clone_pt_level<2>(pt_element<2> *parent_pt, pt_element<2> *child_pt,
                       uintptr_t base_virt)
{
    // Level 2 (PDPT): each entry spans 1 GB.
    const uintptr_t step = (uintptr_t)page_size * pte_per_page * pte_per_page; // 1 GB
    for (unsigned i = 0; i < pte_per_page; i++) {
        pt_element<2> ppte = parent_pt[i];
        if (ppte.empty()) { child_pt[i] = make_empty_pte<2>(); continue; }
        if (ppte.large()) { child_pt[i] = ppte; continue; }
        void *child_sub = memory::alloc_page();
        memset(child_sub, 0, page_size);
        auto parent_sub = phys_cast<pt_element<1>>(ppte.next_pt_addr());
        clone_pt_level<1>(parent_sub, static_cast<pt_element<1>*>(child_sub),
                          base_virt + (uintptr_t)i * step);
        pt_element<2> cpte = ppte;
        cpte.set_addr(virt_to_phys(child_sub), false);
        child_pt[i] = cpte;
    }
}

// Register a writable segment of an in-app-slot kernel module (libsolaris.so)
// to be SHARED (not COW) across fork children -- see fork_shared_module_ranges.
void add_fork_shared_module_range(uintptr_t start, uintptr_t end)
{
    SCOPE_LOCK(fork_shared_module_lock);
    fork_shared_module_ranges.push_back({start, end});
}

static pt_element<0> *walk_to_leaf(uintptr_t addr, unsigned &i0_out);

// Visit the 4K leaf PTEs of [start, end) in a fork child's page table (not the
// current thread's), skipping unmapped and large ranges.
template<typename F>
static void for_each_child_leaf(address_space *as, uintptr_t start,
                                uintptr_t end, F f)
{
    auto pml4 = phys_cast<pt_element<3>>(as->top->next_pt_addr());
    uintptr_t va = start;
    while (va < end) {
        void *v = reinterpret_cast<void*>(va);
        pt_element<3> e3 = pml4[pt_index(v, 3)];
        if (e3.empty() || e3.large()) {
            va = align_down(va, uintptr_t(1) << 39) + (uintptr_t(1) << 39);
            continue;
        }
        pt_element<2> e2 = phys_cast<pt_element<2>>(e3.next_pt_addr())[pt_index(v, 2)];
        if (e2.empty() || e2.large()) {
            va = align_down(va, uintptr_t(1) << 30) + (uintptr_t(1) << 30);
            continue;
        }
        pt_element<1> e1 = phys_cast<pt_element<1>>(e2.next_pt_addr())[pt_index(v, 1)];
        if (e1.empty() || e1.large()) {
            va = align_down(va, huge_page_size) + huge_page_size;
            continue;
        }
        auto pt = phys_cast<pt_element<0>>(e1.next_pt_addr());
        f(va, hw_ptep<0>::force(&pt[pt_index(v, 0)]));
        va += page_size;
    }
}

// For each file vma of a fork child, hand the page-cache leaves of its range
// (pte_pagecache) to @op (pagecache::inherit_mappings or release_mappings),
// one call per vma.
static void child_pagecache_mappings(address_space *as,
        void (*op)(dev_t, ino_t, const off_t *, hw_ptep<0> *, unsigned))
{
    std::vector<off_t> offs;
    std::vector<hw_ptep<0>> pteps;
    for (auto &v : *as->vmas) {
        auto *fv = dynamic_cast<file_vma *>(&v);
        if (!fv) {
            continue;
        }
        offs.clear();
        pteps.clear();
        for_each_child_leaf(as, v.start(), v.end(), [&] (uintptr_t va, hw_ptep<0> ptep) {
            if (ptep.read().sw_bit(pte_pagecache)) {
                offs.push_back(fv->offset() + (va - v.start()));
                pteps.push_back(ptep);
            }
        });
        if (!pteps.empty()) {
            op(fv->file_dev_id(), fv->file_inode(), offs.data(), pteps.data(),
               pteps.size());
        }
    }
}

address_space *clone_address_space(address_space *parent)
{
    // Force every allocation done while cloning (the child's anon_vma copies,
    // any std::vector growth) onto the identity kernel heap.  We hold the
    // parent's vmas_mutex for_write below; an arena allocation that faulted a
    // fresh arena page would re-enter the vma fault path and deadlock on that
    // same mutex (and give the child a COW-private copy of kernel vma
    // bookkeeping).  This is the malloc-during-fork recursion trap.
    fork_arena::kernel_heap_scope kh;
    cow_extra_init();
    // The parent's actual PML4 page (array of 512 level-3 entries).
    phys parent_pml4_phys = parent->top ? parent->top->next_pt_addr()
                                        : kernel_pt_root_phys();
    auto parent_pml4 = phys_cast<pt_element<3>>(parent_pml4_phys);

    // Allocate the child's PML4 page.
    void *child_pml4_page = memory::alloc_page();
    memset(child_pml4_page, 0, page_size);
    auto child_pml4 = static_cast<pt_element<3>*>(child_pml4_page);

    // Pre-reserve the child address_space object BEFORE taking vmas_mutex.
    // Allocating under the write-locked vmas_mutex is unsafe once the fork
    // arena is active: the identity malloc pool may need a refill that wants
    // to schedule the page-pool fill thread, but nothing can make progress
    // while this thread holds vmas_mutex for write -- a fork-time malloc
    // deadlock.  Doing every kernel allocation up front (pre-reserve) is the
    // documented cure for the malloc-during-fork trap.
    auto child = new address_space(virt_to_phys(child_pml4_page));

    // Snapshot of the parent's private VMAs, filled under the lock and turned
    // into the child's anon_vma copies AFTER the lock is released (so no malloc
    // runs under vmas_mutex).  Reserve generous capacity up front so the vector
    // never reallocates (mallocs) while the lock is held.
    // Snapshot carries the file identity too, so a file-backed vma (e.g. the
    // ELF loader's .text) is rebuilt AFTER the lock as a file_vma bound to the
    // SAME file + offset -- preserving #1456's wild-branch fix without calling
    // the allocating file()->mmap() under vmas_mutex (illegal with the arena
    // active).  `file` is null for anonymous vmas; the held fileref keeps the
    // file alive across the lock release and is dropped when `snap` dies.
    struct vma_snap { uintptr_t start, end; unsigned perm, flags;
                      fileref file; f_offset foffset; };
    std::vector<vma_snap> snap;
    // Pre-grown share/privatize range vectors: filled under the lock but never
    // reallocated there (all growth malloc happens up front, before the lock).
    std::vector<cow_range> share_ranges;
    std::vector<cow_range> privatize_ranges;
    std::vector<cow_range> nocount_ranges;
    {
        size_t threads = sched::thread::numthreads();
        SCOPE_LOCK(parent->vmas_mutex->for_read());
        size_t n = 0;
        for (auto &v : *parent->vmas) { if (v.size()) n++; }
        snap.reserve(n + 8);
        // share_ranges holds MAP_SHARED/stack vmas + every live thread's stack;
        // reserve room for all vmas plus all threads so it never reallocates.
        share_ranges.reserve(n + threads + 16 + fork_shared_module_ranges.size());
        privatize_ranges.reserve(4);
        nocount_ranges.reserve(n + fork_shared_module_ranges.size());
    }

    // Share every kernel PML4 slot (0 and 128..511) by copying the parent's
    // entry verbatim (points at the same lower-level tables).  Clone only the
    // application slots (1..127) so their PTEs can diverge under COW.
    // The share/privatize range sets and their memos are global, and two
    // address spaces (AS0 and a fork child forking again) can clone at once,
    // each under its own vmas_mutex: one clone at a time uses them.
    PREVENT_STACK_PAGE_FAULT
    WITH_LOCK(clone_ranges_lock)
    WITH_LOCK(parent->vmas_mutex->for_write()) {
        // Build the "share, don't COW" ranges: stack VMAs (OSv runs kernel code
        // on the app stack, so its pages must stay writable -- see the note on
        // clone_pt_level0) and MAP_SHARED VMAs (sharing must be preserved).
        for (auto &v : *parent->vmas) {
            if (v.size() == 0) continue;
            if ((v.flags() & mmap_stack) || (v.flags() & mmap_shared)) {
                share_ranges.push_back({v.start(), v.end()});
            }
            if (v.flags() & mmap_stack) {
                nocount_ranges.push_back({v.start(), v.end()});
            }
        }
        // Share libsolaris.so writable .data/.bss verbatim (never COW): its
        // global ZFS state (buf_hash_table, arc_anon/mru/mfu, dbuf hash, ...)
        // must be coherent in every fork address space, or an AS0 ZFS sync
        // thread sees a stale/empty copy of what a forked child wrote.
        {
            SCOPE_LOCK(fork_shared_module_lock);
            for (auto &r : fork_shared_module_ranges) {
                share_ranges.push_back({r.start, r.end});
                nocount_ranges.push_back({r.start, r.end});
            }
        }
        // Always share the forking thread's live stack: OSv runs kernel code
        // (incl. the context switch, with irqs off) on it, so it must never be
        // write-protected.  get_stack_info() gives the current thread's stack.
        {
            // The FORKING thread's live stack is PRIVATIZED (not shared): the
            // child gets private byte-copies at the same VA so it can resume on
            // the parent's exact rsp/rbp with independent stack memory.  It
            // must stay plain-writable (no COW) since OSv runs kernel code with
            // irqs off on it -- a COW fault there is illegal.
            // A fork child forking again runs on its parent's stack VA, not
            // on its own thread stack.
            auto si = sched::thread::current()->get_running_stack_info();
            uintptr_t s = reinterpret_cast<uintptr_t>(si.begin);
            privatize_ranges.push_back({s, s + si.size});
        }
        // Likewise every OTHER live thread's stack: those threads keep running
        // in the PARENT address space and perform context switches (irqs off) on
        // their own stacks, which OSv forbids faulting on.  COW-protecting them
        // would fault the next switch.  The forked child is single-threaded and
        // never touches sibling stacks, so sharing them is safe.
        sched::with_all_threads([&share_ranges](sched::thread &t) {
            auto si = t.get_stack_info();
            if (si.begin) {
                uintptr_t s = reinterpret_cast<uintptr_t>(si.begin);
                share_ranges.push_back({s, s + si.size});
            }
        });
        cow_share_ranges = &share_ranges;
        cow_privatize_ranges = &privatize_ranges;
        cow_nocount_ranges = &nocount_ranges;
        cow_parent_vmas = parent->vmas;
        // Build the sorted/coalesced lookup views ONCE per fork, after both
        // range vectors are final and before the clone walk that queries them
        // per PTE.  Same predicate, O(log n) per lookup instead of O(n).
        build_sorted_ranges(cow_share_ranges, cow_share_sorted);
        build_sorted_ranges(cow_privatize_ranges, cow_privatize_sorted);
        build_sorted_ranges(cow_nocount_ranges, cow_nocount_sorted);

        // A fork-shared range over a private file mapping (libsolaris.so's
        // .data) must be one copy in every address space, but a page there
        // that was never written still maps the page cache copy-on-write.
        // Make it the parent's private page now; the walk then shares it.
        for (auto &v : *parent->vmas) {
            auto *fv = dynamic_cast<file_vma *>(&v);
            if (!fv || (v.flags() & mmap_shared)) {
                continue;
            }
            SCOPE_LOCK(fork_shared_module_lock);
            for (auto &r : fork_shared_module_ranges) {
                uintptr_t s = std::max(r.start, v.start());
                uintptr_t e = std::min(r.end, v.end());
                for (uintptr_t va = align_up(s, page_size); va < e; va += page_size) {
                    unsigned i0;
                    pt_element<0> *pt = walk_to_leaf(va, i0);
                    if (pt && pt[i0].sw_bit(pte_pagecache)) {
                        pagecache::privatize_mapping(fv->file_dev_id(),
                            fv->file_inode(), fv->offset() + (va - v.start()),
                            hw_ptep<0>::force(&pt[i0]), v.perm() & perm_write);
                    }
                }
            }
        }

        for (unsigned slot = 0; slot < pte_per_page; slot++) {
            if (slot >= pml4_app_first && slot <= pml4_app_last) {
                pt_element<3> pslot = parent_pml4[slot];
                if (pslot.empty() || pslot.large()) {
                    // Empty, or (unexpected) large: share as-is / leave empty.
                    child_pml4[slot] = pslot.empty() ? make_empty_pte<3>() : pslot;
                    continue;
                }
                // Deep-copy this app subtree (level 2 downwards) into the
                // child, marking private 4K leaves COW.
                void *child_sub = memory::alloc_page();
                memset(child_sub, 0, page_size);
                auto parent_sub = phys_cast<pt_element<2>>(pslot.next_pt_addr());
                clone_pt_level<2>(parent_sub, static_cast<pt_element<2>*>(child_sub),
                                  (uintptr_t)slot << 39);
                pt_element<3> cslot = pslot;
                cslot.set_addr(virt_to_phys(child_sub), false);
                child_pml4[slot] = cslot;
            } else {
                // Kernel slot: share verbatim.
                child_pml4[slot] = parent_pml4[slot];
            }
        }
        cow_share_ranges = nullptr;
        cow_privatize_ranges = nullptr;
        cow_nocount_ranges = nullptr;
        cow_parent_vmas = nullptr;

        // The child AS was pre-reserved above.  Snapshot the parent's private
        // VMAs into `snap` while still under the lock (reads only; the
        // pre-reserved vector storage is identity-mapped so its push_back never
        // faults).  Capture each vma's file identity (a fileref + offset for a
        // file_vma, null for an anon_vma) so the child's copies -- built AFTER
        // the lock below -- can preserve each vma's DYNAMIC TYPE.  A file_vma
        // (e.g. the ELF loader's file-backed .text) must clone as a file_vma
        // bound to the SAME file + offset, else the child's demand faults
        // zero-fill over its own .text (#1456's fork COW-clone wild-branch
        // fix).  The allocating file()->mmap() rebuild cannot run here, so we
        // defer it.  We must NOT do any write that can COW-fault (e.g. to a
        // kernel .bss global we just write-protected) while holding vmas_mutex
        // for write: the COW fault handler re-acquires vmas_mutex, which
        // self-deadlocks.  So the live_child_address_spaces bump is deferred
        // until after the lock.  The TLB flush is not: it runs before the lock
        // is released (see below) and touches only kernel .bss and the
        // identity heap, which are never COW.
        for (auto &v : *parent->vmas) {
            if (v.size() == 0) {
                continue;
            }
            auto *fv = dynamic_cast<file_vma *>(&v);
            if (fv) {
                snap.push_back({v.start(), v.end(), v.perm(), v.flags(),
                                fv->file(), fv->offset()});
            } else {
                snap.push_back({v.start(), v.end(), v.perm(), v.flags(),
                                nullptr, 0});
            }
        }
        // Flush the write-protection out of every CPU's TLB BEFORE releasing
        // the lock.  Once it is released another thread can COW-fault one of
        // these pages and give the parent a new frame for it; a CPU still
        // holding a pre-fork writable TLB entry would then keep writing the
        // OLD frame, which only the child maps now, and the parent loses those
        // writes.  (That is how the vma tree lost a relink and a later fork
        // walked into an erased node.)  Not the lazy flush_tlb_all(): it lets
        // a CPU running its idle thread keep its entries until its next
        // switch, and interrupt handlers run there before that.  No CPU may
        // keep a writable entry once the lock is released, whatever those
        // handlers touch.  The TLB-flush state is kernel .bss and identity
        // heap, never COW, so this cannot fault under the lock.
        mmu::flush_tlb_all_cpus();
    } // release vmas_mutex

    live_child_address_spaces.fetch_add(1, std::memory_order_relaxed);

    // Build the child's vma_list from the snapshot -- these allocations are free
    // to hit the malloc pool refill path without risking a fork-time deadlock.
    // Preserve each vma's dynamic type: a file-backed snap entry is rebuilt via
    // the file's own mmap() (the SAME call map_file/file_vma::split use, giving
    // the correct page_allocator so the child's demand faults read the file
    // instead of zero-filling); the new file_vma holds its OWN fileref, released
    // by ~file_vma in destroy_address_space.  Each vma also goes into the
    // child's OWN range set (S1 AS-aware allocation): find_hole/allocate/
    // evacuate consult child->ranges, so the child's post-fork mmap resolves a
    // hole from -- and inserts into -- its OWN address space.
    for (auto &s : snap) {
        vma *nv;
        if (s.file) {
            nv = s.file->mmap(addr_range(s.start, s.end),
                              s.flags, s.perm, s.foffset).release();
        } else {
            nv = new anon_vma(addr_range(s.start, s.end), s.perm, s.flags);
        }
        child->vmas->insert(*nv);
        WITH_LOCK(child->ranges_mutex->for_write()) {
            child->ranges->insert(vma_range(nv));
        }
    }
    // The walk copied the parent's page-cache PTEs: register the child's
    // copies with the page cache (the child has not started yet).
    child_pagecache_mappings(child, pagecache::inherit_mappings);
    return child;
}

// --- fork COW page-table teardown ------------------------------------------
//
// Recursively free a child's private app-range subtree.  Intermediate tables
// are always freed (they were allocated fresh for the child).  The fork marks
// every private page it shares COW and counts it, so a leaf that is neither
// COW, pte_shared nor a page-cache page is the child's own, writable or not.
static void free_child_pt_level0(pt_element<0> *pt)
{
    for (unsigned i = 0; i < pte_per_page; i++) {
        pt_element<0> e = pt[i];
        if (e.empty()) continue;
        if (!pte_is_cow(e) && !e.sw_bit(pte_shared) &&
                !e.sw_bit(pte_pagecache)) {
            // Child's own private page: free it.  (pte_shared pages
            // are jointly-owned stack/MAP_SHARED frames -- never free them.)
            cow_forget(e.addr());
            memory::free_page(phys_to_virt(e.addr()));
        } else if (pte_is_cow(e) && !e.sw_bit(pte_shared) &&
                   !e.sw_bit(pte_pagecache) && !cow_put(e.addr())) {
            // The child was the last mapper of this COW frame.
            memory::free_page(phys_to_virt(e.addr()));
        }
        // else: shared (COW, read-only, or pte_shared) -- leave the frame.
    }
    memory::free_page(pt);
}

static void free_child_large_pages(address_space *as, vma &v); // after page_allocator

template<int N>
static void free_child_pt_level(pt_element<N> *pt);

template<>
void free_child_pt_level<1>(pt_element<1> *pt)
{
    for (unsigned i = 0; i < pte_per_page; i++) {
        pt_element<1> e = pt[i];
        if (e.empty() || e.large()) continue;   // large: free_child_large_pages
        free_child_pt_level0(phys_cast<pt_element<0>>(e.next_pt_addr()));
    }
    memory::free_page(pt);
}
template<>
void free_child_pt_level<2>(pt_element<2> *pt)
{
    for (unsigned i = 0; i < pte_per_page; i++) {
        pt_element<2> e = pt[i];
        if (e.empty() || e.large()) continue;
        free_child_pt_level<1>(phys_cast<pt_element<1>>(e.next_pt_addr()));
    }
    memory::free_page(pt);
}

void destroy_address_space(address_space *as)
{
    if (!as || as == &kernel_as) {
        return;
    }
    // Free the child's private page tables for the application slots (1..127)
    // and the PML4 page.  Kernel slots (0, 128..511) are shared and must NOT
    // be freed.  For leaf 4K pages: free only the child's PRIVATE copies
    // (writable, non-COW) -- COW/read-only leaves are still shared with the
    // parent and must be left alone.
    phys pml4_phys = as->top ? as->top->next_pt_addr() : 0;
    if (pml4_phys) {
        // Unregister the child's page-cache PTEs (and leave them empty) before
        // their page-table pages are freed; the cache owns those pages.
        {
            fork_arena::kernel_heap_scope kh;
            child_pagecache_mappings(as, pagecache::release_mappings);
        }
        for (auto &v : *as->vmas) {
            free_child_large_pages(as, v);
        }
        auto pml4 = phys_cast<pt_element<3>>(pml4_phys);
        for (unsigned slot = pml4_app_first; slot <= pml4_app_last; slot++) {
            pt_element<3> e3 = pml4[slot];
            if (e3.empty() || e3.large()) continue;
            free_child_pt_level<2>(phys_cast<pt_element<2>>(e3.next_pt_addr()));
        }
        memory::free_page(phys_to_virt(pml4_phys));
    }
    // Dispose the child's own vma objects (the clones built in
    // clone_address_space, plus the vma_list edge markers).  ~vma is a no-op
    // for the base/anon case; for a file_vma it deletes the page_allocator and
    // releases the fileref this child took in clone_address_space -- so the
    // file-backed clone does not leak its file reference.  (This also closes
    // the pre-existing anon_vma + edge-marker leak.)  ~vma touches no global
    // list, so disposing here is safe.
    if (as->owned_vmas) {
        as->owned_vmas->clear_and_dispose([](vma *v) { delete v; });
    }
    // Return this child's fork-arena extents to the pool and free its arena
    // state, after its page tables.  The object goes with its last reference.
    fork_arena::release_as(as);
    live_child_address_spaces.fetch_sub(1, std::memory_order_relaxed);
}

// Defined in libc/process/fork.cc: frees what a retired child address space
// still owns (its memory, timers and signal table) and drops its reference.
extern "C" void fork_retire_address_space(address_space *as);

void as_hold(address_space *as)
{
    if (as && as != &kernel_as) {
        as->users.fetch_add(1, std::memory_order_relaxed);
    }
}

bool as_try_hold(address_space *as)
{
    if (!as || as == &kernel_as) {
        return true;
    }
    long n = as->users.load(std::memory_order_relaxed);
    do {
        if (n == 0) {
            return false;
        }
    } while (!as->users.compare_exchange_weak(n, n + 1, std::memory_order_acquire,
                                              std::memory_order_relaxed));
    return true;
}

void as_release(address_space *as)
{
    if (as && as != &kernel_as &&
            as->users.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        fork_retire_address_space(as);
    }
}

void as_get(address_space *as)
{
    if (as && as != &kernel_as) {
        as->refs.fetch_add(1, std::memory_order_relaxed);
    }
}

void as_put(address_space *as)
{
    if (as && as != &kernel_as &&
            as->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        delete as;
    }
}
#else // !CONF_fork
// Non-fork build: the allocation/query path uses the single global vma_list /
// vma_range_set directly.  These accessors make the shared code below identical
// in shape to the CONF_fork build while compiling to the exact same global
// references (byte-identical non-fork behaviour).
static inline vma_list_type &cur_vma_list() { return vma_list; }
static inline rwlock_t &cur_vma_list_mutex() { return vma_list_mutex; }
static inline vma_range_set_type &cur_vma_range_set() { return vma_range_set; }
static inline rwlock_t &cur_vma_range_set_mutex() { return vma_range_set_mutex; }
#endif // CONF_fork

// A mutex serializing modifications to the high part of the page table
// (linear map, etc.) which are not part of vma_list.
mutex page_table_high_mutex;

// 1's for the bits provided by the pte for this level
// 0's for the bits provided by the virtual address for this level
phys pte_level_mask(unsigned level)
{
    auto shift = level * ilog2_roundup_constexpr(pte_per_page)
        + ilog2_roundup_constexpr(page_size);
    return ~((phys(1) << shift) - 1);
}

#ifdef __x86_64__
static void *elf_phys_start = (void*)OSV_KERNEL_BASE;
#endif

#ifdef __aarch64__
void *elf_phys_start;
extern "C" u64 kernel_vm_shift;
#endif

void* phys_to_virt(phys pa)
{
    void* phys_addr = reinterpret_cast<void*>(pa);
    if ((phys_addr >= elf_phys_start) && (phys_addr < elf_phys_start + elf_size)) {
#ifdef __x86_64__
        return (void*)(phys_addr + OSV_KERNEL_VM_SHIFT);
#endif
#ifdef __aarch64__
        return (void*)(phys_addr + kernel_vm_shift);
#endif
    }

    return phys_mem + pa;
}

phys virt_to_phys_pt(void* virt);

phys virt_to_phys(void *virt)
{
    if ((virt >= elf_start) && (virt < elf_start + elf_size)) {
#ifdef __x86_64__
        return reinterpret_cast<phys>((void*)(virt - OSV_KERNEL_VM_SHIFT));
#endif
#ifdef __aarch64__
        return reinterpret_cast<phys>((void*)(virt - kernel_vm_shift));
#endif
    }

#if CONF_memory_debug
    if (virt > debug_base) {
        return virt_to_phys_pt(virt);
    }
#endif
#if CONF_fork
    if (stack_window::contains(virt)) {
        return virt_to_phys_pt(virt);
    }
#endif

    // For VMA-mapped addresses (below phys_mem), walk the page table.
    // This handles e.g. malloc_large fallback allocations used as DMA
    // buffers when physical memory is fragmented.
    if (reinterpret_cast<uintptr_t>(virt) < reinterpret_cast<uintptr_t>(phys_mem)) {
        return virt_to_phys_pt(virt);
    }
    return reinterpret_cast<uintptr_t>(virt) & (mem_area_size - 1);
}

template <int N, typename MakePTE>
phys allocate_intermediate_level(MakePTE make_pte)
{
    phys pt_page = virt_to_phys(memory::alloc_page());
    // since the pt is not yet mapped, we don't need to use hw_ptep
    pt_element<N>* pt = phys_cast<pt_element<N>>(pt_page);
    for (auto i = 0; i < pte_per_page; ++i) {
        pt[i] = make_pte(i);
    }
    return pt_page;
}

template<int N>
void allocate_intermediate_level(hw_ptep<N> ptep, pt_element<N> org)
{
    phys pt_page = allocate_intermediate_level<N>([org](int i) {
        auto tmp = org;
        phys addend = phys(i) << page_size_shift;
        tmp.set_addr(tmp.addr() | addend, false);
        return tmp;
    });
    ptep.write(make_intermediate_pte(ptep, pt_page));
}

template<int N>
void allocate_intermediate_level(hw_ptep<N> ptep)
{
    phys pt_page = allocate_intermediate_level<N>([](int i) {
        return make_empty_pte<N>();
    });
    if (!ptep.compare_exchange(make_empty_pte<N>(), make_intermediate_pte(ptep, pt_page))) {
        memory::free_page(phys_to_virt(pt_page));
    }
}

// only 4k can be cow for now
pt_element<0> pte_mark_cow(pt_element<0> pte, bool cow)
{
    if (cow) {
        pte.set_writable(false);
    }
    pte.set_sw_bit(pte_cow, cow);
    return pte;
}

template<int N>
bool change_perm(hw_ptep<N> ptep, unsigned int perm)
{
    static_assert(pt_level_traits<N>::leaf_capable::value, "non leaf pte");
    pt_element<N> pte = ptep.read();
    unsigned int old = (pte.valid() ? perm_read : 0) |
        (pte.writable() ? perm_write : 0) |
        (pte.executable() ? perm_exec : 0);

    if (pte_is_cow(pte)) {
        perm &= ~perm_write;
    }

    // Note: in x86, if the present bit (0x1) is off, not only read is
    // disallowed, but also write and exec. So in mprotect, if any
    // permission is requested, we must also grant read permission.
    // Linux does this too.
    pte.set_valid(true);
    pte.set_writable(perm & perm_write);
    pte.set_executable(perm & perm_exec);
    pte.set_rsvd_bit(0, !perm);
    ptep.write(pte);

#ifdef __x86_64__
    return old & ~perm;
#endif
#ifdef __aarch64__
    //TODO: This will trigger full tlb flush in slightly more cases than on x64
    //and in future we should investigate more precise and hopefully lighter
    //mechanism. But for now it will do it.
    return old != perm;
#endif
}

template<int N>
void split_large_page(hw_ptep<N> ptep)
{
}

template<>
void split_large_page(hw_ptep<1> ptep)
{
    pt_element<1> pte_orig = ptep.read();
    pte_orig.set_large(false);
    allocate_intermediate_level(ptep, pte_orig);
}

struct page_allocator {
    virtual bool map(uintptr_t offset, hw_ptep<0> ptep, pt_element<0> pte, bool write) = 0;
    virtual bool map(uintptr_t offset, hw_ptep<1> ptep, pt_element<1> pte, bool write) = 0;
    virtual bool unmap(void *addr, uintptr_t offset, hw_ptep<0> ptep) = 0;
    virtual bool unmap(void *addr, uintptr_t offset, hw_ptep<1> ptep) = 0;
    virtual ~page_allocator() {}
};

#if CONF_fork
// Free the 2 MB pages a child mapped in vma @v.  The fork splits every 2 MB
// page it inherits (clone_pt_level<1>), so a 2 MB leaf in a child was faulted
// in by the child itself.  Whether its frame belongs to the mapping is the
// page provider's answer, the same one munmap uses: anonymous memory (and a
// private file copy) yes; shm, io_uring rings and shared anonymous memory no.
static void free_child_large_pages(address_space *as, vma &v)
{
    page_allocator *ops = v.page_ops();
    if (!ops) {
        return;
    }
    auto pml4 = phys_cast<pt_element<3>>(as->top->next_pt_addr());
    const uintptr_t pud_sz = uintptr_t(1) << 30, pgd_sz = uintptr_t(1) << 39;
    uintptr_t va = align_up(v.start(), huge_page_size);
    while (va + huge_page_size <= v.end()) {
        void *p = reinterpret_cast<void*>(va);
        unsigned slot = pt_index(p, 3);
        pt_element<3> e3 = pml4[slot];
        if (slot < pml4_app_first || slot > pml4_app_last || e3.empty() || e3.large()) {
            va = align_down(va, pgd_sz) + pgd_sz;
            continue;
        }
        pt_element<2> e2 = phys_cast<pt_element<2>>(e3.next_pt_addr())[pt_index(p, 2)];
        if (e2.empty() || e2.large()) {
            va = align_down(va, pud_sz) + pud_sz;
            continue;
        }
        auto pd = phys_cast<pt_element<1>>(e2.next_pt_addr());
        auto ptep = hw_ptep<1>::force(&pd[pt_index(p, 1)]);
        pt_element<1> e1 = ptep.read();
        if (!e1.empty() && e1.large()) {
            void *frame = phys_to_virt(e1.addr());
            if (ops->unmap(frame, va - v.start(), ptep)) {
                memory::free_huge_page(frame, huge_page_size);
            }
        }
        va += huge_page_size;
    }
}
#endif

unsigned long all_vmas_size()
{
    SCOPE_LOCK(vma_list_mutex.for_read());
    return std::accumulate(vma_list.begin(), vma_list.end(), size_t(0), [](size_t s, vma& v) { return s + v.size(); });
}

void clamp(uintptr_t& vstart1, uintptr_t& vend1,
           uintptr_t min, size_t max, size_t slop)
{
    vstart1 &= ~(slop - 1);
    vend1 |= (slop - 1);
    vstart1 = std::max(vstart1, min);
    vend1 = std::min(vend1, max);
}

constexpr unsigned pt_index(uintptr_t virt, unsigned level)
{
    return pt_index(reinterpret_cast<void*>(virt), level);
}

unsigned nr_page_sizes = 2; // FIXME: detect 1GB pages

void set_nr_page_sizes(unsigned nr)
{
    nr_page_sizes = nr;
}

enum class allocate_intermediate_opt : bool {no = true, yes = false};
enum class skip_empty_opt : bool {no = true, yes = false};
enum class descend_opt : bool {no = true, yes = false};
enum class once_opt : bool {no = true, yes = false};
enum class split_opt : bool {no = true, yes = false};
enum class account_opt: bool {no = true, yes = false};

// Parameter descriptions:
//  Allocate - if "yes" page walker will allocate intermediate page if one is missing
//             otherwise it will skip to next address.
//  Skip     - if "yes" page walker will not call leaf page handler on an empty pte.
//  Descend  - if "yes" page walker will descend one level if large page range is mapped
//             by small pages, otherwise it will call huge_page() on intermediate small pte
//  Once     - if "yes" page walker will not loop over range of pages
//  Split    - If "yes" page walker will split huge pages to small pages while walking
template<allocate_intermediate_opt Allocate, skip_empty_opt Skip = skip_empty_opt::yes,
        descend_opt Descend = descend_opt::yes, once_opt Once = once_opt::no, split_opt Split = split_opt::yes>
class page_table_operation {
protected:
    template<typename T>  bool opt2bool(T v) { return v == T::yes; }
public:
    bool allocate_intermediate(void) { return opt2bool(Allocate); }
    bool skip_empty(void) { return opt2bool(Skip); }
    bool descend(void) { return opt2bool(Descend); }
    bool once(void) { return opt2bool(Once); }
    template<int N>
    bool split_large(hw_ptep<N> ptep, int level) { return opt2bool(Split); }
    unsigned nr_page_sizes(void) { return mmu::nr_page_sizes; }

    template<int N>
    pt_element<N> ptep_read(hw_ptep<N> ptep) { return ptep.read(); }

    // page() function is called on leaf ptes. Each page table operation
    // have to provide its own version.
    template<int N>
    bool page(hw_ptep<N> ptep, uintptr_t offset) { assert(0); }
    // if huge page range is covered by smaller pages some page table operations
    // may want to have special handling for level 1 non leaf pte. intermediate_page_pre()
    // is called just before descending into the next level, while intermediate_page_post()
    // is called just after.
    void intermediate_page_pre(hw_ptep<1> ptep, uintptr_t offset) {}
    void intermediate_page_post(hw_ptep<1> ptep, uintptr_t offset) {}
    // Page walker calls page() when it a whole leaf page need to be handled, but if it
    // has 2M pte and less then 2M of virt memory to operate upon and split is disabled
    // sup_page is called instead. So if you are here it means that page walker encountered
    // 2M pte and page table operation wants to do something special with sub-region of it
    // since it disabled splitting.
    void sub_page(hw_ptep<1> ptep, int level, uintptr_t offset) { return; }
};

template<typename PageOps, int N>
static inline typename std::enable_if<pt_level_traits<N>::large_capable::value>::type
sub_page(PageOps& pops, hw_ptep<N> ptep, int level, uintptr_t offset)
{
    pops.sub_page(ptep, level, offset);
}

template<typename PageOps, int N>
static inline typename std::enable_if<!pt_level_traits<N>::large_capable::value>::type
sub_page(PageOps& pops, hw_ptep<N> ptep, int level, uintptr_t offset)
{
}

template<typename PageOps, int N>
static inline typename std::enable_if<pt_level_traits<N>::leaf_capable::value, bool>::type
page(PageOps& pops, hw_ptep<N> ptep, uintptr_t offset)
{
    return pops.page(ptep, offset);
}

template<typename PageOps, int N>
static inline typename std::enable_if<!pt_level_traits<N>::leaf_capable::value, bool>::type
page(PageOps& pops, hw_ptep<N> ptep, uintptr_t offset)
{
    assert(0);
    return false;
}

template<typename PageOps, int N>
static inline typename std::enable_if<pt_level_traits<N>::large_capable::value>::type
intermediate_page_pre(PageOps& pops, hw_ptep<N> ptep, uintptr_t offset)
{
    pops.intermediate_page_pre(ptep, offset);
}

template<typename PageOps, int N>
static inline typename std::enable_if<!pt_level_traits<N>::large_capable::value>::type
intermediate_page_pre(PageOps& pops, hw_ptep<N> ptep, uintptr_t offset)
{
}

template<typename PageOps, int N>
static inline typename std::enable_if<pt_level_traits<N>::large_capable::value>::type
intermediate_page_post(PageOps& pops, hw_ptep<N> ptep, uintptr_t offset)
{
    pops.intermediate_page_post(ptep, offset);
}

template<typename PageOps, int N>
static inline typename std::enable_if<!pt_level_traits<N>::large_capable::value>::type
intermediate_page_post(PageOps& pops, hw_ptep<N> ptep, uintptr_t offset)
{
}

template<typename PageOp, int ParentLevel> class map_level;

template<typename PageOp>
        void map_range(uintptr_t vma_start, uintptr_t vstart, size_t size, PageOp& page_mapper, size_t slop = page_size)
{
    map_level<PageOp, 4> pt_mapper(vma_start, vstart, size, page_mapper, slop);
    pt_mapper(hw_ptep<4>::force(mmu::get_root_pt(vstart)));
    // On some architectures with weak memory model it is necessary
    // to force writes to page table entries complete and instruction pipeline
    // flushed so that new mappings are properly visible when relevant newly mapped
    // virtual memory areas are accessed right after this point.
    // So let us call arch-specific function to execute the logic above if
    // applicable for given architecture.
    synchronize_page_table_modifications();
}

template<typename PageOp, int ParentLevel> class map_level {
private:
    uintptr_t vma_start;
    uintptr_t vcur;
    uintptr_t vend;
    size_t slop;
    PageOp& page_mapper;
    static constexpr int level = ParentLevel - 1;

    friend void map_range<PageOp>(uintptr_t, uintptr_t, size_t, PageOp&, size_t);
    friend class map_level<PageOp, ParentLevel + 1>;

    map_level(uintptr_t vma_start, uintptr_t vcur, size_t size, PageOp& page_mapper, size_t slop) :
        vma_start(vma_start), vcur(vcur), vend(vcur + size - 1), slop(slop), page_mapper(page_mapper) {}
    pt_element<ParentLevel> read(const hw_ptep<ParentLevel>& ptep) const {
        return page_mapper.ptep_read(ptep);
    }
    pt_element<level> read(const hw_ptep<level>& ptep) const {
        return page_mapper.ptep_read(ptep);
    }
    hw_ptep<level> follow(hw_ptep<ParentLevel> ptep)
    {
        return hw_ptep<level>::force(phys_cast<pt_element<level>>(read(ptep).next_pt_addr()));
    }
    bool skip_pte(hw_ptep<level> ptep) {
        return page_mapper.skip_empty() && read(ptep).empty();
    }
    bool descend(hw_ptep<level> ptep) {
        return page_mapper.descend() && !read(ptep).empty() && !read(ptep).large();
    }
    template<int N>
    typename std::enable_if<N == 0>::type
    map_range(uintptr_t vcur, size_t size, PageOp& page_mapper, size_t slop,
            hw_ptep<N> ptep, uintptr_t base_virt)
    {
    }
    template<int N>
    typename std::enable_if<N == level && N != 0>::type
    map_range(uintptr_t vcur, size_t size, PageOp& page_mapper, size_t slop,
            hw_ptep<N> ptep, uintptr_t base_virt)
    {
        map_level<PageOp, level> pt_mapper(vma_start, vcur, size, page_mapper, slop);
        pt_mapper(ptep, base_virt);
    }
    void operator()(hw_ptep<ParentLevel> parent, uintptr_t base_virt = 0) {
        if (!read(parent).valid()) {
            if (!page_mapper.allocate_intermediate()) {
                return;
            }
            allocate_intermediate_level(parent);
        } else if (read(parent).large()) {
            if (page_mapper.split_large(parent, ParentLevel)) {
                // We're trying to change a small page out of a huge page (or
                // in the future, potentially also 2 MB page out of a 1 GB),
                // so we need to first split the large page into smaller pages.
                // Our implementation ensures that it is ok to free pieces of a
                // alloc_huge_page() with free_page(), so it is safe to do such a
                // split.
                split_large_page(parent);
            } else {
                // If page_mapper does not want to split, let it handle subpage by itself
                sub_page(page_mapper, parent, ParentLevel, base_virt - vma_start);
                return;
            }
        }
        auto pt = follow(parent);
        phys step = phys(1) << (page_size_shift + level * pte_per_page_shift);
        auto idx = pt_index(vcur, level);
        auto eidx = pt_index(vend, level);
        base_virt += idx * step;
        base_virt = (int64_t(base_virt) << 16) >> 16; // extend 47th bit

        do {
            auto ptep = pt.at(idx);
            uintptr_t vstart1 = vcur, vend1 = vend;
            clamp(vstart1, vend1, base_virt, base_virt + step - 1, slop);
            if (unsigned(level) < page_mapper.nr_page_sizes() && vstart1 == base_virt && vend1 == base_virt + step - 1) {
                uintptr_t offset = base_virt - vma_start;
                if (level) {
                    if (!skip_pte(ptep)) {
                        if (descend(ptep) || !page(page_mapper, ptep, offset)) {
                            intermediate_page_pre(page_mapper, ptep, offset);
                            map_range(vstart1, vend1 - vstart1 + 1, page_mapper, slop, ptep, base_virt);
                            intermediate_page_post(page_mapper, ptep, offset);
                        }
                    }
                } else {
                    if (!skip_pte(ptep)) {
                        page(page_mapper, ptep, offset);
                    }
                }
            } else {
                map_range(vstart1, vend1 - vstart1 + 1, page_mapper, slop, ptep, base_virt);
            }
            base_virt += step;
            ++idx;
        } while(!page_mapper.once() && idx <= eidx);
    }
};

class linear_page_mapper :
        public page_table_operation<allocate_intermediate_opt::yes, skip_empty_opt::no, descend_opt::no> {
    phys start;
    phys end;
    mattr mem_attr;
public:
    linear_page_mapper(phys start, size_t size, mattr mem_attr = mattr_default) :
        start(start), end(start + size), mem_attr(mem_attr) {}
    template<int N>
    bool page(hw_ptep<N> ptep, uintptr_t offset) {
        phys addr = start + offset;
        assert(addr < end);
        ptep.write(make_leaf_pte(ptep, addr, mmu::perm_rwx, mem_attr));
        return true;
    }
};

template<allocate_intermediate_opt Allocate, skip_empty_opt Skip = skip_empty_opt::yes,
         account_opt Account = account_opt::no>
class vma_operation :
        public page_table_operation<Allocate, Skip, descend_opt::yes, once_opt::no, split_opt::yes> {
public:
    // returns true if tlb flush is needed after address range processing is completed.
    bool tlb_flush_needed(void) { return false; }
    // this function is called at the very end of operate_range(). vma_operation may do
    // whatever cleanup is needed here.
    void finalize(void) { return; }

    ulong account_results(void) { return _total_operated; }
    void account(size_t size) { if (this->opt2bool(Account)) _total_operated += size; }
private:
    // We don't need locking because each walk will create its own instance, so
    // while two instances can operate over the same linear address (therefore
    // all the cmpxcghs), the same instance will go linearly over its duty.
    ulong _total_operated = 0;
};

/*
 * populate() populates the page table with the entries it is (assumed to be)
 * missing to span the given virtual-memory address range, and then pre-fills
 * (using the given fill function) these pages and sets their permissions to
 * the given ones. This is part of the mmap implementation.
 */
template <account_opt T = account_opt::no>
class populate : public vma_operation<allocate_intermediate_opt::yes, skip_empty_opt::no, T> {
private:
    page_allocator* _page_provider;
    unsigned int _perm;
    bool _write;
    bool _map_dirty;
    template<int N>
    bool skip(pt_element<N> pte) {
        if (pte.empty()) {
            return false;
        }
        return !_write || pte.writable();
    }
    template<int N>
    inline pt_element<N> dirty(pt_element<N> pte) {
        pte.set_dirty(_map_dirty || _write);
        return pte;
    }
public:
    populate(page_allocator* pops, unsigned int perm, bool write = false, bool map_dirty = true) :
        _page_provider(pops), _perm(perm), _write(write), _map_dirty(map_dirty) { }
    template<int N>
    bool page(hw_ptep<N> ptep, uintptr_t offset) {
        auto pte = ptep.read();
        if (skip(pte)) {
            return true;
        }

        pte = dirty(make_leaf_pte(ptep, 0, _perm));

        try {
            if (_page_provider->map(offset, ptep, pte, _write)) {
                this->account(pt_level_traits<N>::size::value);
            }
#if CONF_fork
            // [W1] A provider may REJECT a large (2M) fill by returning false
            // at a large-capable level to force 4K granularity (e.g. the
            // fork-coherent shared_anon_page_provider, whose registry is 4K
            // keyed).  In that case the walker MUST descend to level 0 and map
            // the 4K pages; returning true here would tell the walker "handled"
            // and leave the 2M range with an EMPTY pte -> the fault re-fires on
            // the same address forever (the PG shared_buffers mmap-populate spin
            // loop).  Returning false at a large-capable level makes the walker
            // descend.  At the 4K leaf there is nothing below to descend to, so
            // a false there is harmless (return value ignored at level 0).
            else if (pt_level_traits<N>::large_capable::value) {
                return false;
            }
#endif
        } catch(std::exception&) {
            return false;
        }
        return true;
    }
};

template <account_opt Account = account_opt::no>
class populate_small : public populate<Account> {
public:
    populate_small(page_allocator* pops, unsigned int perm, bool write = false, bool map_dirty = true) :
        populate<Account>(pops, perm, write, map_dirty) { }
    template<int N>
    bool page(hw_ptep<N> ptep, uintptr_t offset) {
        assert(!pt_level_traits<N>::large_capable::value);
        return populate<Account>::page(ptep, offset);
    }
    unsigned nr_page_sizes(void) { return 1; }
};

class splithugepages : public vma_operation<allocate_intermediate_opt::no, skip_empty_opt::yes, account_opt::no> {
public:
    splithugepages() { }
    template<int N>
    bool page(hw_ptep<N> ptep, uintptr_t offset)
    {
        assert(!pt_level_traits<N>::large_capable::value);
        return true;
    }
    unsigned nr_page_sizes(void) { return 1; }
};

struct tlb_gather {
    static constexpr size_t max_pages = 20;
    struct tlb_page {
        void* addr;
        size_t size;
    };
    size_t nr_pages = 0;
    tlb_page pages[max_pages];
    bool push(void* addr, size_t size) {
        bool flushed = false;
        if (nr_pages == max_pages) {
            flush();
            flushed = true;
        }
        pages[nr_pages++] = { addr, size };
        return flushed;
    }
    bool flush() {
        if (!nr_pages) {
            return false;
        }
        mmu::flush_tlb_all();
        for (auto i = 0u; i < nr_pages; ++i) {
            auto&& tp = pages[i];
            if (tp.size == page_size) {
                memory::free_page(tp.addr);
            } else {
                memory::free_huge_page(tp.addr, tp.size);
            }
        }
        nr_pages = 0;
        return true;
    }
};

/*
 * Undo the operation of populate(), freeing memory allocated by populate()
 * and marking the pages non-present.
 */
template <account_opt T = account_opt::no>
class unpopulate : public vma_operation<allocate_intermediate_opt::no, skip_empty_opt::yes, T> {
private:
    tlb_gather _tlb_gather;
    page_allocator* _pops;
    bool do_flush = false;
public:
    unpopulate(page_allocator* pops) : _pops(pops) {}
    template<int N>
    bool page(hw_ptep<N> ptep, uintptr_t offset) {
        auto old = ptep.read();
        void* addr = phys_to_virt(old.addr());
        size_t size = pt_level_traits<N>::size::value;
        // Note: we free the page even if it is already marked "not present".
        // evacuate() makes sure we are only called for allocated pages, and
        // not-present may only mean mprotect(PROT_NONE).
        bool ours = _pops->unmap(addr, offset, ptep);
#if CONF_fork
        // A COW frame another address space still maps is not ours to free.
        if (ours && pte_is_cow(old) && !old.sw_bit(pte_pagecache) &&
                !old.sw_bit(pte_shared) && cow_put(old.addr())) {
            ours = false;
        }
        if (ours && N == 0 && !pte_is_cow(old) && !old.sw_bit(pte_pagecache) &&
                !old.sw_bit(pte_shared)) {
            cow_forget(old.addr());
        }
#endif
        if (ours) {
            do_flush = !_tlb_gather.push(addr, size);
        } else {
            do_flush = true;
        }
        this->account(size);
        return true;
    }
    void intermediate_page_post(hw_ptep<1> ptep, uintptr_t offset) {
        osv::rcu_defer([](void *page) { memory::free_page(page); }, phys_to_virt(ptep.read().addr()));
        ptep.write(make_empty_pte<1>());
    }
    bool tlb_flush_needed(void) {
        return !_tlb_gather.flush() && do_flush;
    }
    void finalize(void) {}
};

class protection : public vma_operation<allocate_intermediate_opt::no, skip_empty_opt::yes> {
private:
    unsigned int perm;
    bool do_flush;
public:
    protection(unsigned int perm) : perm(perm), do_flush(false) { }
    template<int N>
    bool page(hw_ptep<N> ptep, uintptr_t offset) {
        do_flush |= change_perm(ptep, perm);
        return true;
    }
    bool tlb_flush_needed(void) {return do_flush;}
};

template <typename T, account_opt Account = account_opt::no>
class dirty_cleaner : public vma_operation<allocate_intermediate_opt::no, skip_empty_opt::yes, Account> {
private:
    bool do_flush;
    T handler;
public:
    dirty_cleaner(T handler) : do_flush(false), handler(handler) {}

    template<int N>
    bool page(hw_ptep<N> ptep, uintptr_t offset) {
        pt_element<N> pte = ptep.read();
        if (!pte.dirty()) {
            return true;
        }
        do_flush |= true;
        pte.set_dirty(false);
        ptep.write(pte);
        handler(ptep.read().addr(), offset, pt_level_traits<N>::size::value);
        return true;
    }

    bool tlb_flush_needed(void) {return do_flush;}
    void finalize() {
        handler.finalize();
    }
};

class dirty_page_sync {
    friend dirty_cleaner<dirty_page_sync, account_opt::yes>;
    friend file_vma;
private:
    file *_file;
    f_offset _offset;
    uint64_t _size;
    struct elm {
        iovec iov;
        off_t offset;
    };
    std::stack<elm> queue;
    dirty_page_sync(file *file, f_offset offset, uint64_t size) : _file(file), _offset(offset), _size(size) {}
    void operator()(phys addr, uintptr_t offset, size_t size) {
        off_t off = _offset + offset;
        size_t len = std::min(size, _size - off);
        queue.push(elm{{phys_to_virt(addr), len}, off});
    }
    void finalize() {
        while(!queue.empty()) {
            elm w = queue.top();
            uio data{&w.iov, 1, w.offset, ssize_t(w.iov.iov_len), UIO_WRITE};
            int error = _file->write(&data, FOF_OFFSET);
            if (error) {
                throw make_error(error);
            }
            queue.pop();
        }
    }
};

class virt_to_phys_map :
        public page_table_operation<allocate_intermediate_opt::no, skip_empty_opt::yes,
        descend_opt::yes, once_opt::yes, split_opt::no> {
private:
    uintptr_t v;
    phys result;
    static constexpr phys null = ~0ull;
    virt_to_phys_map(uintptr_t v) : v(v), result(null) {}

    phys addr(void) {
        assert(result != null);
        return result;
    }
public:
    friend phys virt_to_phys_pt(void* virt);
    template<int N>
    bool page(hw_ptep<N> ptep, uintptr_t offset) {
        assert(result == null);
        result = ptep.read().addr() | (v & ~pte_level_mask(N));
        return true;
    }
    void sub_page(hw_ptep<1> ptep, int l, uintptr_t offset) {
        assert(ptep.read().large());
        page(ptep, offset);
    }
};

class cleanup_intermediate_pages
    : public page_table_operation<
          allocate_intermediate_opt::no,
          skip_empty_opt::yes,
          descend_opt::yes,
          once_opt::no,
          split_opt::no> {
public:
    template<int N>
    bool page(hw_ptep<N> ptep, uintptr_t offset) {
        if (!pt_level_traits<N>::large_capable::value) {
            ++live_ptes;
        }
        return true;
    }
    void intermediate_page_pre(hw_ptep<1> ptep, uintptr_t offset) {
        live_ptes = 0;
    }
    void intermediate_page_post(hw_ptep<1> ptep, uintptr_t offset) {
        if (!live_ptes) {
            auto old = ptep.read();
            auto v = phys_cast<u64*>(old.addr());
            for (unsigned i = 0; i < 512; ++i) {
                assert(v[i] == 0);
            }
            ptep.write(make_empty_pte<1>());
            osv::rcu_defer([](void *page) { memory::free_page(page); }, phys_to_virt(old.addr()));
            do_flush = true;
        }
    }
    bool tlb_flush_needed() { return do_flush; }
    void finalize() {}
    ulong account_results(void) { return 0; }
private:
    unsigned live_ptes;
    bool do_flush = false;
};

class virt_to_pte_map_rcu :
        public page_table_operation<allocate_intermediate_opt::no, skip_empty_opt::yes,
        descend_opt::yes, once_opt::yes, split_opt::no> {
private:
    virt_pte_visitor& _visitor;
    virt_to_pte_map_rcu(virt_pte_visitor& visitor) : _visitor(visitor) {}

public:
    friend void virt_visit_pte_rcu(uintptr_t, virt_pte_visitor&);
    template<int N>
    pt_element<N> ptep_read(hw_ptep<N> ptep) {
        return ptep.ll_read();
    }
    template<int N>
    bool page(hw_ptep<N> ptep, uintptr_t offset) {
        auto pte = ptep_read(ptep);
        _visitor.pte(pte);
        assert(pt_level_traits<N>::large_capable::value == pte.large());
        return true;
    }
    void sub_page(hw_ptep<1> ptep, int l, uintptr_t offset) {
        page(ptep, offset);
    }
};

template<typename T> ulong operate_range(T mapper, void *vma_start, void *start, size_t size)
{
    start = align_down(start, page_size);
    size = std::max(align_up(size, page_size), page_size);
    uintptr_t virt = reinterpret_cast<uintptr_t>(start);
    map_range(reinterpret_cast<uintptr_t>(vma_start), virt, size, mapper);

    // TODO: consider if instead of requesting a full TLB flush, we should
    // instead try to make more judicious use of INVLPG - e.g., in
    // split_large_page() and other specific places where we modify specific
    // page table entries.
    if (mapper.tlb_flush_needed()) {
        mmu::flush_tlb_all();
    }
    mapper.finalize();
    return mapper.account_results();
}

template<typename T> ulong operate_range(T mapper, void *start, size_t size)
{
    return operate_range(mapper, start, start, size);
}

phys virt_to_phys_pt(void* virt)
{
    auto v = reinterpret_cast<uintptr_t>(virt);
    auto vbase = align_down(v, page_size);
    virt_to_phys_map v2p_mapper(v);
    map_range(vbase, vbase, page_size, v2p_mapper);
    return v2p_mapper.addr();
}

void virt_visit_pte_rcu(uintptr_t virt, virt_pte_visitor& visitor)
{
    auto vbase = align_down(virt, page_size);
    virt_to_pte_map_rcu v2pte_mapper(visitor);
    WITH_LOCK(osv::rcu_read_lock) {
        map_range(vbase, vbase, page_size, v2pte_mapper);
    }
}

bool contains(uintptr_t start, uintptr_t end, vma& y)
{
    return y.start() >= start && y.end() <= end;
}

// So that we don't need to create a vma (with size, permission and alot of
// other irrelevant data) just to find an address in the vma list, we have
// the following addr_compare, which compares exactly like vma_compare does,
// except that it takes a bare uintptr_t instead of a vma.
class addr_compare {
public:
    bool operator()(const vma& x, uintptr_t y) const { return x.start() < y; }
    bool operator()(uintptr_t x, const vma& y) const { return x < y.start(); }
};

// Find the single (if any) vma which contains the given address.
// The complexity is logarithmic in the number of vmas in vma_list.
static inline vma_list_type::iterator
find_intersecting_vma_in(vma_list_type &vmas, uintptr_t addr) {
    auto vma = vmas.lower_bound(addr, addr_compare());
    if (vma->start() == addr) {
        return vma;
    }
    // Otherwise, vma->start() > addr, so we need to check the previous vma
    --vma;
    if (addr >= vma->start() && addr < vma->end()) {
        return vma;
    } else {
        return vmas.end();
    }
}

static inline vma_list_type::iterator
find_intersecting_vma(uintptr_t addr) {
    return find_intersecting_vma_in(cur_vma_list(), addr);
}

#if CONF_fork
// Whether the parent's vma at @va allows writes.  An address in a share range
// with no vma (a thread stack the application supplied from memory it did not
// mmap) is writable, as a stack must be.
static bool parent_vma_writable(uintptr_t va)
{
    auto v = find_intersecting_vma_in(*cow_parent_vmas, va);
    return v == cow_parent_vmas->end() || (v->perm() & perm_write);
}
#endif

// Find the list of vmas which intersect a given address range. Because the
// vmas are sorted in vma_list, the result is a consecutive slice of vma_list,
// [first, second), between the first returned iterator (inclusive), and the
// second returned iterator (not inclusive).
// The complexity is logarithmic in the number of vmas in vma_list.
static inline std::pair<vma_list_type::iterator, vma_list_type::iterator>
find_intersecting_vmas(const addr_range& r)
{
    vma_list_type &vmas = cur_vma_list();
    if (r.end() <= r.start()) { // empty range, so nothing matches
        return {vmas.end(), vmas.end()};
    }
    auto start = vmas.lower_bound(r.start(), addr_compare());
    if (start->start() > r.start()) {
        // The previous vma might also intersect with our range if it ends
        // after our range's start.
        auto prev = std::prev(start);
        if (prev->end() > r.start()) {
            start = prev;
        }
    }
    // If the start vma is actually beyond the end of the search range,
    // there is no intersection.
    if (start->start() >= r.end()) {
        return {vmas.end(), vmas.end()};
    }
    // end is the first vma starting >= r.end(), so any previous vma (after
    // start) surely started < r.end() so is part of the intersection.
    auto end = vmas.lower_bound(r.end(), addr_compare());
    return {start, end};
}


/**
 * Change virtual memory range protection
 *
 * Change protection for a virtual memory range.  Updates page tables and VMas
 * for populated memory regions and just VMAs for unpopulated ranges.
 *
 * \return returns EACCESS/EPERM if requested permission cannot be granted
 */
static error protect(const void *addr, size_t size, unsigned int perm)
{
    uintptr_t start = reinterpret_cast<uintptr_t>(addr);
    uintptr_t end = start + size;
    auto range = find_intersecting_vmas(addr_range(start, end));
    for (auto i = range.first; i != range.second; ++i) {
        if (i->perm() == perm)
            continue;
        int err = i->validate_perm(perm);
        if (err != 0) {
            return make_error(err);
        }
        i->split(end);
        i->split(start);
        if (contains(start, end, *i)) {
            i->protect(perm);
            i->operate_range(protection(perm));
        }
    }
    return no_error();
}

class vma_range_addr_compare {
public:
    bool operator()(const vma_range& x, uintptr_t y) const { return x.start() < y; }
    bool operator()(uintptr_t x, const vma_range& y) const { return x < y.start(); }
};

uintptr_t find_hole(uintptr_t start, uintptr_t size)
{
    bool small = size < huge_page_size;
    uintptr_t good_enough = 0;
#if CONF_fork
    // The fork heap arena owns [arena_base, arena_end): searched mappings stay
    // below it, and a hint inside it is ignored.
    const uintptr_t limit = fork_arena::arena_base;
    if (start >= limit) {
        start = 0x200000000000ul;
    }
#else
    const uintptr_t limit = upper_vma_limit;
#endif

    vma_range_set_type &ranges = cur_vma_range_set();
    SCOPE_LOCK(cur_vma_range_set_mutex().for_read());
    //Find first vma range which starts before the start parameter or is the 1st one
    auto p = std::lower_bound(ranges.begin(), ranges.end(), start, vma_range_addr_compare());
    if (p != ranges.begin()) {
        --p;
    }
    auto n = std::next(p);
    while (n->start() <= upper_vma_limit && p->end() < limit) { //we only go up to the upper mmap vma limit
        uintptr_t hole_end = std::min(n->start(), limit);
        //See if desired hole fits between p and n vmas
        if (start >= p->end() && start + size <= hole_end) {
            return start;
        }
        //See if shifting start to the end of p makes desired hole fit between p and n
        if (p->end() >= start && hole_end - p->end() >= size) {
            good_enough = p->end();
            if (small) {
                return good_enough;
            }
            //See if huge hole fits between p and n
            if (hole_end - align_up(good_enough, huge_page_size) >= size) {
                return align_up(good_enough, huge_page_size);
            }
        }
        //If nothing worked move next in the list
        p = n;
        ++n;
    }
    if (good_enough) {
        return good_enough;
    }
    throw make_error(ENOMEM);
}

ulong evacuate(uintptr_t start, uintptr_t end)
{
    auto range = find_intersecting_vmas(addr_range(start, end));
    ulong ret = 0;
    for (auto i = range.first; i != range.second; ++i) {
        i->split(end);
        i->split(start);
        if (contains(start, end, *i)) {
            auto& dead = *i--;
            auto size = dead.operate_range(unpopulate<account_opt::yes>(dead.page_ops()));
            ret += size;
#if CONF_memory_jvm_balloon
            if (dead.has_flags(mmap_jvm_heap)) {
                memory::stats::on_jvm_heap_free(size);
            }
#endif
            vma_list_type &vmas = cur_vma_list();
            vmas.erase(dead);
            WITH_LOCK(cur_vma_range_set_mutex().for_write()) {
                cur_vma_range_set().erase(vma_range(&dead));
            }
            delete &dead;
        }
    }
    return ret;
    // FIXME: range also indicates where we can insert a new anon_vma, use it
}

static void unmap(const void* addr, size_t size)
{
    size = align_up(size, mmu::page_size);
    auto start = reinterpret_cast<uintptr_t>(addr);
    evacuate(start, start+size);
}

static error sync(const void* addr, size_t length, int flags)
{
    length = align_up(length, mmu::page_size);
    auto start = reinterpret_cast<uintptr_t>(addr);
    auto end = start+length;
    auto err = make_error(ENOMEM);
    auto range = find_intersecting_vmas(addr_range(start, end));
    for (auto i = range.first; i != range.second; ++i) {
        err = i->sync(std::max(start, i->start()), std::min(end, i->end()));
        if (err.bad()) {
            break;
        }
    }
    return err;
}

class uninitialized_anonymous_page_provider : public page_allocator {
private:
    virtual void* fill(void* addr, uint64_t offset, uintptr_t size) {
        return addr;
    }
    template<int N>
    bool set_pte(void *addr, hw_ptep<N> ptep, pt_element<N> pte) {
        if (!addr) {
            throw std::exception();
        }
        if (!write_pte(addr, ptep, make_empty_pte<N>(), pte)) {
            if (pt_level_traits<N>::large_capable::value) {
                memory::free_huge_page(addr, pt_level_traits<N>::size::value);
            } else {
                memory::free_page(addr);
            }
            return false;
        }
        return true;
    }
public:
    virtual bool map(uintptr_t offset, hw_ptep<0> ptep, pt_element<0> pte, bool write) override {
        return set_pte(fill(memory::alloc_page(), offset, page_size), ptep, pte);
    }
    virtual bool map(uintptr_t offset, hw_ptep<1> ptep, pt_element<1> pte, bool write) override {
        size_t size = pt_level_traits<1>::size::value;
        return set_pte(fill(memory::alloc_huge_page(size), offset, size), ptep, pte);
    }
    virtual bool unmap(void *addr, uintptr_t offset, hw_ptep<0> ptep) override {
        clear_pte(ptep);
        return true;
    }
    virtual bool unmap(void *addr, uintptr_t offset, hw_ptep<1> ptep) override {
        clear_pte(ptep);
        return true;
    }
};

class initialized_anonymous_page_provider : public uninitialized_anonymous_page_provider {
private:
    virtual void* fill(void* addr, uint64_t offset, uintptr_t size) override {
        if (addr) {
            memset(addr, 0, size);
        }
        return addr;
    }
};

#if CONF_fork
// --- shared-anonymous page provider (fork MAP_SHARED coherence) ------------
//
// [W-catalog-read] Anonymous MAP_SHARED (PG shared_buffers with the default
// shared_memory_type=mmap) must resolve a given page to the SAME physical
// frame in EVERY address space -- parent and all fork children.  The plain
// initialized_anonymous_page_provider allocates a FRESH page per map() call,
// so a page first-faulted by one forked backend is a private zero page in a
// sibling backend that faults the same VA post-fork -> the sibling reads zeros
// ("pg_authid_rolname_index contains unexpected zero page").
//
// The parent (postmaster) creates the segment before forking, and only a few
// of its pages are touched pre-fork; the rest are first-touched by individual
// backends AFTER their fork, when the parent's page table (and thus every
// child's clone) still has an EMPTY PTE for them.  clone_pt_level0 can only
// share what is already present, so those pages are NOT covered by the fork
// share path -- they must be resolved coherently AT FAULT TIME.
//
// This provider backs such a mapping with a process-global registry keyed by
// the absolute page VA (an anon MAP_SHARED region lives at the SAME VA in every
// fork address space -- clone_address_space keeps identical VAs -- so the VA
// uniquely identifies the shared page).  The first AS to fault a page allocates
// and records it; every later AS (sibling backend or parent) that faults the
// same VA maps THAT recorded physical page.  All siblings converge -- exactly
// what MAP_SHARED means.  The registry map lives on the identity kernel heap so
// it is one shared table across all address spaces, mirroring shm_file::_pages.
// The registry is populated ONCE per VA (the first backend to fault a given
// shared-anon page allocates and records it) and then READ on every later
// fault of that VA by every fork address space.  For a big shared-anon segment
// exercised by many forked workers that is a handful of inserts and then a
// flood of read-only lookups -- a textbook read-mostly VA-keyed table.  Back it
// with osv::rcu_hashtable (the same structure the net-channel classifier uses
// for its read-mostly flow-keyed lookups) so the hit path takes NO mutex: it
// runs inside an rcu_read_lock, does a lock-free reader_find(va), and returns
// the recorded page.  Only the rare first-fault INSERT takes a lock (a single
// process-global insert mutex), which is where the "one shared physical page
// per VA" invariant is preserved by a double-checked re-lookup under that lock.
// This removes the per-shard mutex that every fault previously contended.
struct shared_anon_node {
    uintptr_t va;      // abs page VA (the key)
    void *page;        // recorded kernel page for that VA
};
struct shared_anon_node_hash {
    size_t operator()(const shared_anon_node &n) const { return hash_va(n.va); }
    static size_t hash_va(uintptr_t va) {
        // va is page-aligned; spread the page-index bits.
        uintptr_t k = va >> page_size_shift;
        k ^= k >> 16;
        return k;
    }
};
struct shared_anon_registry {
    osv::rcu_hashtable<shared_anon_node, shared_anon_node_hash> pages;
    // Serializes only the first-fault INSERT for a VA (and the double-checked
    // re-lookup that preserves the one-page-per-VA invariant).  The READ path
    // never takes this: it is rcu_read_lock only.
    mutex insert_lock;
};
static shared_anon_registry *shared_anon_reg;
static std::atomic<bool> shared_anon_reg_inited{false};

static shared_anon_registry *get_shared_anon_registry()
{
    // Allocate the singleton registry on the identity kernel heap so it (and
    // the nodes emplaced into it below) are visible in every fork AS.
    if (!shared_anon_reg_inited.load(std::memory_order_acquire)) {
        fork_arena::kernel_heap_scope kh;
        static mutex init_lock;
        WITH_LOCK(init_lock) {
            if (!shared_anon_reg) {
                shared_anon_reg = new shared_anon_registry();
                shared_anon_reg_inited.store(true, std::memory_order_release);
            }
        }
    }
    return shared_anon_reg;
}

// Per-vma provider: stores the vma's start VA so map()'s vma-relative offset
// can be turned into the absolute VA used as the registry key.  Owned + freed
// by the anon_vma (see ~anon_vma).  Cheap: one object per shared-anon mapping.
class shared_anon_page_provider : public page_allocator {
private:
    uintptr_t _base;   // vma start VA (same in every fork AS for MAP_SHARED)
public:
    explicit shared_anon_page_provider(uintptr_t base) : _base(base) {}
    void set_base(uintptr_t base) { _base = base; }

    // Resolve (or allocate-and-record) the ONE shared physical page for the
    // absolute VA = _base + offset.  Returns the kernel virtual address of the
    // backing page (identity-mapped, so valid in every AS).
    void *shared_page(uintptr_t offset) {
        uintptr_t va = _base + offset;
        auto *reg = get_shared_anon_registry();
        // Fast path: already recorded -- LOCK-FREE read under RCU.  This is the
        // flood-of-faults hot path; it takes no mutex.
        WITH_LOCK(osv::rcu_read_lock) {
            auto it = reg->pages.reader_find(va, shared_anon_node_hash::hash_va,
                [](uintptr_t k, const shared_anon_node &n) { return n.va == k; });
            if (it) {
                return it->page;
            }
        }
        // Slow path (first fault of this VA): allocate the backing page OUTSIDE
        // any lock (alloc_page may schedule / refill the page pool -- never hold
        // a mutex across that).  Force it onto the identity kernel heap so it is
        // valid in every AS.
        void *page;
        {
            fork_arena::kernel_heap_scope kh;
            page = memory::alloc_page();
            memset(page, 0, page_size);
        }
        WITH_LOCK(reg->insert_lock) {
            // Double-checked re-lookup under the insert lock: preserves the
            // "one shared physical page per VA" invariant if another AS raced us.
            auto it = reg->pages.owner_find(va, shared_anon_node_hash::hash_va,
                [](uintptr_t k, const shared_anon_node &n) { return n.va == k; });
            if (it) {
                // Lost the race: another AS recorded it first -- use theirs.
                fork_arena::kernel_heap_scope kh;
                memory::free_page(page);
                return it->page;
            }
            // Publish on the identity heap so the node (and any bucket regrow)
            // are visible in every fork AS, exactly like the old emplace.
            fork_arena::kernel_heap_scope kh;
            reg->pages.emplace(shared_anon_node{va, page});
            return page;
        }
    }

    virtual bool map(uintptr_t offset, hw_ptep<0> ptep, pt_element<0> pte, bool write) override {
        void *page = shared_page(offset);
        // Tag the PTE pte_shared so per-AS teardown (free_child_pt_level0) does
        // NOT free this frame: it is a jointly-owned shared-anon page in the
        // global registry, not this AS's private COW copy.  Without this, the
        // first backend to exit frees the shared frame and later siblings read
        // freed/zeroed memory.  The write bit stays as the caller built it from
        // the vma's protection, so a PROT_READ mapping maps the page read-only.
        pte = pte_mark_cow(pte, false);
        pte.set_sw_bit(pte_shared, true);
        return write_pte(page, ptep, pte);
    }
    virtual bool map(uintptr_t offset, hw_ptep<1> ptep, pt_element<1> pte, bool write) override {
        // Force 4K granularity for shared-anon so the registry stays 4K-keyed
        // and coherent; reject the 2M large-page fill and let the walker fall
        // to level 0 (the 4K map() above).
        return false;
    }
    virtual bool unmap(void *addr, uintptr_t offset, hw_ptep<0> ptep) override {
        // The shared frame is owned by the registry, not by this AS's PTE --
        // clearing one AS's mapping must NOT free a page other ASes still use
        // (mirrors shm_file::put_page).  Only the creating AS (AS0, which owns
        // the segment lifetime like the PG postmaster) reclaims the frame from
        // the registry on a genuine munmap.
        clear_pte(ptep);
        auto t = sched::thread::current();
        if (t && t->address_space() && t->address_space() != kernel_address_space()) {
            return false;   // a fork child: never free the shared frame
        }
        uintptr_t va = _base + offset;
        auto *reg = get_shared_anon_registry();
        void *page = nullptr;
        WITH_LOCK(reg->insert_lock) {
            auto it = reg->pages.owner_find(va, shared_anon_node_hash::hash_va,
                [](uintptr_t k, const shared_anon_node &n) { return n.va == k; });
            if (it) { page = it->page; reg->pages.erase(it); }
        }
        if (page) {
            fork_arena::kernel_heap_scope kh;
            memory::free_page(page);
        }
        return false;   // we already handled the frame; don't double-free
    }
    virtual bool unmap(void *addr, uintptr_t offset, hw_ptep<1> ptep) override {
        clear_pte(ptep);
        return false;
    }
};
#endif // CONF_fork

// Page provider for MAP_HUGETLB strict mode: refuses 4KB small-page fallback.
// When alloc_huge_page() fails, the level-1 map() throws (existing behaviour).
// The page walker then falls to level 0; our override returns false so
// populate_vma() does not account those bytes, letting map_anon() detect
// mapped < size and return ENOMEM to the caller.
class huge_only_page_provider : public initialized_anonymous_page_provider {
public:
    virtual bool map(uintptr_t offset, hw_ptep<0> ptep,
                     pt_element<0> pte, bool write) override {
        return false;   // reject small-page (4KB) fallback
    }
};
static huge_only_page_provider page_allocator_huge_only;
static page_allocator *page_allocator_huge_onlyp = &page_allocator_huge_only;

class map_file_page_read : public uninitialized_anonymous_page_provider {
private:
    file *_file;
    f_offset foffset;

    virtual void* fill(void* addr, uint64_t offset, uintptr_t size) override {
        if (addr) {
            iovec iovec {addr, size};
            uio data {&iovec, 1, off_t(foffset + offset), ssize_t(size), UIO_READ};
            _file->read(&data, FOF_OFFSET);
            /* zero buffer tail on a short read */
            if (data.uio_resid) {
                size_t tail = std::min(size, size_t(data.uio_resid));
                memset((char*)addr + size - tail, 0, tail);
            }
        }
        return addr;
    }
public:
    map_file_page_read(file *file, f_offset foffset) :
        _file(file), foffset(foffset) {}
    virtual ~map_file_page_read() {};
};

class map_file_page_mmap : public page_allocator {
private:
    file* _file;
    off_t _foffset;
    bool _shared;

public:
    map_file_page_mmap(file *file, off_t off, bool shared) : _file(file), _foffset(off), _shared(shared) {}
    virtual ~map_file_page_mmap() {};

    virtual bool map(uintptr_t offset, hw_ptep<0> ptep,  pt_element<0> pte, bool write) override {
        return _file->map_page(offset + _foffset, ptep, pte, write, _shared);
    }
    virtual bool map(uintptr_t offset, hw_ptep<1> ptep, pt_element<1> pte, bool write) override {
        return _file->map_page(offset + _foffset, ptep, pte, write, _shared);
    }
    virtual bool unmap(void *addr, uintptr_t offset, hw_ptep<0> ptep) override {
        return _file->put_page(addr, offset + _foffset, ptep);
    }
    virtual bool unmap(void *addr, uintptr_t offset, hw_ptep<1> ptep) override {
        return _file->put_page(addr, offset + _foffset, ptep);
    }
};

uintptr_t allocate(vma *v, uintptr_t start, size_t size, bool search)
{
    if (search) {
        // search for unallocated hole around start
        if (!start) {
            start = 0x200000000000ul;
        }
        start = find_hole(start, size);
    } else {
        // we don't know if the given range is free, need to evacuate it first
        evacuate(start, start+size);
    }
    v->set(start, start+size);

    cur_vma_list().insert(*v);
    WITH_LOCK(cur_vma_range_set_mutex().for_write()) {
        cur_vma_range_set().insert(vma_range(v));
    }

    return start;
}

inline bool in_vma_range(void* addr)
{
    return addr < debug_base;
}

void vpopulate(void* addr, size_t size)
{
    assert(!in_vma_range(addr));
    WITH_LOCK(page_table_high_mutex) {
        initialized_anonymous_page_provider map;
        operate_range(populate<>(&map, perm_rwx), addr, size);
    }
}

void vdepopulate(void* addr, size_t size)
{
    assert(!in_vma_range(addr));
    WITH_LOCK(page_table_high_mutex) {
        initialized_anonymous_page_provider map;
        operate_range(unpopulate<>(&map), addr, size);
    }
}

#if CONF_fork
namespace stack_window {

static_assert(base >> 39 > pml4_app_last && (base + size - 1) >> 39 == base >> 39,
              "the stack window must lie in one kernel top-level slot, which fork() shares");
static_assert(base >= debug_mem_area_base && base + size <= debug_mem_area_base + mem_area_size,
              "the stack window must lie outside the linear map, in the debug area");

static bool ready;
static mutex window_mutex;
static uintptr_t next = base;
// Freed ranges, reused only for stacks of the same page count (there are only a
// handful of stack sizes), so no coalescing is needed.
static std::unordered_map<size_t, std::vector<uintptr_t>> free_ranges;

void init()
{
    // The window lies in the debug area, which the debug allocator then owns.
    if (CONF_memory_debug) {
        return;
    }
    // Install the window's second-level table in the kernel root now, before
    // any fork(): children copy their parent's top-level entries, so a table
    // created after a fork would be invisible to the children forked earlier.
    WITH_LOCK(page_table_high_mutex) {
        auto pml4 = phys_cast<pt_element<3>>(kernel_pt_root_phys());
        auto top = hw_ptep<3>::force(&pml4[base >> 39]);
        assert(top.read().empty());   // nothing else may map this slot
        allocate_intermediate_level(top);
    }
    ready = true;
}

void* alloc(size_t bytes)
{
    if (!ready) {
        return nullptr;
    }
    // The bookkeeping below must not land in a forked caller's private heap.
    fork_arena::kernel_heap_scope kh;
    bytes = align_up(bytes, page_size);
    uintptr_t va = 0;
    WITH_LOCK(window_mutex) {
        auto& fl = free_ranges[bytes];
        if (!fl.empty()) {
            va = fl.back();
            fl.pop_back();
        } else if (next + bytes <= base + size) {
            va = next;
            next += bytes;
        }
    }
    if (!va) {
        return nullptr;
    }
    // Map writable, non-executable 4K pages, each from alloc_page().  Fully
    // populated: stacks are used with preemption disabled, where a fault is
    // illegal.
    WITH_LOCK(page_table_high_mutex) {
        initialized_anonymous_page_provider map;
        operate_range(populate_small<>(&map, perm_rw), reinterpret_cast<void*>(va), bytes);
    }
    return reinterpret_cast<void*>(va);
}

// Clear the window's 4K leaf entries and remember their pages, so they can be
// freed only after every CPU has dropped its translations.
class clear_window_pages : public vma_operation<allocate_intermediate_opt::no, skip_empty_opt::yes> {
public:
    explicit clear_window_pages(std::vector<void*>& pages) : _pages(pages) {}
    template<int N>
    bool page(hw_ptep<N> ptep, uintptr_t offset) {
        assert(!pt_level_traits<N>::large_capable::value);   // always 4K pages
        _pages.push_back(phys_to_virt(clear_pte(ptep).addr()));
        return true;
    }
    unsigned nr_page_sizes(void) { return 1; }
private:
    std::vector<void*>& _pages;
};

void free(void* p, size_t bytes)
{
    fork_arena::kernel_heap_scope kh;
    bytes = align_up(bytes, page_size);
    std::vector<void*> pages;
    pages.reserve(bytes / page_size);
    WITH_LOCK(page_table_high_mutex) {
        operate_range(clear_window_pages(pages), p, bytes);
    }
    // A double free (or a wrong size) finds unmapped pages: free_ranges holds
    // only the VA, so pushing it again would hand one range out twice.
    if (pages.size() != bytes / page_size) {
        abort("stack_window::free(%p, %zu): %zu of %zu pages mapped\n",
              p, bytes, pages.size(), bytes / page_size);
    }
    // Not the lazy flush_tlb_all(): called from an application thread, it
    // lets a CPU running its idle thread flush at its next switch, and these
    // pages are freed now.  A stale translation left there would reach a page
    // after it is reused.
    flush_tlb_all_cpus();
    for (auto pg : pages) {
        memory::free_page(pg);
    }
    WITH_LOCK(window_mutex) {
        free_ranges[bytes].push_back(reinterpret_cast<uintptr_t>(p));
    }
}

}
#endif

void vcleanup(void* addr, size_t size)
{
    assert(!in_vma_range(addr));
    WITH_LOCK(page_table_high_mutex) {
        cleanup_intermediate_pages cleaner;
        operate_range(cleaner, addr, addr, size);
    }
}

static void depopulate(void* addr, size_t length)
{
    length = align_up(length, mmu::page_size);
    auto start = reinterpret_cast<uintptr_t>(addr);
    auto range = find_intersecting_vmas(addr_range(start, start + length));
    for (auto i = range.first; i != range.second; ++i) {
        i->operate_range(unpopulate<>(i->page_ops()), reinterpret_cast<void*>(start), std::min(length, i->size()));
        start += i->size();
        length -= i->size();
    }
}

static void nohugepage(void* addr, size_t length)
{
    length = align_up(length, mmu::page_size);
    auto start = reinterpret_cast<uintptr_t>(addr);
    auto range = find_intersecting_vmas(addr_range(start, start + length));
    for (auto i = range.first; i != range.second; ++i) {
        if (!i->has_flags(mmap_small)) {
            i->update_flags(mmap_small);
            i->operate_range(splithugepages(), reinterpret_cast<void*>(start), std::min(length, i->size()));
        }
        start += i->size();
        length -= i->size();
    }
}

// Re-enable huge pages for a VMA range (inverse of nohugepage).
// Clears the mmap_small flag so subsequent page faults use 2MB huge pages.
// Already-faulted 4KB pages remain mapped until evicted; new faults use huge pages.
static void hugepage(void* addr, size_t length)
{
    length = align_up(length, mmu::page_size);
    auto start = reinterpret_cast<uintptr_t>(addr);
    auto range = find_intersecting_vmas(addr_range(start, start + length));
    for (auto i = range.first; i != range.second; ++i) {
        if (i->has_flags(mmap_small)) {
            i->clear_flags(mmap_small);
        }
        start += i->size();
        length -= i->size();
    }
}

error advise(void* addr, size_t size, int advice)
{
    PREVENT_STACK_PAGE_FAULT
    WITH_LOCK(cur_vma_list_mutex().for_write()) {
        if (!ismapped(addr, size)) {
            return make_error(ENOMEM);
        }
        if (advice == advise_dontneed) {
            depopulate(addr, size);
            return no_error();
        } else if (advice == advise_nohugepage) {
            nohugepage(addr, size);
            return no_error();
        } else if (advice == advise_hugepage) {
            hugepage(addr, size);
            return no_error();
        }
        return make_error(EINVAL);
    }
}

template<account_opt Account = account_opt::no>
ulong populate_vma(vma *vma, void *v, size_t size, bool write = false)
{
    page_allocator *map = vma->page_ops();
    auto total = vma->has_flags(mmap_small) ?
        vma->operate_range(populate_small<Account>(map, vma->perm(), write, vma->map_dirty()), v, size) :
        vma->operate_range(populate<Account>(map, vma->perm(), write, vma->map_dirty()), v, size);

    // On some architectures, the cpu data and instruction caches are separate (non-unified)
    // and therefore it might be necessary to synchronize data cache with instruction cache
    // after populating vma with executable code.
    if (vma->perm() & perm_exec) {
        synchronize_cpu_caches(v, size);
    }

    return total;
}

void* map_anon(const void* addr, size_t size, unsigned flags, unsigned perm)
{
    bool search = !(flags & mmap_fixed);
    size = align_up(size, mmu::page_size);
    auto start = reinterpret_cast<uintptr_t>(addr);
#if CONF_fork
    // The vma object is inserted into THIS address space's owned_vmas and later
    // disposed by destroy_address_space() -- which runs on the REAPER thread in
    // AS0, not in this child's AS.  If the vma lived in the child's COW fork
    // arena (arena_base 0x3000..), its VA is not mapped in the reaper's AS, so
    // the reaper's intrusive-list walk (clear_and_dispose) dereferences an
    // unmapped/garbage pointer -> null-deref fault in destroy_address_space.
    // Force the vma onto the shared identity kernel heap, exactly like the
    // clone-path vmas built in clone_address_space (which are already under a
    // kernel_heap_scope for the same reason).
    fork_arena::kernel_heap_scope kh;
#endif
    auto* vma = new mmu::anon_vma(addr_range(start, start + size), perm, flags);
    PREVENT_STACK_PAGE_FAULT
    SCOPE_LOCK(cur_vma_list_mutex().for_write());
    auto v = (void*) allocate(vma, start, size, search);
#if CONF_fork
    // allocate() may have RELOCATED a searched (addr==NULL) mapping to a hole,
    // so the vma's real start VA is only known now.  A shared-anon provider
    // keys the global registry on the absolute page VA (start + offset), so it
    // must be told the final base -- otherwise every AS keys off base 0 and
    // the parent vs. the fork children disagree.  (split/clone construct with
    // an explicit range, so only this searched path needs the fixup.)
    vma->update_shared_base();
#endif
    if (flags & mmap_populate) {
        auto mapped = populate_vma<account_opt::yes>(vma, v, size);
        if ((flags & mmap_huge) && mapped < size) {
            // MAP_HUGETLB strict mode: huge page allocation failed for some pages.
            // Free the partially-mapped region and signal ENOMEM to the caller.
            // Evacuate the address actually chosen by allocate(), not the
            // requested hint (which is 0 for an unhinted mmap).
            auto allocated = reinterpret_cast<uintptr_t>(v);
            evacuate(allocated, allocated + size);
            return nullptr;
        }
    }
    return v;
}

std::unique_ptr<file_vma> default_file_mmap(file* file, addr_range range, unsigned flags, unsigned perm, off_t offset)
{
    return std::unique_ptr<file_vma>(new file_vma(range, perm, flags, file, offset, new map_file_page_read(file, offset)));
}

std::unique_ptr<file_vma> map_file_mmap(file* file, addr_range range, unsigned flags, unsigned perm, off_t offset)
{
    return std::unique_ptr<file_vma>(new file_vma(range, perm, flags, file, offset, new map_file_page_mmap(file, offset, flags & mmap_shared)));
}

void* map_file(const void* addr, size_t size, unsigned flags, unsigned perm,
              fileref f, f_offset offset)
{
    bool search = !(flags & mmu::mmap_fixed);
    size = align_up(size, mmu::page_size);
    auto start = reinterpret_cast<uintptr_t>(addr);
#if CONF_fork
    // Same rule as map_anon: the file_vma (and its map_file_page_* allocator)
    // is disposed cross-AS by destroy_address_space() on the reaper thread, so
    // it must live on the shared identity heap, not the child's COW arena.
    fork_arena::kernel_heap_scope kh;
#endif
    auto *vma = f->mmap(addr_range(start, start + size), flags | mmap_file, perm, offset).release();
    void *v;
    PREVENT_STACK_PAGE_FAULT
    WITH_LOCK(cur_vma_list_mutex().for_write()) {
        v = (void*) allocate(vma, start, size, search);
        if (flags & mmap_populate) {
            populate_vma(vma, v, std::min(size, align_up(::size(f), page_size)));
        }
    }
    return v;
}

// Is the whole [start, end) range free of any vma?  Caller must hold
// vma_list_mutex for read or write.
static bool range_is_free(uintptr_t start, uintptr_t end)
{
    auto range = find_intersecting_vmas(addr_range(start, end));
    return range.first == range.second;
}

bool intersects_vma(uintptr_t start, uintptr_t end)
{
    // An allocation made while this thread holds the lock for write (a vma
    // split in mprotect or munmap) reaches here too.
    auto &m = cur_vma_list_mutex();
    if (m.wowned()) {
        return !range_is_free(start, end);
    }
    SCOPE_LOCK(m.for_read());
    return !range_is_free(start, end);
}

// Snapshot of the source mapping taken under the vma lock so the rest of
// mremap() can operate through the public (self-locking) primitives without
// holding vma_list_mutex across nested locking calls.
struct mremap_src {
    bool ok;          // false => source is not a single, fully-mapped vma
    unsigned perm;
    unsigned flags;
    bool is_file;
    bool tail_free;   // region immediately after the source is unmapped
    fileref file;
    f_offset offset;
};

static mremap_src inspect_mremap_src(uintptr_t start, size_t size, size_t grow)
{
    mremap_src s{};
    PREVENT_STACK_PAGE_FAULT
    SCOPE_LOCK(vma_list_mutex.for_read());
    auto i = find_intersecting_vma(start);
    if (i == vma_list.end() ||
        i->start() > start || i->end() < start + size) {
        s.ok = false;
        return s;
    }
    s.ok = true;
    s.perm = i->perm();
    s.flags = i->flags();
    auto* fvma = dynamic_cast<file_vma*>(&*i);
    s.is_file = fvma != nullptr;
    if (fvma) {
        s.file = fvma->file();
        // offset() is the file offset of the vma's *start*; when start lies in
        // the middle of the vma the source page's offset is shifted by the
        // in-vma distance, otherwise a sub-range remap would re-derive the
        // wrong file bytes.
        s.offset = fvma->offset() + (start - i->start());
    }
    uintptr_t end = start + size;
    s.tail_free = (i->end() == end) && range_is_free(end, end + grow);
    return s;
}

// mremap(2): resize (and possibly move) an existing mapping.  Returns the new
// address on success, or MAP_FAILED with errno set.  Only a single, wholly
// mapped source vma is supported (Linux requires the old range to fall in one
// mapping too); a range spanning several vmas or a hole yields EFAULT.
//
// TODO: anon and file-backed mappings are handled; the move path preserves
// the mapping type/perm/flags (file offset for file vmas).  MREMAP_FIXED is not
// supported yet (returns EINVAL) -- add when a real caller needs it.
void* mremap(void* old_addr, size_t old_size, size_t new_size, unsigned flags)
{
    auto old_start = reinterpret_cast<uintptr_t>(old_addr);
    // Reject sizes that overflow when page-aligned, or an address range that
    // wraps, before any arithmetic uses them (align_up can wrap near SIZE_MAX,
    // which would make later range checks misjudge the source as mapped).
    if (old_size > SIZE_MAX - page_size || new_size > SIZE_MAX - page_size) {
        errno = EINVAL;
        return MAP_FAILED;
    }
    old_size = align_up(old_size, page_size);
    new_size = align_up(new_size, page_size);
    if (old_start > SIZE_MAX - old_size || old_start > SIZE_MAX - new_size) {
        errno = EINVAL;
        return MAP_FAILED;
    }

    if (new_size == 0 || (flags & MREMAP_FIXED)) {
        errno = EINVAL;
        return MAP_FAILED;
    }
    // old_size == 0 is only meaningful on Linux for creating a fresh mirror of
    // a shareable mapping; we do not implement that, and a zero old_size would
    // otherwise "grow" from nothing or munmap a zero-length tail.  Reject it.
    if (old_size == 0) {
        errno = EINVAL;
        return MAP_FAILED;
    }

    size_t grow = new_size > old_size ? new_size - old_size : 0;
    auto src = inspect_mremap_src(old_start, old_size, grow);
    if (!src.ok) {
        errno = EFAULT;
        return MAP_FAILED;
    }

    // Shrink or no-op: drop the tail in place, address is unchanged.
    if (new_size <= old_size) {
        if (new_size < old_size) {
            // The source range was verified wholly mapped above, so this cannot
            // fail with EINVAL; treat any error defensively as ENOMEM rather
            // than reporting a success that left the mapping unchanged.
            auto e = munmap(reinterpret_cast<void*>(old_start + new_size),
                            old_size - new_size);
            if (e.bad()) {
                e.to_libc();
                return MAP_FAILED;
            }
        }
        return old_addr;
    }

    // Grow.  Try to extend in place if the following region is free.
    uintptr_t old_end = old_start + old_size;
    if (src.tail_free) {
        unsigned f = (src.flags | mmap_fixed) & ~mmap_populate;
        // The tail_free result from inspect_mremap_src() was computed under a
        // read lock that has since been released; a concurrent mmap/stack
        // allocation could have taken [old_end, old_end+grow) since then.  A
        // plain mmap_fixed map would *evacuate* (destroy) whatever is now
        // there.  So re-verify the range is free while holding the write lock,
        // and only then insert the tail vma - atomically, so nothing can slip
        // in between the check and the map.  If it is no longer free, fall
        // through to the move path.
        bool grew = false;
        {
            PREVENT_STACK_PAGE_FAULT
            WITH_LOCK(vma_list_mutex.for_write()) {
                if (range_is_free(old_end, old_end + grow)) {
                    addr_range tr(old_end, old_end + grow);
#if CONF_fork
                    fork_arena::kernel_heap_scope kh;   // see map_anon
#endif
                    // Build the vma exactly as map_file()/map_anon() do (via
                    // the file's own mmap() for file-backed, so the correct
                    // page-ops are installed), then allocate() with
                    // search=false.  The range was verified free under this
                    // same write lock, so allocate evacuates nothing and no
                    // concurrent mapping can be clobbered.
                    mmu::vma* vma = src.is_file
                        ? src.file->mmap(tr, f | mmap_file, src.perm,
                                         src.offset + old_size).release()
                        : (mmu::vma*) new mmu::anon_vma(tr, src.perm, f);
                    allocate(vma, old_end, grow, false);
                    grew = true;
                }
            }
        }
        if (grew) {
            return old_addr;
        }
    }

    if (!(flags & MREMAP_MAYMOVE)) {
        errno = ENOMEM;
        return MAP_FAILED;
    }

    // Move: allocate a fresh region of the new size, migrate the contents,
    // then unmap the old one.  Both mappings coexist briefly during the copy.
    // The new region goes wherever there is room, however the source was
    // placed: with mmap_fixed, map_anon(nullptr)/map_file(nullptr) would map
    // it at address 0.
    unsigned f = src.flags & ~(mmap_populate | mmap_fixed);
    if (src.is_file) {
        // A writable MAP_PRIVATE file mapping may hold COW-dirtied pages whose
        // modifications live only in this mapping's private copies.  Re-deriving
        // them from the file during the move would silently lose those writes,
        // and a naive populate+memcpy across the page-cache COW machinery
        // faults.  Until a correct private-dirty-page copy exists, refuse the
        // move rather than corrupt data.
        // TODO: copy private dirty pages across and drop this guard.
        if ((src.flags & mmap_shared) == 0 && (src.perm & perm_write)) {
            errno = EINVAL;
            return MAP_FAILED;
        }
        // File-backed move: remap the file at the new address with the same
        // offset; the fault path re-attaches pages from the (shared) page
        // cache and serves the grown tail from the file / zero past EOF.
        void* n = map_file(nullptr, new_size, f, src.perm, src.file, src.offset);
        if (!n || n == MAP_FAILED) {
            errno = ENOMEM;
            return MAP_FAILED;
        }
        munmap(old_addr, old_size);
        return n;
    }

    void* n = map_anon(nullptr, new_size, f | mmap_populate, src.perm);
    if (!n || n == MAP_FAILED) {
        errno = ENOMEM;
        return MAP_FAILED;
    }
    memcpy(n, old_addr, old_size);
    munmap(old_addr, old_size);
    return n;
}

bool is_linear_mapped(const void *addr, size_t size)
{
    if ((addr >= elf_start) && (addr + size <= elf_start + elf_size)) {
        return true;
    }
    return addr >= phys_mem;
}

// Checks if the entire given memory region is mmap()ed (in vma_list).
bool ismapped(const void *addr, size_t size)
{
    uintptr_t start = (uintptr_t) addr;
    uintptr_t end = start + size;

    auto range = find_intersecting_vmas(addr_range(start, end));
    for (auto p = range.first; p != range.second; ++p) {
        if (p->start() > start)
            return false;
        start = p->end();
        if (start >= end)
            return true;
    }
    return false;
}

// Checks if the entire given memory region is readable.
bool isreadable(void *addr, size_t size)
{
    char *end = align_up((char *)addr + size, mmu::page_size);
    char tmp;
    for (char *p = (char *)addr; p < end; p += mmu::page_size) {
        if (!safe_load(p, tmp))
            return false;
    }
    return true;
}

bool access_fault(vma& vma, unsigned int error_code)
{
    auto perm = vma.perm();
    if (mmu::is_page_fault_insn(error_code)) {
        return !(perm & perm_exec);
    }

    if (mmu::is_page_fault_write(error_code)) {
        return !(perm & perm_write);
    }

    return !(perm & perm_read);
}

TRACEPOINT(trace_mmu_vm_fault, "addr=%p, error_code=%x", uintptr_t, unsigned int);
TRACEPOINT(trace_mmu_vm_fault_sigsegv, "addr=%p, error_code=%x, %s", uintptr_t, unsigned int, const char*);
TRACEPOINT(trace_mmu_vm_fault_ret, "addr=%p, error_code=%x", uintptr_t, unsigned int);
#if CONF_lazy_stack
TRACEPOINT(trace_mmu_vm_stack_fault, "thread=%d, addr=%p, page_no=%d", unsigned int, uintptr_t, unsigned int);
#endif

static void vm_sigsegv(uintptr_t addr, int code, exception_frame* ef)
{
    void *pc = ef->get_pc();
    if (pc >= text_start && pc < text_end) {
        debug_ll("page fault outside application, addr: 0x%016lx\n", addr);
        dump_registers(ef);
        abort();
    }
    osv::handle_mmap_fault(addr, SIGSEGV, code, ef);
}

static void vm_sigbus(uintptr_t addr, exception_frame* ef)
{
    osv::handle_mmap_fault(addr, SIGBUS, BUS_ADRERR, ef);
}

// --- fork COW write-fault resolver ----------------------------------------
#if CONF_fork
//
// Walk the CURRENT address space's page tables to the 4K leaf for `addr`,
// returning a pointer to the leaf pt_element table + the index, or nullptr if
// there is no present 4K leaf (empty entry or a large page).  The walk takes no
// lock of its own.  Every caller but one holds the address space's vmas_mutex,
// and the page-table pages of the vma range are freed only under that lock held
// for write or when the address space is destroyed.  The exception is the
// write-fault peek in vm_fault(), which walks with no lock held; vm_fault()
// acts on its answer only after checking the leaf again under vmas_mutex.
// handle_cow_write_fault() and the write-fault classifier share this so the
// walk is written once.
static pt_element<0> *walk_to_leaf(uintptr_t addr, unsigned &i0_out)
{
    // current_pt_root() returns the synthetic top (level-4) entry; follow it to
    // the PML4 page (level-3 entries) and walk down to the 4K leaf (level 0).
    pt_element<4> *top = current_pt_root();
    if (top->empty()) return nullptr;
    auto pml4 = phys_cast<pt_element<3>>(top->next_pt_addr());
    unsigned i3 = pt_index(reinterpret_cast<void*>(addr), 3); // PML4 index
    pt_element<3> e3 = pml4[i3];
    if (e3.empty() || e3.large()) return nullptr;
    auto pdpt = phys_cast<pt_element<2>>(e3.next_pt_addr());
    unsigned i2 = pt_index(reinterpret_cast<void*>(addr), 2);
    pt_element<2> e2 = pdpt[i2];
    if (e2.empty() || e2.large()) return nullptr;
    auto pd = phys_cast<pt_element<1>>(e2.next_pt_addr());
    unsigned i1 = pt_index(reinterpret_cast<void*>(addr), 1);
    pt_element<1> e1 = pd[i1];
    if (e1.empty() || e1.large()) return nullptr; // 2 MB pages are not COW here
    auto pt = phys_cast<pt_element<0>>(e1.next_pt_addr());
    i0_out = pt_index(reinterpret_cast<void*>(addr), 0);
    return pt;
}

// Fast, lock-free classifier for a write fault: does the current AS already
// hold a resident, private copy-on-write leaf at `addr` that needs the
// AS-wide write lock to copy?  A shared-anon page (present + pte_shared,
// installed writable through the lock-free registry) is NOT a COW page and
// never needs the AS-wide write lock -- neither does a not-yet-resident
// first-touch fault (the for_read fault path installs it).  Only a genuine
// private-COW leaf answers true here.  Generic: this holds for ANY
// MAP_SHARED|MAP_ANONYMOUS-across-fork mapping, no workload awareness.
static bool write_fault_needs_cow_lock(uintptr_t addr)
{
    unsigned i0;
    pt_element<0> *pt = walk_to_leaf(addr, i0);
    if (!pt) return false;
    pt_element<0> e0 = pt[i0];
    if (e0.empty()) return false;
    // A page-cache leaf is resolved by the vma's own fault path (the page
    // cache unregisters the slot, or promotes a MAP_SHARED page), not copied.
    return pte_is_cow(e0) && !e0.sw_bit(pte_pagecache);
}

// Walk the CURRENT address space's page table to the leaf PTE for `addr`.  If
// it is a copy-on-write page (write-protected + cow bit, set by
// clone_address_space), allocate a fresh page, copy the shared page's contents
// into it, and install it writable in this AS only -- so the faulting side
// (parent or child) gets its own private copy.  Returns true if it handled a
// COW fault.
static bool handle_cow_write_fault(uintptr_t addr)
{
    unsigned i0;
    pt_element<0> *pt = walk_to_leaf(addr, i0);
    if (!pt) return false;
    pt_element<0> e0 = pt[i0];
    if (e0.empty()) return false;
    if (!pte_is_cow(e0)) return false;
    // A page-cache page: copying it here would leave the page cache holding
    // &pt[i0] as a mapping of its page, and the next drop of that page would
    // clear this process's private copy.  The vma fault path handles it.
    if (e0.sw_bit(pte_pagecache)) return false;

    // A frame that belongs to its file (pte_shared): copy away from it, and
    // never write it in place or free it.
    bool file_owned = e0.sw_bit(pte_shared);

    // Every other address space has dropped this frame: write it in place.
    // No one can add a mapper meanwhile: that takes a fork of this address
    // space, and the caller holds its vma lock for write.
    auto c = cow_count(e0.addr());
    if (!file_owned && c && c->load(std::memory_order_acquire) == 0) {
        pt_element<0> npte = pte_mark_cow(e0, false);
        npte.set_writable(true);
        pt[i0] = npte;
        flush_tlb_as(current_address_space(), addr, page_size);
        return true;
    }

    // Copy the shared page into a fresh private page.
    void *shared = phys_to_virt(e0.addr());
    void *priv = memory::alloc_page();
    memcpy(priv, shared, page_size);

    // Install the private page writable, clearing the cow bit, in THIS AS only.
    pt_element<0> npte = make_leaf_pte(hw_ptep<0>::force(&pt[i0]),
                                       virt_to_phys(priv), perm_rwx);
    npte = pte_mark_cow(npte, false);
    npte.set_writable(true);
    pt[i0] = npte;
    flush_tlb_as(current_address_space(), addr, page_size);
    if (!file_owned && !cow_put(e0.addr())) {
        // The other mappers dropped the frame while we copied it.
        memory::free_page(shared);
    }
    return true;
}

long fork_cow_mappers(const void *addr)
{
    SCOPE_LOCK(cur_vma_list_mutex().for_read());
    unsigned i0;
    pt_element<0> *pt = walk_to_leaf(reinterpret_cast<uintptr_t>(addr), i0);
    if (!pt || pt[i0].empty()) {
        return -1;
    }
    auto c = cow_count(pt[i0].addr());
    return c ? c->load(std::memory_order_acquire) : -1;
}
#endif // CONF_fork

void vm_fault(uintptr_t addr, exception_frame* ef)
{
#if CONF_fork
    // Page-fault servicing is KERNEL work: the pagecache pages, cached_page
    // bookkeeping and filesystem (e.g. ROFS) demand-paging buffers it allocates
    // are shared kernel infrastructure that must be identity-mapped and must
    // never be a COW fork-arena page.  Critically, this handler runs while
    // holding vma_list_mutex and may already be nested one exception deep;
    // touching a fresh (not-yet-faulted) arena page here would take ANOTHER
    // page fault, exceeding exception_depth and asserting.  Force the identity
    // kernel heap for the whole fault path so no arena page is ever allocated
    // or first-touched while servicing a fault.
    fork_arena::kernel_heap_scope kh;
#endif
    trace_mmu_vm_fault(addr, ef->get_error());
    if (fast_sigsegv_check(addr, ef)) {
        // The page is mapped, but doesn't allow the access (or, on x64, a
        // reserved bit is set in its page table entry, a corrupt page table).
        vm_sigsegv(addr, SEGV_ACCERR, ef);
        trace_mmu_vm_fault_sigsegv(addr, ef->get_error(), "fast");
        return;
    }
#if CONF_lazy_stack
    auto stack = sched::thread::current()->get_stack_info();
    void *v_addr = reinterpret_cast<void*>(addr);
    if (v_addr >= stack.begin && v_addr < stack.begin + stack.size) {
        trace_mmu_vm_stack_fault(sched::thread::current()->id(), addr,
            ((u64)(stack.begin + stack.size - addr)) / 4096);
    }
#endif
    // The signal reports the faulting address itself, as on Linux.
    uintptr_t fault_addr = addr;
    addr = align_down(addr, mmu::page_size);

#if CONF_fork
    // Resolve against the CURRENT thread's address space (child AS after fork,
    // else AS0).  A COW write fault copies the page privately for this side.
    address_space *as = kernel_address_space();
    {
        auto t = sched::thread::current();
        if (t && t->address_space()) {
            as = t->address_space();
        }
    }

    // First handle a copy-on-write write fault (fork private mappings): the
    // page is present but write-protected with the cow bit -- copy it.
    //
    // Only a genuine PRIVATE-COW leaf needs the AS-wide write lock (to make the
    // private copy).  A shared-anon write fault (MAP_SHARED|ANON across fork)
    // resolves its ONE shared physical page lock-free through the registry and
    // installs a writable pte_shared PTE under the for_read fault path -- it
    // never needs the AS-wide write lock.  A not-yet-resident first-touch fault
    // is likewise handled by for_read.  Peek the leaf PTE lock-free and skip
    // the exclusive lock unless the leaf is really COW, so shared-anon faults
    // no longer serialize behind the AS-wide writer.
    bool cow_raced;
    do {
        if (mmu::is_page_fault_write(ef->get_error()) &&
                write_fault_needs_cow_lock(addr)) {
            PREVENT_STACK_PAGE_FAULT
            WITH_LOCK(as->vmas_mutex->for_write()) {
                // A COW page in a vma that does not allow the write (it was
                // read-only at the fork, or mprotect()ed since) is a SIGSEGV
                // below, not a copy.  A COW page outside every vma (kernel
                // memory in an application slot) is resolved as before.
                auto v = find_intersecting_vma_in(*as->vmas, addr);
                if ((v == as->vmas->end() || !access_fault(*v, ef->get_error())) &&
                        handle_cow_write_fault(addr)) {
                    trace_mmu_vm_fault_ret(addr, ef->get_error());
                    return;
                }
            }
        }

        cow_raced = false;
        WITH_LOCK(as->vmas_mutex->for_read()) {
            // A fork may have COW-protected the leaf again since we checked it
            // (another thread resolved the first COW fault, then a fork ran).
            // vma->fault() must not see a COW leaf: for a private file mapping
            // it would replace this AS's written private page with the file's
            // bytes.  The fork holds the lock for write, so this check is
            // stable while we hold it for read.
            auto vma = find_intersecting_vma_in(*as->vmas, addr);
            bool denied = vma != as->vmas->end() && access_fault(*vma, ef->get_error());
            if (!denied && mmu::is_page_fault_write(ef->get_error()) &&
                    write_fault_needs_cow_lock(addr)) {
                cow_raced = true;
                continue;
            }
            if (vma == as->vmas->end() || denied) {
                // As in the path without fork: an empty marker at an edge of
                // the address space maps nothing.
                bool mapped = vma != as->vmas->end() && addr < vma->end();
                vm_sigsegv(fault_addr, mapped ? SEGV_ACCERR : SEGV_MAPERR, ef);
                trace_mmu_vm_fault_sigsegv(addr, ef->get_error(), "slow");
                return;
            }
            vma->fault(fault_addr, ef);
        }
    } while (cow_raced);
    trace_mmu_vm_fault_ret(addr, ef->get_error());
#else // !CONF_fork -- original single-address-space fault path
    WITH_LOCK(vma_list_mutex.for_read()) {
        auto vma = find_intersecting_vma(addr);
        // find_intersecting_vma() can also return one of the empty markers
        // at the edges of the address space - the one at 0 for any address
        // in the first page - which maps nothing.
        bool mapped = vma != vma_list.end() && addr < vma->end();
        if (!mapped || access_fault(*vma, ef->get_error())) {
            vm_sigsegv(fault_addr, mapped ? SEGV_ACCERR : SEGV_MAPERR, ef);
            trace_mmu_vm_fault_sigsegv(addr, ef->get_error(), "slow");
            return;
        }
        vma->fault(fault_addr, ef);
    }
    trace_mmu_vm_fault_ret(addr, ef->get_error());
#endif // CONF_fork
}

vma::vma(addr_range range, unsigned perm, unsigned flags, bool map_dirty, page_allocator *page_ops)
    : _range(align_down(range.start(), mmu::page_size), align_up(range.end(), mmu::page_size))
    , _perm(perm)
    , _flags(flags)
    , _map_dirty(map_dirty)
    , _page_ops(page_ops)
{
}

vma::~vma()
{
}

void vma::set(uintptr_t start, uintptr_t end)
{
    _range = addr_range(align_down(start, mmu::page_size), align_up(end, mmu::page_size));
}

void vma::protect(unsigned perm)
{
    _perm = perm;
}

uintptr_t vma::start() const
{
    return _range.start();
}

uintptr_t vma::end() const
{
    return _range.end();
}

void* vma::addr() const
{
    return reinterpret_cast<void*>(_range.start());
}

uintptr_t vma::size() const
{
    return _range.end() - _range.start();
}

unsigned vma::perm() const
{
    return _perm;
}

unsigned vma::flags() const
{
    return _flags;
}

void vma::update_flags(unsigned flag)
{
    assert(cur_vma_list_mutex().wowned());
    _flags |= flag;
}

void vma::clear_flags(unsigned flag)
{
    assert(cur_vma_list_mutex().wowned());
    _flags &= ~flag;
}

bool vma::has_flags(unsigned flag)
{
    return _flags & flag;
}

template<typename T> ulong vma::operate_range(T mapper, void *addr, size_t size)
{
    return mmu::operate_range(mapper, reinterpret_cast<void*>(start()), addr, size);
}

template<typename T> ulong vma::operate_range(T mapper)
{
    void *addr = reinterpret_cast<void*>(start());
    return mmu::operate_range(mapper, addr, addr, size());
}

bool vma::map_dirty()
{
    return _map_dirty;
}

void vma::fault(uintptr_t addr, exception_frame *ef)
{
    addr = align_down(addr, page_size);
    auto hp_start = align_up(_range.start(), huge_page_size);
    auto hp_end = align_down(_range.end(), huge_page_size);
    size_t size;
    if (!has_flags(
#if CONF_memory_jvm_balloon
mmap_jvm_balloon|
#endif
mmap_small) && (hp_start <= addr && addr < hp_end)) {
        addr = align_down(addr, huge_page_size);
        size = huge_page_size;
    } else {
        size = page_size;
    }

#if CONF_memory_jvm_balloon
    auto total =
#endif
    populate_vma<account_opt::yes>(this, (void*)addr, size,
        mmu::is_page_fault_write(ef->get_error()));

#if CONF_memory_jvm_balloon
    if (_flags & mmap_jvm_heap) {
        memory::stats::on_jvm_heap_alloc(total);
    }
#endif
}

page_allocator* vma::page_ops()
{
    return _page_ops;
}

static uninitialized_anonymous_page_provider page_allocator_noinit;
static initialized_anonymous_page_provider page_allocator_init;
static page_allocator *page_allocator_noinitp = &page_allocator_noinit, *page_allocator_initp = &page_allocator_init;

anon_vma::anon_vma(addr_range range, unsigned perm, unsigned flags)
    : vma(range, perm, flags, true,
          (flags & mmap_huge)          ? page_allocator_huge_onlyp :
          (flags & mmap_uninitialized) ? page_allocator_noinitp    :
                                         page_allocator_initp)
{
#if CONF_fork
    // Anonymous MAP_SHARED must be coherent across fork (PG shared_buffers).
    // Back it with a per-vma shared_anon_page_provider keyed on the vma's start
    // VA -> a process-global registry, so every fork AS resolves a given page
    // to the SAME physical frame.  (Huge / uninitialized anon are not on the
    // shared_buffers path and keep their existing providers.)  The provider is
    // owned by this vma and freed in ~anon_vma.  _range is already aligned by
    // the base ctor, so start() is the correct base.
    if ((flags & mmap_shared) && !(flags & mmap_huge) && !(flags & mmap_uninitialized)) {
        _page_ops = new shared_anon_page_provider(start());
    }
#endif
}

#if CONF_fork
anon_vma::~anon_vma()
{
    if ((_flags & mmap_shared) && !(_flags & mmap_huge) && !(_flags & mmap_uninitialized)) {
        delete static_cast<shared_anon_page_provider*>(_page_ops);
    }
}
#endif

#if CONF_fork
void anon_vma::update_shared_base()
{
    if ((_flags & mmap_shared) && !(_flags & mmap_huge) && !(_flags & mmap_uninitialized)) {
        static_cast<shared_anon_page_provider*>(_page_ops)->set_base(start());
    }
}
#endif

void anon_vma::split(uintptr_t edge)
{
    if (edge <= _range.start() || edge >= _range.end()) {
        return;
    }
#if CONF_fork
    fork_arena::kernel_heap_scope kh;   // see map_anon
#endif
    vma* n = new anon_vma(addr_range(edge, _range.end()), _perm, _flags);
    set(_range.start(), edge);
    cur_vma_list().insert(*n);
    WITH_LOCK(cur_vma_range_set_mutex().for_write()) {
        cur_vma_range_set().insert(vma_range(n));
    }
}

error anon_vma::sync(uintptr_t start, uintptr_t end)
{
    return no_error();
}

#if CONF_memory_jvm_balloon
// Balloon is backed by no pages, but in the case of partial copy, we may have
// to back some of the pages. For that and for that only, we initialize a page
// allocator. It is fine in this case to use the noinit allocator. Since this
// area was supposed to be holding the balloon object before, so the JVM will
// not count on it being initialized to any value.
jvm_balloon_vma::jvm_balloon_vma(unsigned char *jvm_addr, uintptr_t start,
                                 uintptr_t end, balloon_ptr b, unsigned perm, unsigned flags)
    : vma(addr_range(start, end), perm_rw, flags | mmap_jvm_balloon, true, page_allocator_noinitp),
      _balloon(b), _jvm_addr(jvm_addr),
      _real_perm(perm), _real_flags(flags & ~mmap_jvm_balloon), _real_size(end - start)
{
}

// IMPORTANT: This code assumes that opportunistic copying never happens during
// partial copying.  In general, this assumption is wrong. There is nothing
// that prevents the JVM from doing both at the same time from the same object.
// However, hotspot seems not to do it, which simplifies a lot our code.
//
// If that assumption fails to hold in some real life scenario (be it a hotspot
// corner case or another JVM), the assertion eff == _effective_jvm_addr will
// crash us and we will find it out.  If we need it, it is not impossible to
// handle this case: all we have to do is create a list of effective addresses
// and keep the partial counts independently.
//
// Explanation about partial copy:
//
// There are situations during which some Garbage Collectors will copy a large
// object in parallel, using various threads, each being responsible for a part
// of the object.
//
// If that happens, the simple balloon move algorithm will break. However,
// because offset 'x' in the source will always be copied to offset 'x' in the
// destination, we can still calculate the final destination object. This
// address is the _effective_jvm_addr in the code below.
//
// The problem is that we cannot open the new balloon yet. Since the JVM
// believes it is copying only a part of the object, the destination may (and
// usually will) contain valid objects, that need to be themselves moved
// somewhere else before we can install our object there.
//
// Also, we can't close the object fully when someone writes to it: because a
// part of the object is now already freed, the JVM may and will go ahead and
// copy another object to this location. To handle this case, we use the
// variable _partial_copy, which keeps track of how much data has being copied
// from this location to somewhere else. Because we know that the JVM has to
// copy the whole object, when that counter reaches the amount of bytes we
// expect in this vma, this means we can close this object (assuming no
// opportunistic copy)
//
// It is also possible that the region will be written to during partial copy.
// Although it is invalid to overwrite pieces of the object, it is perfectly
// valid to write to locations that were already copied from. This is handled
// in the fault handler itself, by mapping pages to the location that currently
// holds the balloon vma. At some point, we will create an anonymous vma in its
// place.
bool jvm_balloon_vma::add_partial(size_t partial, unsigned char *eff)
{
    if (_effective_jvm_addr) {
        assert(eff == _effective_jvm_addr);
    } else {
        _effective_jvm_addr= eff;
    }

    _partial_copy += partial;
    return _partial_copy == real_size();
}

void jvm_balloon_vma::split(uintptr_t edge)
{
    abort();
}

error jvm_balloon_vma::sync(uintptr_t start, uintptr_t end)
{
    return no_error();
}

void jvm_balloon_vma::fault(uintptr_t fault_addr, exception_frame *ef)
{
    if (memory::balloon_api && memory::balloon_api->fault(_balloon, ef, this)) {
        return;
    }
    // Can only reach this case if we are doing partial copies
    assert(_effective_jvm_addr);
    // FIXME : This will always use a small page, due to the flag check we have
    // in vma::fault. We can try to map the original worker with a huge page,
    // and try to see if we succeed. Using a huge page is harder than it seems,
    // because the JVM is not guaranteed to copy objects in huge page
    // increments - and it usually won't.  If we go ahead and map a huge page
    // subsequent copies *from* this location will not fault and we will lose
    // track of the partial copy count.
    vma::fault(fault_addr, ef);
}

jvm_balloon_vma::~jvm_balloon_vma()
{
    // it believes the objects are no longer valid. It could be the case
    // for a dangling mapping representing a balloon that was already moved
    // out.
    vma_list.erase(*this);
    WITH_LOCK(vma_range_set_mutex.for_write()) {
        vma_range_set.erase(vma_range(this));
    }
    assert(!(_real_flags & mmap_jvm_balloon));
    mmu::map_anon(addr(), size(), _real_flags, _real_perm);

    if (_effective_jvm_addr) {
        // Can't just use size(), because although rare, the source and destination can
        // have different alignments
        auto end = align_down(_effective_jvm_addr + memory::balloon_size, memory::balloon_alignment);
        auto s = end - align_up(_effective_jvm_addr, memory::balloon_alignment);
        mmu::map_jvm(_effective_jvm_addr, s, mmu::huge_page_size, _balloon);
    }
}

ulong map_jvm(unsigned char* jvm_addr, size_t size, size_t align, balloon_ptr b)
{
    auto addr = align_up(jvm_addr, align);
    auto start = reinterpret_cast<uintptr_t>(addr);

    vma* v;
    WITH_LOCK(vma_list_mutex.for_read()) {
        u64 a = reinterpret_cast<u64>(addr);
        v = &*find_intersecting_vma(a);

        // It has to be somewhere!
        assert(v != &*vma_list.end());
        assert(v->has_flags(mmap_jvm_heap) | v->has_flags(mmap_jvm_balloon));
        if (v->has_flags(mmap_jvm_balloon) && (v->addr() == addr)) {
            jvm_balloon_vma *j = static_cast<jvm_balloon_vma *>(&*v);
            if (&*j->_balloon != &*b) {
                j->_balloon = b;
            }
            return 0;
        }
    }

    auto* vma = new mmu::jvm_balloon_vma(jvm_addr, start, start + size, b, v->perm(), v->flags());

    PREVENT_STACK_PAGE_FAULT
    WITH_LOCK(vma_list_mutex.for_write()) {
        // This means that the mapping that we had before was a balloon mapping
        // that was laying around and wasn't updated to an anon mapping. If we
        // allow it to split it would significantly complicate our code, since
        // now the finishing code would have to deal with the case where the
        // bounds found in the vma are not the real bounds. We delete it right
        // away and avoid it altogether.
        auto range = find_intersecting_vmas(addr_range(start, start + size));

        for (auto i = range.first; i != range.second; ++i) {
            if (i->has_flags(mmap_jvm_balloon)) {
                jvm_balloon_vma *jvma = static_cast<jvm_balloon_vma *>(&*i);
                // If there is an effective address this means this is a
                // partial copy. We cannot close it here because the copy is
                // still ongoing. We can, though, assume that if we are
                // installing a new vma over a part of this region, that
                // particular part was already copied to in the original
                // balloon.
                //
                // FIXME: This is solvable by reducing the size of the vma and
                // keeping track of the original size. Still, we can't really
                // call the split code directly because that will delete the
                // vma and cause its termination
                if (jvma->effective_jvm_addr() != nullptr) {
                    auto end = start + size;
                    // Should have exited before the creation of the vma,
                    // just updating the balloon pointer.
                    assert(jvma->start() != start);
                    // Since we will change its position in the tree, for the sake of future
                    // lookups we need to reinsert it.
                    vma_list.erase(*jvma);
                    WITH_LOCK(vma_range_set_mutex.for_write()) {
                        vma_range_set.erase(vma_range(jvma));
                    }
                    if (jvma->start() < start) {
                        assert(jvma->partial() >= (jvma->end() - start));
                        jvma->set(jvma->start(), start);
                    } else {
                        assert(jvma->partial() >= (end - jvma->start()));
                        jvma->set(end, jvma->end());
                    }
                    vma_list.insert(*jvma);
                    WITH_LOCK(vma_range_set_mutex.for_write()) {
                        vma_range_set.insert(vma_range(jvma));
                    }
                } else {
                    // Note how v and jvma are different. This is because this one,
                    // we will delete.
                    auto& v = *i--;
                    vma_list.erase(v);
                    WITH_LOCK(vma_range_set_mutex.for_write()) {
                        vma_range_set.erase(vma_range(&v));
                    }
                    // Finish the move. In practice, it will temporarily remap an
                    // anon mapping here, but this should be rare. Let's not
                    // complicate the code to optimize it. There are no
                    // guarantees that we are talking about the same balloon If
                    // this is the old balloon
                    delete &v;
                }
            }
        }

        evacuate(start, start + size);
        vma_list.insert(*vma);
        WITH_LOCK(vma_range_set_mutex.for_write()) {
            vma_range_set.insert(vma_range(vma));
        }
        return vma->size();
    }
    return 0;
}
#endif

file_vma::file_vma(addr_range range, unsigned perm, unsigned flags, fileref file, f_offset offset, page_allocator* page_ops)
    : vma(range, perm, flags | mmap_small, !(flags & mmap_shared), page_ops)
    , _file(file)
    , _offset(offset)
{
    int err = validate_perm(perm);

    if (err != 0) {
        throw make_error(err);
    }

    struct stat st;
    err = _file->stat(&st);
    if (err != 0) {
        throw make_error(err);
    }

    _file_inode = st.st_ino;
    _file_dev_id = st.st_dev;
}

void file_vma::fault(uintptr_t addr, exception_frame *ef)
{
    // The signal reports the faulting address itself, as on Linux.
    uintptr_t fault_addr = addr;
    addr = align_down(addr, page_size);
    auto hp_start = align_up(_range.start(), huge_page_size);
    auto hp_end = align_down(_range.end(), huge_page_size);
    auto fsize = ::size(_file);
    if (offset(addr) >= fsize) {
        vm_sigbus(fault_addr, ef);
        return;
    }
    size_t size;
    if (!has_flags(mmap_small) && (hp_start <= addr && addr < hp_end) && offset(hp_end) < fsize) {
        addr = align_down(addr, huge_page_size);
        size = huge_page_size;
    } else {
        size = page_size;
    }

    populate_vma<account_opt::no>(this, (void*)addr, size,
            mmu::is_page_fault_write(ef->get_error()));
}

file_vma::~file_vma()
{
    delete _page_ops;
}

void file_vma::split(uintptr_t edge)
{
    if (edge <= _range.start() || edge >= _range.end()) {
        return;
    }
    auto off = offset(edge);
#if CONF_fork
    fork_arena::kernel_heap_scope kh;   // see map_anon
#endif
    vma *n = _file->mmap(addr_range(edge, _range.end()), _flags, _perm, off).release();
    set(_range.start(), edge);
    cur_vma_list().insert(*n);
    WITH_LOCK(cur_vma_range_set_mutex().for_write()) {
        cur_vma_range_set().insert(vma_range(n));
    }
}

error file_vma::sync(uintptr_t start, uintptr_t end)
{
    if (!has_flags(mmap_shared))
        return make_error(ENOMEM);

    // Called when ZFS arc cache is not present.
    if (_page_ops && dynamic_cast<map_file_page_read *>(_page_ops)) {
        start = std::max(start, _range.start());
        end = std::min(end, _range.end());
        uintptr_t size = end - start;

        dirty_page_sync sync(_file.get(), _offset, ::size(_file));
        error err = no_error();
        try {
            if (operate_range(dirty_cleaner<dirty_page_sync, account_opt::yes>(sync), (void*)start, size) != 0) {
                err = make_error(sys_fsync(_file.get()));
            }
        } catch (error e) {
            err = e;
        }
        return err;
    }

    try {
        _file->sync(_offset + start - _range.start(), _offset + end - _range.start());
    } catch (error& err) {
        return err;
    }

    // A file that isn't in a filesystem, such as a shared-memory or io_uring
    // file, has nothing to fsync(); sys_fsync() would fail it with EINVAL.
    if (!_file->f_dentry) {
        return no_error();
    }
    return make_error(sys_fsync(_file.get()));
}

int file_vma::validate_perm(unsigned perm)
{
    // fail if mapping a file that is not opened for reading.
    if (!(_file->f_flags & FREAD)) {
        return EACCES;
    }
    if (perm & perm_write) {
        if (has_flags(mmap_shared) && !(_file->f_flags & FWRITE)) {
            return EACCES;
        }
    }
    // fail if prot asks for PROT_EXEC and the underlying FS was
    // mounted no-exec. A file that isn't in a filesystem (a shared-memory
    // object, an io_uring ring) has no dentry, and no mount to check.
    if (perm & perm_exec && _file->f_dentry &&
        (_file->f_dentry->d_mount->m_flags & MNT_NOEXEC)) {
        return EPERM;
    }
    return 0;
}

f_offset file_vma::offset(uintptr_t addr)
{
    return _offset + (addr - _range.start());
}

std::unique_ptr<file_vma> shm_file::mmap(addr_range range, unsigned flags, unsigned perm, off_t offset)
{
    return map_file_mmap(this, range, flags, perm, offset);
}

void* shm_file::page(uintptr_t hp_off)
{
    void *addr;

    auto p = _pages.find(hp_off);
    if (p == _pages.end()) {
        addr = memory::alloc_huge_page(huge_page_size);
        if (!addr)
            throw make_error(ENOMEM);
        memset(addr, 0, huge_page_size);
#if CONF_fork
        // _pages tracks the physical huge pages backing this shared segment.
        // The shm_file itself is on the identity heap (make_file), but this map
        // node is allocated here on the FAULTING app thread -- which would land
        // in the COW fork arena, giving each process a private _pages copy.  A
        // second process faulting the SAME MAP_SHARED offset would then miss the
        // existing page and allocate a DIFFERENT physical page, breaking the
        // cross-fork coherence MAP_SHARED (and PG's DSM) requires.  Force the
        // node onto the identity heap so all address spaces share one _pages.
        fork_arena::kernel_heap_scope kh;
#endif
        _pages.emplace(hp_off, addr);
    } else {
        addr = p->second;
    }

    return addr;
}

bool shm_file::map_page(uintptr_t offset, hw_ptep<0> ptep, pt_element<0> pte, bool write, bool shared)
{
    uintptr_t hp_off = align_down(offset, huge_page_size);

#if CONF_fork
    // The frame is the object's, not the process's: fork and teardown must
    // never free it (shm_file::close() does).
    pte.set_sw_bit(pte_shared, true);
#endif
    return write_pte(static_cast<char*>(page(hp_off)) + offset - hp_off, ptep, pte);
}

bool shm_file::map_page(uintptr_t offset, hw_ptep<1> ptep, pt_element<1> pte, bool write, bool shared)
{
    uintptr_t hp_off = align_down(offset, huge_page_size);

    assert(hp_off == offset);
#if CONF_fork
    pte.set_sw_bit(pte_shared, true);
#endif

    return write_pte(static_cast<char*>(page(hp_off)) + offset - hp_off, ptep, pte);
}

bool shm_file::put_page(void *addr, uintptr_t offset, hw_ptep<0> ptep) {
    // Clear the PTE so the virtual mapping is removed. Return false so the
    // TLB gather does not free the physical page — shm_file::close() owns it.
    clear_pte(ptep);
    return false;
}
bool shm_file::put_page(void *addr, uintptr_t offset, hw_ptep<1> ptep) {
    clear_pte(ptep);
    return false;
}

// Give each shared-memory object its own inode number, so that two
// objects don't look like the same file to code that compares st_dev and
// st_ino (and in /proc/self/maps).
static std::atomic<ino_t> shm_next_ino{1};

shm_file::shm_file(size_t size, int flags)
    : special_file(flags, DTYPE_UNSPEC), _size(size), _ino(shm_next_ino++) {}

int shm_file::stat(struct stat* buf)
{
    memset(buf, 0, sizeof(*buf));
    buf->st_mode = S_IFREG;
    buf->st_uid = getuid();
    buf->st_ino = _ino;
    buf->st_size = _size;
    return 0;
}

int shm_file::truncate(off_t len)
{
    if (len < 0)
        return EINVAL;
    _size = (size_t)len;
    return 0;
}

int shm_file::close()
{
    for (auto& i : _pages) {
        memory::free_huge_page(i.second, huge_page_size);
    }
    _pages.clear();
    return 0;
}

linear_vma::linear_vma(void* virt, phys phys, size_t size, mattr mem_attr, const char* name) {
    _virt_addr = virt;
    _phys_addr = phys;
    _size = size;
    _mem_attr = mem_attr;
    _name = name;
}

linear_vma::~linear_vma() {
}

std::string sysfs_linear_maps() {
    std::string output;
    WITH_LOCK(linear_vma_set_mutex.for_read()) {
        for(auto *vma : linear_vma_set) {
            char mattr = vma->_mem_attr == mmu::mattr::normal ? 'n' : 'd';
            output += osv::sprintf("%18p %18p %12x rwxp %c %s\n",
                vma->_virt_addr, (void*)vma->_phys_addr, vma->_size, mattr, vma->_name.c_str());
        }
    }
    return output;
}

void linear_map(void* _virt, phys addr, size_t size, const char* name,
                size_t slop, mattr mem_attr)
{
    uintptr_t virt = reinterpret_cast<uintptr_t>(_virt);
    slop = std::min(slop, page_size_level(nr_page_sizes - 1));
    assert((virt & (slop - 1)) == (addr & (slop - 1)));
    linear_page_mapper phys_map(addr, size, mem_attr);
    map_range(virt, virt, size, phys_map, slop);
    auto _vma = new linear_vma(_virt, addr, size, mem_attr, name);
    WITH_LOCK(linear_vma_set_mutex.for_write()) {
       linear_vma_set.insert(_vma);
    }
    WITH_LOCK(vma_range_set_mutex.for_write()) {
       vma_range_set.insert(vma_range(_vma));
    }
}

void free_initial_memory_range(uintptr_t addr, size_t size)
{
    if (!size) {
        return;
    }
    // Most of the time the kernel code references memory using
    // virtual addresses. However some allocated system structures
    // like page tables use physical addresses.
    // For that reason we skip the very 1st page of physical memory
    // so that allocated memory areas NEVER map to physical address 0.
    if (!addr) {
        ++addr;
        --size;
    }
#if CONF_fork
    phys_mem_end = std::max(phys_mem_end, addr + size);
#endif
    memory::free_initial_memory_range(phys_cast<void>(addr), size);
}

error mprotect(const void *addr, size_t len, unsigned perm)
{
    PREVENT_STACK_PAGE_FAULT
    SCOPE_LOCK(cur_vma_list_mutex().for_write());

    if (!ismapped(addr, len)) {
        return make_error(ENOMEM);
    }

    return protect(addr, len, perm);
}

error munmap(const void *addr, size_t length)
{
    PREVENT_STACK_PAGE_FAULT
    SCOPE_LOCK(cur_vma_list_mutex().for_write());

    length = align_up(length, mmu::page_size);
    if (!ismapped(addr, length)) {
        return make_error(EINVAL);
    }
    sync(addr, length, 0);
    unmap(addr, length);
    return no_error();
}

error msync(const void* addr, size_t length, int flags)
{
#if CONF_fork
    // Writeback bookkeeping is kernel memory.  More to the point, a fork
    // arena allocation can map a new arena region, which takes this address
    // space's vma lock for write, and we hold it for read here: deadlock.
    fork_arena::kernel_heap_scope kh;
#endif
    SCOPE_LOCK(cur_vma_list_mutex().for_read());

    if (!ismapped(addr, length)) {
        return make_error(ENOMEM);
    }
    return sync(addr, length, flags);
}

error mincore(const void *addr, size_t length, unsigned char *vec)
{
    char *end = align_up((char *)addr + length, page_size);
    char tmp;
    SCOPE_LOCK(cur_vma_list_mutex().for_read());
    if (!is_linear_mapped(addr, length) && !ismapped(addr, length)) {
        return make_error(ENOMEM);
    }
    for (char *p = (char *)addr; p < end; p += page_size) {
        if (safe_load(p, tmp)) {
            *vec++ = 0x01;
        } else {
            *vec++ = 0x00;
        }
    }
    return no_error();
}

std::string procfs_maps()
{
    std::string output;
    WITH_LOCK(vma_list_mutex.for_read()) {
        for (auto& vma : vma_list) {
            // Skip the empty vmas that mark the edges of the list
            // (lower_vma_limit and upper_vma_limit): they aren't mappings,
            // and Linux never lists an empty range.
            if (vma.start() == vma.end()) {
                continue;
            }
            char read    = vma.perm() & perm_read  ? 'r' : '-';
            char write   = vma.perm() & perm_write ? 'w' : '-';
            char execute = vma.perm() & perm_exec  ? 'x' : '-';
            char priv    = vma.flags() & mmap_shared ? 's' : 'p';
            output += osv::sprintf("%lx-%lx %c%c%c%c ", vma.start(), vma.end(), read, write, execute, priv);
            if (vma.flags() & mmap_file) {
                const file_vma &f_vma = static_cast<file_vma&>(vma);
                unsigned dev_id_major = major(f_vma.file_dev_id());
                unsigned dev_id_minor = minor(f_vma.file_dev_id());
                // A file that isn't in a filesystem (a shared-memory
                // object, an io_uring ring) has no dentry, so no path.
                auto dentry = f_vma.file()->f_dentry.get();
                output += osv::sprintf("%08x %02x:%02x %ld %s\n", f_vma.offset(), dev_id_major, dev_id_minor, f_vma.file_inode(), dentry ? dentry_path(dentry).c_str() : "");
            } else {
                output += osv::sprintf("00000000 00:00 0\n");
            }
        }
    }
    return output;
}

}

extern "C" bool is_linear_mapped(const void *addr)
{
    return addr >= mmu::phys_mem;
}
