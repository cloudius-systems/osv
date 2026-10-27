/*
 * Copyright (C) 2013 Cloudius Systems, Ltd.
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

#include <osv/mempool.hh>
#include <osv/stack_window.hh>
#include <osv/ilog2.hh>
#include "arch-setup.hh"
#include <cassert>
#include <cstdint>
#include <new>
#include <boost/utility.hpp>
#include <string.h>
#include <lockfree/unordered-queue-mpsc.hh>
#include "libc/libc.hh"
#include <osv/align.hh>
#include <osv/debug.hh>
#include <osv/kernel_config_memory_tracker.h>
#if CONF_memory_tracker
#include <osv/alloctracker.hh>
#endif
#include <atomic>
#include <osv/mmu.hh>
#include <osv/numa.hh>
#include <osv/trace.hh>
#include <lockfree/ring.hh>
#include <osv/percpu-worker.hh>
#include <osv/preempt-lock.hh>
#include <osv/sched.hh>
#include <algorithm>
#include <osv/prio.hh>
#include <stdlib.h>
#include <osv/shrinker.h>
#include <osv/defer.hh>
#include <osv/dbg-alloc.hh>
#include <osv/migration-lock.hh>
#include <osv/export.h>
#include <osv/kernel_config_fork.h>
#if CONF_fork
#include <osv/fork_arena.hh>
#include <osv/wait_record.hh>
#endif

#include <osv/kernel_config_lazy_stack.h>
#include <osv/kernel_config_lazy_stack_invariant.h>
#include <osv/kernel_config_memory_debug.h>
#include <osv/kernel_config_memory_l1_pool_size.h>
#include <osv/kernel_config_memory_page_batch_size.h>
#include <osv/kernel_config_memory_jvm_balloon.h>

// recent Boost gets confused by the "hidden" macro we add in some Musl
// header files, so need to undefine it
#undef hidden
#include <boost/dynamic_bitset.hpp>
#include <boost/lockfree/stack.hpp>
#include <boost/lockfree/policies.hpp>

TRACEPOINT(trace_memory_malloc, "buf=%p, len=%d, align=%d", void *, size_t,
           size_t);
TRACEPOINT(trace_memory_malloc_mempool, "buf=%p, req_len=%d, alloc_len=%d,"
           " align=%d", void*, size_t, size_t, size_t);
TRACEPOINT(trace_memory_malloc_large, "buf=%p, req_len=%d, alloc_len=%d,"
           " align=%d", void*, size_t, size_t, size_t);
TRACEPOINT(trace_memory_malloc_page, "buf=%p, req_len=%d, alloc_len=%d,"
           " align=%d", void*, size_t, size_t, size_t);
TRACEPOINT(trace_memory_free, "buf=%p", void *);
TRACEPOINT(trace_memory_realloc, "in=%p, newlen=%d, out=%p", void *, size_t, void *);
TRACEPOINT(trace_memory_page_alloc, "page=%p", void*);
TRACEPOINT(trace_memory_page_free, "page=%p", void*);
TRACEPOINT(trace_memory_huge_failure, "page ranges=%d", unsigned long);
TRACEPOINT(trace_memory_reclaim, "shrinker %s, target=%d, delta=%d", const char *, long, long);
TRACEPOINT(trace_memory_wait, "allocation size=%d", size_t);

namespace dbg {

static size_t object_size(void* v);

}

std::atomic<unsigned int> smp_allocator_cnt{};
bool smp_allocator = false;
OSV_LIBSOLARIS_API
unsigned char *osv_reclaimer_thread;

namespace memory {

size_t phys_mem_size;

#if CONF_memory_tracker
// Optionally track living allocations, and the call chain which led to each
// allocation. Don't set tracker_enabled before tracker is fully constructed.
alloc_tracker tracker;
bool tracker_enabled = false;
static inline void tracker_remember(void *addr, size_t size)
{
    // Check if tracker_enabled is true, but expect (be quicker in the case)
    // that it is false.
    if (__builtin_expect(tracker_enabled, false)) {
        tracker.remember(addr, size);
    }
}
static inline void tracker_forget(void *addr)
{
    if (__builtin_expect(tracker_enabled, false)) {
        tracker.forget(addr);
    }
}
#endif

//
// Before smp_allocator=true, threads are not yet available. malloc and free
// are used immediately after virtual memory is being initialized.
// sched::cpu::current() uses TLS which is set only later on.
//

static inline unsigned mempool_cpuid() {
    return (smp_allocator ? sched::cpu::current()->id: 0);
}

static void garbage_collector_fn();
PCPU_WORKERITEM(garbage_collector, garbage_collector_fn);

//
// Since the small pools are managed per-cpu, malloc() always access the correct
// pool on the same CPU that it was issued from, free() on the other hand, may
// happen from different CPUs, so for each CPU, we maintain an array of
// lockless spsc rings, which combined are functioning as huge mpsc ring.
//
// A worker item is in charge of freeing the object from the original
// CPU it was allocated on.
//
// As much as the producer is concerned (cpu who did free()) -
// 1st index -> dest cpu
// 2nd index -> local cpu
//

class garbage_sink {
private:
    static const int signal_threshold = 256;
    lockfree::unordered_queue_mpsc<free_object> queue;
    int pushed_since_last_signal {};
public:
    void free(unsigned obj_cpu, free_object* obj)
    {
        queue.push(obj);
        if (++pushed_since_last_signal > signal_threshold) {
            garbage_collector.signal(sched::cpus[obj_cpu]);
            pushed_since_last_signal = 0;
        }
    }

    free_object* pop()
    {
        return queue.pop();
    }
};

static garbage_sink ***pcpu_free_list;

void pool::collect_garbage()
{
    assert(!sched::preemptable());

    unsigned cpu_id = mempool_cpuid();

    for (unsigned i = 0; i < sched::cpus.size(); i++) {
        auto sink = pcpu_free_list[cpu_id][i];
        free_object* obj;
        while ((obj = sink->pop())) {
            memory::pool::from_object(obj)->free_same_cpu(obj, cpu_id);
        }
    }
#if CONF_fork
    // Every incoming garbage sink for this CPU is now drained: no lock-free
    // cross-CPU queue link references any pool object.  This is the ONLY safe
    // point to hand emptied pool pages back to page_pool -- do it now for every
    // malloc pool, releasing each pool's surplus retained-empty pages.  (Only
    // the malloc_pools are cross-CPU-freed through the garbage sinks; other
    // pools, if any, retain their empties until they too are collected here.)
    if (fork_arena::ready()) {
        pool::flush_all_empty_pages(cpu_id);
    }
#endif
}

static void garbage_collector_fn()
{
#if CONF_lazy_stack_invariant
    assert(!sched::thread::current()->is_app());
#endif
    WITH_LOCK(preempt_lock) {
        pool::collect_garbage();
    }
}

// Memory allocation strategy
//
// Bits 44:46 of the virtual address are used to determine which memory
// allocator was used for allocation and, therefore, which one should be used
// to free the memory block.
//
// Small objects (< page size / 4) are stored in pages.  The beginning of the
// page contains a header with a pointer to a pool, consisting of all free
// objects of that size.  The pool maintains a singly linked list of free
// objects, and adds or frees pages as needed.
//
// Objects which size is in range (page size / 4, page size] are given a whole
// page from per-CPU page buffer.  Such objects don't need header they are
// known to be not larger than a single page.  Page buffer is refilled by
// allocating memory from large allocator.
//
// Large objects are rounded up to page size.  They have a header in front that
// contains the page size.  There is gap between the header and the acutal
// object to ensure proper alignment.  Unallocated page ranges are kept either
// in one of 16 doubly linked lists or in a red-black tree sorted by their
// size.  List k stores page ranges which page count is in range
// [2^k, 2^(k + 1)).  The tree stores page ranges that are too big for any of
// the lists.  Memory is allocated from the smallest, non empty list, that
// contains page ranges large enough. If there is no such list then it is a
// worst-fit allocation form the page ranges in the tree.

pool::pool(unsigned size)
    : _size(size)
    , _free()
{
    assert(size + sizeof(page_header) <= page_size);
}

pool::~pool()
{
}

const size_t pool::max_object_size = page_size / 4;
const size_t pool::min_object_size = sizeof(free_object);

pool::page_header* pool::to_header(free_object* object)
{
    return reinterpret_cast<page_header*>(
                 reinterpret_cast<std::uintptr_t>(object) & ~(page_size - 1));
}

TRACEPOINT(trace_pool_alloc, "this=%p, obj=%p", void*, void*);
TRACEPOINT(trace_pool_free, "this=%p, obj=%p", void*, void*);
TRACEPOINT(trace_pool_free_same_cpu, "this=%p, obj=%p", void*, void*);
TRACEPOINT(trace_pool_free_different_cpu, "this=%p, obj=%p, obj_cpu=%d", void*, void*, unsigned);

void* pool::alloc()
{
    void * ret = nullptr;
#if CONF_lazy_stack_invariant
    assert(sched::preemptable() && arch::irq_enabled());
#endif
#if CONF_lazy_stack
    arch::ensure_next_stack_page();
#endif
    WITH_LOCK(preempt_lock) {

        // We enable preemption because add_page() may take a Mutex.
        // this loop ensures we have at least one free page that we can
        // allocate from, in from the context of the current cpu
        while (_free->empty()) {
            DROP_LOCK(preempt_lock) {
                add_page();
            }
        }

        // We have a free page, get one object and return it to the user
        auto it = _free->begin();
        page_header *header = &(*it);
        free_object* obj = header->local_free;
#if CONF_fork
        // CONF_fork: keep the retained-empty count honest.  A page leaving the
        // fully-free state (nalloc 0 -> 1) is no longer an empty page, so the
        // per-CPU empty tally must drop with it (see flush_empty_pages).
        if (fork_arena::ready() && header->nalloc == 0 && *_nr_empty) {
            --(*_nr_empty);
        }
#endif
        ++header->nalloc;
        header->local_free = obj->next;
        if (!header->local_free) {
            _free->erase(it);
        }
        ret = obj;
    }

    trace_pool_alloc(this, ret);
    return ret;
}

unsigned pool::get_size()
{
    return _size;
}

static inline void* untracked_alloc_page();
static inline void untracked_free_page(void *v);

void pool::add_page()
{
    // FIXME: this function allocated a page and set it up but on rare cases
    // we may add this page to the free list of a different cpu, due to the
    // enablement of preemption
    void* page = untracked_alloc_page();
#if CONF_lazy_stack_invariant
    assert(sched::preemptable() && arch::irq_enabled());
#endif
#if CONF_lazy_stack
    arch::ensure_next_stack_page();
#endif
    WITH_LOCK(preempt_lock) {
        page_header* header = new (page) page_header;
        header->cpu_id = mempool_cpuid();
        header->owner = this;
        header->nalloc = 0;
        header->local_free = nullptr;
        for (auto p = page + page_size - _size; p >= header + 1; p -= _size) {
            auto obj = static_cast<free_object*>(p);
            obj->next = header->local_free;
            header->local_free = obj;
        }
        _free->push_back(*header);
        if (_free->empty()) {
            /* encountered when starting to enable TLS for AArch64 in mixed
               LE / IE tls models */
            abort();
        }
    }
}

inline bool pool::have_full_pages()
{
    return !_free->empty() && _free->back().nalloc == 0;
}

void pool::free_same_cpu(free_object* obj, unsigned cpu_id)
{
    void* object = static_cast<void*>(obj);
    trace_pool_free_same_cpu(this, object);

    page_header* header = to_header(obj);
#if CONF_fork
    // CONF_fork: never return a pool page to page_pool from here.  Returning it
    // inline can recycle a page whose objects the lock-free cross-CPU garbage
    // queue still links into (a producer's in-flight free_object::next store,
    // or the consumer's _poll_list look-ahead) -- an 8-byte stale pointer store
    // into the recycled page: the page-level UAF that corrupts ZFS metadata /
    // the page_range_allocator free-list.  Instead we complete the free onto
    // local_free so the page stays fully-free on _free, and count it as an
    // empty page.  collect_garbage() flushes the excess back to page_pool only
    // after draining every incoming sink, when no queue link can reference it.
    if (fork_arena::ready()) {
        bool was_empty = (header->nalloc == 0);
        --header->nalloc;
        if (!header->local_free) {
            // Page had no free object (it was fully allocated and off _free):
            // return it to _free.  nalloc>0 -> front (partial), ==0 -> back.
            if (header->nalloc) {
                _free->push_front(*header);
            } else {
                _free->push_back(*header);
            }
        }
        obj->next = header->local_free;
        header->local_free = obj;
        if (header->nalloc == 0 && !was_empty) {
            ++(*_nr_empty);
        }
        return;
    }
#endif
    if (!--header->nalloc && have_full_pages()) {
        if (header->local_free) {
            _free->erase(_free->iterator_to(*header));
        }
        DROP_LOCK(preempt_lock) {
            untracked_free_page(header);
        }
    } else {
        if (!header->local_free) {
            if (header->nalloc) {
                _free->push_front(*header);
            } else {
                // keep full pages on the back, so they're not fragmented
                // early, and so we find them easily in have_full_pages()
                _free->push_back(*header);
            }
        }
        obj->next = header->local_free;
        header->local_free = obj;
    }
}

#if CONF_fork
// CONF_fork: release excess fully-free pages retained on this CPU's _free list
// back to page_pool.  Called from collect_garbage() with preempt_lock held,
// AFTER every incoming garbage sink for this CPU has been drained -- so no
// lock-free cross-CPU queue link references any pool object, and freeing a page
// here cannot leave a dangling intrusive pointer.  We keep max_retained_empty
// empty pages per CPU per pool for fast reuse and free only the surplus.
void pool::flush_empty_pages(unsigned cpu_id)
{
    while (*_nr_empty > max_retained_empty) {
        // A fully-free page has nalloc == 0 and sits at the back of _free (empties
        // are pushed to the back).  Find one and evict it.
        if (_free->empty()) {
            break;
        }
        page_header* header = &_free->back();
        if (header->nalloc != 0) {
            // Back is not empty (all retained empties already gone): nothing to do.
            break;
        }
        _free->erase(_free->iterator_to(*header));
        --(*_nr_empty);
        DROP_LOCK(preempt_lock) {
            untracked_free_page(header);
        }
    }
}
#endif

void pool::free_different_cpu(free_object* obj, unsigned obj_cpu, unsigned cur_cpu)
{
    trace_pool_free_different_cpu(this, obj, obj_cpu);
    auto sink = memory::pcpu_free_list[obj_cpu][cur_cpu];
    sink->free(obj_cpu, obj);
}

void pool::free(void* object)
{
    trace_pool_free(this, object);

#if CONF_lazy_stack_invariant
    assert(sched::preemptable() && arch::irq_enabled());
#endif
#if CONF_lazy_stack
    arch::ensure_next_stack_page();
#endif
    WITH_LOCK(preempt_lock) {

        free_object* obj = static_cast<free_object*>(object);
        page_header* header = to_header(obj);
        unsigned obj_cpu = header->cpu_id;
        unsigned cur_cpu = mempool_cpuid();

        if (obj_cpu == cur_cpu) {
            // free from the same CPU this object has been allocated on.
            free_same_cpu(obj, obj_cpu);
        } else {
            // free from a different CPU. we try to hand the buffer
            // to the proper worker item that is pinned to the CPU that this buffer
            // was allocated from, so it'll free it.
            free_different_cpu(obj, obj_cpu, cur_cpu);
        }
    }
}

pool* pool::from_object(void* object)
{
    auto header = to_header(static_cast<free_object*>(object));
    return header->owner;
}

class malloc_pool : public pool {
public:
    malloc_pool();
private:
    static size_t compute_object_size(unsigned pos);
};

malloc_pool malloc_pools[ilog2_roundup_constexpr(page_size) + 1]
    __attribute__((init_priority((int)init_prio::malloc_pools)));

#if CONF_fork
// Defined here, where malloc_pool is a complete type, so collect_garbage() can
// release every malloc pool's surplus retained-empty pages back to page_pool.
void pool::flush_all_empty_pages(unsigned cpu_id)
{
    for (auto& p : malloc_pools) {
        p.flush_empty_pages(cpu_id);
    }
}
#endif

struct mark_smp_allocator_intialized {
    mark_smp_allocator_intialized() {
        // FIXME: Handle CPU hot-plugging.
        auto ncpus = sched::cpus.size();
        // Our malloc() is very coarse so allocate all the queues in one large buffer.
        // We allocate at least one page because current implementation of aligned_alloc()
        // is not capable of ensuring aligned allocation for small allocations.
        // Keep the queues in the linear map: from about 105 CPUs the buffer
        // reaches 2 MiB, and aligned_alloc() would then mmap it in the
        // application address range, where fork() makes it copy-on-write
        // and a cross-CPU free (preemption disabled) faults on it.
        auto buf = alloc_phys_contiguous_aligned(
                    std::max(page_size, sizeof(garbage_sink) * ncpus * ncpus),
                    alignof(garbage_sink));
        pcpu_free_list = new garbage_sink**[ncpus];
        for (auto i = 0U; i < ncpus; i++) {
            pcpu_free_list[i] = new garbage_sink*[ncpus];
            for (auto j = 0U; j < ncpus; j++) {
                static_assert(!(sizeof(garbage_sink) %
                        alignof(garbage_sink)), "garbage_sink align");
                auto p = pcpu_free_list[i][j] = static_cast<garbage_sink *>(
                        buf + sizeof(garbage_sink) * (i * ncpus + j));
                new (p) garbage_sink;
            }
        }
    }
} s_mark_smp_alllocator_initialized __attribute__((init_priority((int)init_prio::malloc_pools)));

malloc_pool::malloc_pool()
    : pool(compute_object_size(this - malloc_pools))
{
}

size_t malloc_pool::compute_object_size(unsigned pos)
{
    size_t size = 1 << pos;
    if (size > max_object_size) {
        size = max_object_size;
    }
    return size;
}

page_range::page_range(size_t _size)
    : size(_size)
{
}

struct addr_cmp {
    bool operator()(const page_range& fpr1, const page_range& fpr2) const {
        return &fpr1 < &fpr2;
    }
};

namespace bi = boost::intrusive;

mutex free_page_ranges_lock;

// Our notion of free memory is "whatever is in the page ranges". Therefore it
// starts at 0, and increases as we add page ranges.
//
// Updates to total should be fairly rare. We only expect updates upon boot,
// and eventually hotplug in an hypothetical future
static std::atomic<size_t> total_memory(0);
static std::atomic<size_t> free_memory(0);
static size_t watermark_lo(0);
#if CONF_memory_jvm_balloon
static std::atomic<size_t> current_jvm_heap_memory(0);
#endif

// At least two (x86) huge pages worth of size;
static size_t constexpr min_emergency_pool_size = 4 << 20;

__thread unsigned emergency_alloc_level = 0;

reclaimer_lock_type reclaimer_lock;

extern "C" OSV_LIBSOLARIS_API void thread_mark_emergency()
{
    emergency_alloc_level = 1;
}

reclaimer reclaimer_thread
    __attribute__((init_priority((int)init_prio::reclaimer)));

void wake_reclaimer()
{
    reclaimer_thread.wake();
}

static void on_free(size_t mem)
{
    free_memory.fetch_add(mem);
}

static void on_alloc(size_t mem)
{
    free_memory.fetch_sub(mem);
#if CONF_memory_jvm_balloon
    if (balloon_api) {
        balloon_api->adjust_memory(min_emergency_pool_size);
    }
#endif
    if ((stats::free()
#if CONF_memory_jvm_balloon
+ stats::jvm_heap()
#endif
) < watermark_lo) {
        reclaimer_thread.wake();
    }
}

static void on_new_memory(size_t mem)
{
    total_memory.fetch_add(mem);
    watermark_lo = stats::total() * 10 / 100;
}

namespace stats {
    size_t free() { return free_memory.load(std::memory_order_relaxed); }
    size_t total() { return total_memory.load(std::memory_order_relaxed); }

    size_t max_no_reclaim()
    {
        auto total = total_memory.load(std::memory_order_relaxed);
        return total - watermark_lo;
    }
#if CONF_memory_jvm_balloon
    void on_jvm_heap_alloc(size_t mem)
    {
        current_jvm_heap_memory.fetch_add(mem);
        assert(current_jvm_heap_memory.load() < total_memory);
    }
    void on_jvm_heap_free(size_t mem)
    {
        current_jvm_heap_memory.fetch_sub(mem);
    }
    size_t jvm_heap() { return current_jvm_heap_memory.load(); }
#endif
}

void reclaimer::wake()
{
    _blocked.wake_one();
}

pressure reclaimer::pressure_level()
{
    assert(mutex_owned(&free_page_ranges_lock));
    if (stats::free() < watermark_lo) {
        return pressure::PRESSURE;
    }
    return pressure::NORMAL;
}

ssize_t reclaimer::bytes_until_normal(pressure curr)
{
    assert(mutex_owned(&free_page_ranges_lock));
    if (curr == pressure::PRESSURE) {
        return watermark_lo - stats::free();
    } else {
        return 0;
    }
}

void oom()
{
    abort("Out of memory: could not reclaim any further. Current memory: %d Kb", stats::free() >> 10);
}

void reclaimer::wait_for_minimum_memory()
{
    if (emergency_alloc_level) {
        return;
    }

    if (stats::free() < min_emergency_pool_size) {
        // Nothing could possibly give us memory back, might as well use up
        // everything in the hopes that we only need a tiny bit more..
        if (!_active_shrinkers) {
            return;
        }
        wait_for_memory(min_emergency_pool_size - stats::free());
    }
}

// Allocating memory here can lead to a stack overflow. That is why we need
// to use boost::intrusive for the waiting lists.
//
// Also, if the reclaimer itself reaches a point in which it needs to wait for
// memory, there is very little hope and we would might as well give up.
void reclaimer::wait_for_memory(size_t mem)
{
    // If we're asked for an impossibly large allocation, abort now instead of
    // the reclaimer thread aborting later. By aborting here, the application
    // bug will be easier for the user to debug. An allocation larger than RAM
    // can never be satisfied, because OSv doesn't do swapping.
    if (mem > memory::stats::total())
        abort("Unreasonable allocation attempt, larger than memory. Aborting.");
    trace_memory_wait(mem);
    _oom_blocked.wait(mem);
}

class page_range_allocator {
public:
    static constexpr unsigned max_order = page_ranges_max_order;

    page_range_allocator() : _deferred_free(nullptr) { }

    template<bool UseBitmap = true>
    page_range* alloc(size_t size, bool contiguous = true);
    page_range* alloc_aligned(size_t size, size_t offset, size_t alignment,
                              bool fill = false);
    // Carve a single page from a free range that lies on NUMA node `node`,
    // returning it, or nullptr if no free memory on that node is available.
    // Used by the node-preferring allocator; the caller falls back to a normal
    // allocation when this returns nullptr.
    page_range* alloc_page_from_node(int node);
    void free(page_range* pr);

    void initial_add(page_range* pr);

    template<typename Func>
    void for_each(unsigned min_order, Func f);
    template<typename Func>
    void for_each(Func f) {
        for_each<Func>(0, f);
    }
    // Like for_each(), but visits the smallest ranges first: the order
    // lists from order 0 upward, then the huge ranges from the smallest.
    template<typename Func>
    void for_each_smallest_first(Func f);

    bool empty() const {
        return _not_empty.none();
    }
    size_t nr_pages() const {
        return _bitmap.size();
    }
    size_t size() const {
        size_t size = _free_huge.size();
        for (auto&& list : _free) {
            size += list.size();
        }
        return size;
    }

    void stats(stats::page_ranges_stats& stats) const {
        stats.order[max_order].ranges_num = _free_huge.size();
        stats.order[max_order].bytes = 0;
        for (auto& pr : _free_huge) {
            stats.order[max_order].bytes += pr.size;
        }

        for (auto order = max_order; order--;) {
            stats.order[order].ranges_num = _free[order].size();
            stats.order[order].bytes = 0;
            for (auto& pr : _free[order]) {
                stats.order[order].bytes += pr.size;
            }
        }
    }

private:
    template<bool UseBitmap = true>
    void insert(page_range& pr) {
        auto addr = static_cast<void*>(&pr);
        auto pr_end = static_cast<page_range**>(addr + pr.size - sizeof(page_range**));
        *pr_end = &pr;
        auto order = ilog2(pr.size / page_size);
        if (order >= max_order) {
            _free_huge.insert(pr);
            _not_empty[max_order] = true;
        } else {
            _free[order].push_front(pr);
            _not_empty[order] = true;
        }
        if (UseBitmap) {
            set_bits(pr, true);
        }
    }
    void remove_huge(page_range& pr) {
        _free_huge.erase(_free_huge.iterator_to(pr));
        if (_free_huge.empty()) {
            _not_empty[max_order] = false;
        }
    }
    void remove_list(unsigned order, page_range& pr) {
        _free[order].erase(_free[order].iterator_to(pr));
        if (_free[order].empty()) {
            _not_empty[order] = false;
        }
    }
    void remove(page_range& pr) {
        auto order = ilog2(pr.size / page_size);
        if (order >= max_order) {
            remove_huge(pr);
        } else {
            remove_list(order, pr);
        }
    }

    unsigned get_bitmap_idx(page_range& pr) const {
        auto idx = reinterpret_cast<uintptr_t>(&pr);
        idx -= reinterpret_cast<uintptr_t>(mmu::phys_mem);
        return idx / page_size;
    }
    void set_bits(page_range& pr, bool value, bool fill = false) {
        auto end = pr.size / page_size - 1;
        if (fill) {
            for (unsigned idx = 0; idx <= end; idx++) {
                _bitmap[get_bitmap_idx(pr) + idx] = value;
            }
        } else {
            _bitmap[get_bitmap_idx(pr)] = value;
            _bitmap[get_bitmap_idx(pr) + end] = value;
        }
    }

    bi::multiset<page_range,
                 bi::member_hook<page_range,
                                 bi::set_member_hook<>,
                                 &page_range::set_hook>,
                 bi::constant_time_size<false>> _free_huge;
    bi::list<page_range,
             bi::member_hook<page_range,
                             bi::list_member_hook<>,
                             &page_range::list_hook>,
             bi::constant_time_size<false>> _free[max_order];

    std::bitset<max_order + 1> _not_empty;

    template<typename T>
    class bitmap_allocator {
    public:
        typedef T value_type;
        T* allocate(size_t n);
        void deallocate(T* p, size_t n);
        size_t get_size(size_t n) {
            return align_up(sizeof(T) * n, page_size);
        }
    };
    boost::dynamic_bitset<unsigned long,
                          bitmap_allocator<unsigned long>> _bitmap;
    page_range* _deferred_free;
};

page_range_allocator free_page_ranges
    __attribute__((init_priority((int)init_prio::fpranges)));

template<typename T>
T* page_range_allocator::bitmap_allocator<T>::allocate(size_t n)
{
    auto size = get_size(n);
    on_alloc(size);
    auto pr = free_page_ranges.alloc<false>(size);
    return reinterpret_cast<T*>(pr);
}

template<typename T>
void page_range_allocator::bitmap_allocator<T>::deallocate(T* p, size_t n)
{
    auto size = get_size(n);
    on_free(size);
    auto pr = new (p) page_range(size);
    assert(!free_page_ranges._deferred_free);
    free_page_ranges._deferred_free = pr;
}

template<bool UseBitmap>
page_range* page_range_allocator::alloc(size_t size, bool contiguous)
{
    auto exact_order = ilog2_roundup(size / page_size);
    if (exact_order > max_order) {
        exact_order = max_order;
    }
    auto bitset = _not_empty.to_ulong();
    if (exact_order) {
        bitset &= ~((1 << exact_order) - 1);
    }
    auto order = count_trailing_zeros(bitset);

    page_range* range = nullptr;
    if (!bitset) {
        if (!contiguous || !exact_order || _free[exact_order - 1].empty()) {
            return nullptr;
        }
        // This linear search makes worst case complexity of the allocator
        // O(n). Unfortunately we do not have choice for contiguous allocation
        // so let us hope there is large enough range.
        for (auto&& pr : _free[exact_order - 1]) {
            if (pr.size >= size) {
                range = &pr;
                remove_list(exact_order - 1, *range);
                break;
            }
        }
        if (!range) {
            return nullptr;
        }
    } else if (order == max_order) {
        range = &*_free_huge.rbegin();
        if (range->size < size) {
            return nullptr;
        }
        remove_huge(*range);
    } else {
        range = &_free[order].front();
        remove_list(order, *range);
    }

    auto& pr = *range;
    if (pr.size > size) {
        auto& np = *new (static_cast<void*>(&pr) + size)
                        page_range(pr.size - size);
        insert<UseBitmap>(np);
        pr.size = size;
    }
    if (UseBitmap) {
        set_bits(pr, false);
    }
    return &pr;
}

// Return the byte offset of the first page-aligned page within the physical
// range [base, base+size) that lies on NUMA node `node`, or (size_t)-1 if the
// range has no memory on that node.  Uses the SRAT memory ranges to intersect
// directly rather than probing page by page, so a multi-hundred-MB free range
// costs a handful of comparisons.
static size_t node_offset_within(uint64_t base, size_t size, int node)
{
    uint64_t end = base + size;
    uint64_t best = end;   // lowest on-node start found so far
    for (auto& r : numa::memory_ranges()) {
        if ((int)r.node != node) {
            continue;
        }
        uint64_t lo = std::max(base, r.base);
        uint64_t hi = std::min(end, r.base + r.length);
        if (lo < hi) {
            // Align the intersection start up to a page; must still leave room
            // for one page inside both the free range and the node's range.
            uint64_t start = align_up(lo, (uint64_t)page_size);
            if (start + page_size <= hi && start < best) {
                best = start;
            }
        }
    }
    return best == end ? (size_t)-1 : (size_t)(best - base);
}

static bool node_has_memory(int node)
{
    for (auto& r : numa::memory_ranges()) {
        if ((int)r.node == node) {
            return true;
        }
    }
    return false;
}

page_range* page_range_allocator::alloc_page_from_node(int node)
{
    // Carve a single page physically on NUMA node `node` from the free lists.
    //
    // A free range may straddle a node boundary: OSv's boot allocator coalesces
    // physically adjacent memory, and node N and node N+1 are usually adjacent
    // in physical space, so one free range can begin on a low node and extend
    // into a higher one.  Classifying a range only by its base address would
    // therefore make a higher node's memory invisible (it lives inside a range
    // whose base is on a lower node).  Instead, for each free range we find the
    // first page-aligned offset within it that lies on `node`, then carve there,
    // splitting the range into up-to-three pieces (prefix / the page / suffix).
    //
    // Best-effort: a linear scan over the free lists returning the first match,
    // and nullptr if the node has no free memory so the caller can fall back.
    // Like alloc(page_size), the scan takes the smallest free ranges first, so
    // that the large ranges alloc_huge_page() and malloc_large() need are
    // broken up last.  A node that has no memory at all skips the scan.
    if (!node_has_memory(node)) {
        return nullptr;
    }
    page_range* found = nullptr;
    size_t found_off = 0;   // byte offset of the on-node page within *found
    for_each_smallest_first([&] (page_range& pr) {
        auto base = mmu::virt_to_phys(static_cast<void*>(&pr));
        size_t off = node_offset_within(base, pr.size, node);
        if (off != (size_t)-1) {
            found = &pr;
            found_off = off;
            return false;   // stop iterating
        }
        return true;
    });
    if (!found) {
        return nullptr;
    }

    auto& pr = *found;
    remove(pr);
    char* v = static_cast<char*>(static_cast<void*>(&pr));
    // Suffix after the carved page stays free.
    size_t tail = pr.size - found_off - page_size;
    if (tail) {
        insert(*new (v + found_off + page_size) page_range(tail));
    }
    // Prefix before the carved page stays free.
    page_range* ret;
    if (found_off) {
        pr.size = found_off;
        insert(pr);
        ret = new (v + found_off) page_range(page_size);
    } else {
        pr.size = page_size;
        ret = &pr;
    }
    set_bits(*ret, false);
    return ret;
}

page_range* page_range_allocator::alloc_aligned(size_t size, size_t offset,
                                                size_t alignment, bool fill)
{
    page_range* ret_header = nullptr;
    for_each(std::max(ilog2(size / page_size), 1u) - 1, [&] (page_range& header) {
        char* v = reinterpret_cast<char*>(&header);
        auto expected_ret = v + header.size - size + offset;
        auto alignment_shift = expected_ret - align_down(expected_ret, alignment);
        if (header.size >= size + alignment_shift) {
            remove(header);
            if (alignment_shift) {
                insert(*new (v + header.size - alignment_shift)
                            page_range(alignment_shift));
                header.size -= alignment_shift;
            }
            if (header.size == size) {
                ret_header = &header;
            } else {
                header.size -= size;
                insert(header);
                ret_header = new (v + header.size) page_range(size);
            }
            set_bits(*ret_header, false, fill);
            return false;
        }
        return true;
    });
    return ret_header;
}

void page_range_allocator::free(page_range* pr)
{
    auto idx = get_bitmap_idx(*pr);
    if (idx && _bitmap[idx - 1]) {
        auto pr2 = *(reinterpret_cast<page_range**>(pr) - 1);
        remove(*pr2);
        pr2->size += pr->size;
        pr = pr2;
    }
    auto next_idx = get_bitmap_idx(*pr) + pr->size / page_size;
    if (next_idx < _bitmap.size() && _bitmap[next_idx]) {
        auto pr2 = static_cast<page_range*>(static_cast<void*>(pr) + pr->size);
        remove(*pr2);
        pr->size += pr2->size;
    }
    insert(*pr);
}

void page_range_allocator::initial_add(page_range* pr)
{
    auto idx = get_bitmap_idx(*pr) + pr->size / page_size;
    if (idx > _bitmap.size()) {
        auto prev_idx = get_bitmap_idx(*pr) - 1;
        if (_bitmap.size() > prev_idx && _bitmap[prev_idx]) {
            auto pr2 = *(reinterpret_cast<page_range**>(pr) - 1);
            remove(*pr2);
            pr2->size += pr->size;
            pr = pr2;
        }
        insert<false>(*pr);
        _bitmap.reset();
        _bitmap.resize(idx);

        for_each([this] (page_range& pr) { set_bits(pr, true); return true; });
        if (_deferred_free) {
            free(_deferred_free);
            _deferred_free = nullptr;
        }
    } else {
        free(pr);
    }
}

template<typename Func>
void page_range_allocator::for_each(unsigned min_order, Func f)
{
    for (auto& pr : _free_huge) {
        if (!f(pr)) {
            return;
        }
    }
    for (auto order = max_order; order-- > min_order;) {
        for (auto& pr : _free[order]) {
            if (!f(pr)) {
                return;
            }
        }
    }
}

template<typename Func>
void page_range_allocator::for_each_smallest_first(Func f)
{
    for (unsigned order = 0; order < max_order; order++) {
        for (auto& pr : _free[order]) {
            if (!f(pr)) {
                return;
            }
        }
    }
    for (auto& pr : _free_huge) {
        if (!f(pr)) {
            return;
        }
    }
}

namespace stats {
    void get_page_ranges_stats(page_ranges_stats &stats)
    {
        WITH_LOCK(free_page_ranges_lock) {
            free_page_ranges.stats(stats);
        }
    }
}

#if CONF_fork
// Page-aligned, page-multiple kernel-heap allocations (the zio buffers) carry
// no header page, so a 128 KiB buffer takes 32 pages, not 33 (order 5, not
// 6), and freed buffers coalesce back into larger ranges.  Their size in pages
// is kept here, indexed by the object's first page; 0 for every other page.
// free_large() and large_object_size() look here before reading a header.
static std::atomic<uint16_t*> headerless_pages;
static size_t headerless_n;

static size_t linear_page_index(const void* p)
{
    return (reinterpret_cast<uintptr_t>(p) -
            reinterpret_cast<uintptr_t>(mmu::phys_mem)) / page_size;
}

// The size of the headerless object at `obj`, or 0 if it has a header.
static size_t headerless_size(const void* obj)
{
    auto t = headerless_pages.load(std::memory_order_acquire);
    if (!t || (reinterpret_cast<uintptr_t>(obj) & (page_size - 1))) {
        return 0;
    }
    auto i = linear_page_index(obj);
    return i < headerless_n ? t[i] * page_size : 0;
}
#endif

// Large malloc() blocks that need not be physically contiguous are mapped
// page by page into the large malloc area, a kernel-only virtual range that
// is not in the vma list.  Mapping there with vpopulate() takes only
// page_table_high_mutex, never vma_list_mutex.  That matters because
// malloc() can run while a page fault holds vma_list_mutex for read: a file
// system allocating a buffer to read the faulting page, or another thread
// that the fault waits for.  map_anon() would wait for the write lock behind
// that fault forever.
//
// The area is cut into slots of a power-of-two size, at least a page.  A
// slot's size class never changes, and a freed slot goes on its class's free
// list for the next block of that class.  So a long-running guest reuses
// addresses: each class holds as many slots as it ever had live blocks at
// once, at most twice their size each, and the area is 8 TiB.  If it does
// run out, malloc() fails with ENOMEM.
// The free lists are threaded through small nodes, never through the slots:
// a free slot has no memory mapped behind it.
// Under CONF_fork the area is not used; see mapped_malloc_large().
struct large_malloc_slot {
    char* addr;
    large_malloc_slot* next;
};

static constexpr unsigned large_malloc_classes = 44;
static mutex large_malloc_area_lock;
static char* large_malloc_area_next = reinterpret_cast<char*>(mmu::large_malloc_area_base);
static large_malloc_slot* large_malloc_free_slots[large_malloc_classes];

// Take a free slot of the given class, or carve a new one from the unused
// end of the area.  The caller allocates the node beforehand, so that no
// allocation happens under large_malloc_area_lock; if a free slot already
// has a node, the caller's spare node is returned in spare for it to free.
static large_malloc_slot* large_malloc_slot_get(unsigned order, large_malloc_slot*& spare)
{
    WITH_LOCK(large_malloc_area_lock) {
        auto slot = large_malloc_free_slots[order];
        if (slot) {
            large_malloc_free_slots[order] = slot->next;
            return slot;
        }
        // Huge-page-sized and larger slots start on a huge page boundary,
        // so that vpopulate() can map them with huge pages.
        size_t slot_size = size_t(1) << order;
        auto start = align_up(large_malloc_area_next,
                              std::min(slot_size, mmu::huge_page_size));
        if (start + slot_size > reinterpret_cast<char*>(mmu::large_malloc_area_end)) {
            return nullptr;
        }
        large_malloc_area_next = start + slot_size;
        slot = spare;
        spare = nullptr;
        slot->addr = start;
        return slot;
    }
}

// A block in the large malloc area starts with this header.  The first word
// is the block size, as in a block from map_anon(), and the slot node
// follows, for free() to hand back.
struct large_malloc_header {
    size_t size;
    large_malloc_slot* slot;
};
static_assert(sizeof(large_malloc_header) <= sizeof(page_range),
              "malloc_large() offsets assume a header of at most page_range's size");

static void* mapped_malloc_large(size_t size, size_t offset)
{
    // Under CONF_fork only an application thread gets here, since
    // malloc_large() makes every kernel request contiguous.  Its block is
    // mapped in its own address space, so that fork() copies it copy-on-write
    // and the process's exit frees it.  The large malloc area is kernel
    // memory shared by every address space, so it stays unused.
    if (CONF_fork) {
        void* obj = mmu::map_anon(nullptr, size, mmu::mmap_populate,
                                  mmu::perm_read | mmu::perm_write);
        *static_cast<size_t*>(obj) = size;
        return obj + offset;
    }
    unsigned order = ilog2_roundup(size);
    if (order >= large_malloc_classes) {
        errno = ENOMEM;
        return nullptr;
    }
    auto spare = new (std::nothrow) large_malloc_slot;
    if (!spare) {
        errno = ENOMEM;
        return nullptr;
    }
    auto slot = large_malloc_slot_get(order, spare);
    delete spare;
    if (!slot) {
        errno = ENOMEM;
        return nullptr;
    }
    // Populate a huge page at a time and check the memory floor in between,
    // as dbg::malloc() does for its blocks; reclaimer_lock lets vpopulate()
    // take its pages from the emergency pool rather than wait for the
    // reclaimer while holding page_table_high_mutex.
    for (size_t off = 0; off < size; off += mmu::huge_page_size) {
        WITH_LOCK(free_page_ranges_lock) {
            reclaimer_thread.wait_for_minimum_memory();
        }
        WITH_LOCK(reclaimer_lock) {
            mmu::vpopulate(slot->addr + off, std::min(mmu::huge_page_size, size - off));
        }
    }
    auto header = new (slot->addr) large_malloc_header;
    header->size = size;
    header->slot = slot;
    return slot->addr + offset;
}

static void mapped_free_large(void *object)
{
    object = align_down(object - 1, mmu::page_size);
    if (!mmu::in_large_malloc_area(object)) {
        // A map_anon() block, whose header holds only its size.
        mmu::munmap(object, *static_cast<size_t*>(object));
        return;
    }
    auto header = static_cast<large_malloc_header*>(object);
    size_t size = header->size;
    auto slot = header->slot;
    assert(slot->addr == object);
    WITH_LOCK(reclaimer_lock) {
        mmu::vdepopulate(object, size);
        mmu::vcleanup(object, size);
    }
    unsigned order = ilog2_roundup(size);
    WITH_LOCK(large_malloc_area_lock) {
        slot->next = large_malloc_free_slots[order];
        large_malloc_free_slots[order] = slot;
    }
}

#if CONF_fork
// An application request the fork arena does not serve (over max_alloc, or an
// alignment that pushes it over) is mapped in the caller's own address space,
// so it is COW-isolated and freed with the process; never the linear map.
static void* mapped_malloc_app(size_t size, size_t alignment)
{
    try {
        if (alignment <= page_size) {
            size_t offset = alignment < page_size ?
                align_up(sizeof(page_range), alignment) : page_size;
            return mapped_malloc_large(align_up(size + offset, page_size), offset);
        }
        // Map the alignment's worth more and trim both ends, so the header
        // page mapped_free_large() looks for sits just below an aligned object.
        size_t usize = align_up(size, page_size);
        size_t total = usize + alignment;
        if (total < usize) {
            return libc_error_ptr<void>(ENOMEM);
        }
        fork_arena::kernel_heap_scope kh;   // trimming splits a vma: kernel memory
        auto obj = static_cast<char*>(mmu::map_anon(nullptr, total, mmu::mmap_populate,
                                      mmu::perm_read | mmu::perm_write));
        char* ret = align_up(obj + page_size, alignment);
        char* hdr = ret - page_size;
        char* end = ret + usize;
        if (hdr != obj) {
            mmu::munmap(obj, hdr - obj);
        }
        if (end != obj + total) {
            mmu::munmap(end, obj + total - end);
        }
        *reinterpret_cast<size_t*>(hdr) = end - hdr;
        return ret;
    } catch (error&) {
        return libc_error_ptr<void>(ENOMEM);
    }
}
#endif

static void* malloc_large(size_t size, size_t alignment, bool block = true, bool contiguous = true)
{
    auto requested_size = size;
    size_t offset;
    if (alignment < page_size) {
        offset = align_up(sizeof(page_range), alignment);
    } else {
        offset = page_size;
    }
    size += offset;
    size = align_up(size, page_size);

#if CONF_fork
    // Fork COW-coherence for LARGE kernel allocations.  A large allocation made
    // under fork_arena::kernel_heap_scope (force_kernel_heap) -- e.g. a ZFS
    // zio_buf / ARC buffer / vmem block -- must be coherent across EVERY fork
    // address space, exactly like the small-object identity heap.  The two
    // map_anon()-based paths below (the huge-and-non-contiguous shortcut and the
    // non-contiguous fallback) land the buffer in the CURRENT thread's COW-cloned
    // app mmap slot (VA 0x2000..).  When a forked PostgreSQL backend makes that
    // allocation, the VA exists only in that child's page tables; the AS0
    // txg_sync / zio-completion threads and sibling backends that later touch
    // db_data fault "outside application" (the crashes under sustained writes:
    // arc_release NULL-deref, dbuf UAF, range-tree corruption, and the
    // memcpy-into-db_data fault this was root-caused from).  The free_page_ranges
    // path below returns memory from the linear map (phys_mem 0x4000.., a shared
    // kernel PML4 slot mapped verbatim in every AS, coherent regardless of
    // physical contiguity), so force that path and never fall back to map_anon.
    bool force_identity = fork_arena::force_kernel_heap;
    // Only malloc()-family requests (contiguous=false) go headerless; kernel
    // stacks and alloc_phys_contiguous_aligned() keep the existing layout.
    bool may_be_headerless = force_identity && !contiguous;
    if (force_identity) {
        // Never fall back to map_anon: wait for linear-map memory, unless the
        // caller asked not to block (block=false), which then gets nullptr.
        // A non-contiguous alloc() skips the free list below the request's
        // order, which can hold every range that fits; with no map_anon
        // fallback the caller would then wait forever with memory free.
        contiguous = true;
    }
    uint16_t* headerless = nullptr;
    if (may_be_headerless && alignment == page_size && requested_size % page_size == 0 &&
        requested_size / page_size <= UINT16_MAX) {
        headerless = headerless_pages.load(std::memory_order_acquire);
        if (headerless) {
            offset = 0;
            size = requested_size;
        }
    }
#endif

#if CONF_fork
    // A kernel allocation must look the same from every address space, as
    // the rest of the kernel heap does: never map it with map_anon() in the
    // application range, which fork() clones copy-on-write, but take it
    // from the linear map, waiting for a contiguous range if need be.  ZFS's
    // ARC hash table is such a block: copied, a fork child's ZFS writes
    // linked headers into its own copy, and txg_sync, walking the original,
    // dereferenced NULL.  An application thread's own large block stays
    // map_anon()ed, so that it is copy-on-write like the arena.
    auto t = sched::thread::current();
    if (fork_arena::force_kernel_heap || !t || !t->is_app()) {
        contiguous = true;
    }
#endif

    // Map memory page by page if the request is at least a huge page and
    // need not be contiguous
    if (size >= mmu::huge_page_size && !contiguous
#if CONF_fork
        && !force_identity
#endif
        ) {
        void* obj = mapped_malloc_large(size, offset);
        trace_memory_malloc_large(obj, requested_size, size, alignment);
        return obj;
    }

    while (true) {
        WITH_LOCK(free_page_ranges_lock) {
            reclaimer_thread.wait_for_minimum_memory();
            page_range* ret_header;
            if (alignment > page_size) {
                ret_header = free_page_ranges.alloc_aligned(size, page_size, alignment);
            } else {
                ret_header = free_page_ranges.alloc(size, contiguous);
            }
            if (ret_header) {
                on_alloc(size);
                void* obj = ret_header;
                obj += offset;
#if CONF_fork
                if (headerless) {
                    auto i = linear_page_index(obj);
                    assert(i < headerless_n);
                    headerless[i] = size / page_size;
                }
#endif
                trace_memory_malloc_large(obj, requested_size, size, alignment);
                return obj;
            } else if (!contiguous
#if CONF_fork
                       && !force_identity
#endif
                       ) {
                // If we failed to get contiguous memory allocation and
                // the caller does not require one let us map the block page
                // by page, which we do after the loop below
                break;
            }
            if (block)
                reclaimer_thread.wait_for_memory(size);
            else
                return nullptr;
        }
    }

    // We are deliberately executing this code here because doing it
    // in WITH_LOCK section above, would likely lead to a deadlock,
    // as mapping the block eventually would be pulling memory from
    // free_page_ranges to satisfy the request and even worse this method
    // might get called recursively.
    void* obj = mapped_malloc_large(size, offset);
    trace_memory_malloc_large(obj, requested_size, size, alignment);
    return obj;
}

void shrinker::deactivate_shrinker()
{
    reclaimer_thread._active_shrinkers -= _enabled;
    _enabled = 0;
}

void shrinker::activate_shrinker()
{
    reclaimer_thread._active_shrinkers += !_enabled;
    _enabled = 1;
}

shrinker::shrinker(std::string name)
    : _name(name)
{
    // Since we already have to take that lock anyway in pretty much every
    // operation, just reuse it.
    WITH_LOCK(reclaimer_thread._shrinkers_mutex) {
        reclaimer_thread._shrinkers.push_back(this);
        reclaimer_thread._active_shrinkers += 1;
    }
}

extern "C"
void *osv_register_shrinker(const char *name,
                            size_t (*func)(size_t target, bool hard))
{
    return reinterpret_cast<void *>(new c_shrinker(name, func));
}

bool reclaimer_waiters::wake_waiters()
{
    bool woken = false;
    assert(mutex_owned(&free_page_ranges_lock));
    free_page_ranges.for_each([&] (page_range& fp) {
        // We won't do the allocations, so simulate. Otherwise we can have
        // 10Mb available in the whole system, and 4 threads that wait for
        // it waking because they all believe that memory is available
        auto in_this_page_range = fp.size;
        // We expect less waiters than page ranges so the inner loop is one
        // of waiters. But we cut the whole thing short if we're out of them.
        if (_waiters.empty()) {
            woken = true;
            return false;
        }

        auto it = _waiters.begin();
        while (it != _waiters.end()) {
            auto& wr = *it;
            it++;

            if (in_this_page_range >= wr.bytes) {
                in_this_page_range -= wr.bytes;
                _waiters.erase(_waiters.iterator_to(wr));
                wr.owner->wake();
                wr.owner = nullptr;
                woken = true;
            }
        }
        return true;
    });

    if (!_waiters.empty()) {
        reclaimer_thread.wake();
    }
    return woken;
}

// Note for callers: Ideally, we would not only wake, but already allocate
// memory here and pass it back to the waiter. However, memory is not always
// allocated the same way (ex: refill_page_buffer is completely different from
// malloc_large) and that could be cumbersome.
//
// That means that this returning will only mean allocation may succeed, not
// that it will.  Because of that, it is of extreme importance that callers
// pass the exact amount of memory they are waiting for. So for instance, if
// your allocation is 2Mb in size + a 4k header, "bytes" below should be 2Mb +
// 4k, not 2Mb. Failing to do so could livelock the system, that would forever
// wake up believing there is enough memory, when in reality there is not.
void reclaimer_waiters::wait(size_t bytes)
{
    assert(mutex_owned(&free_page_ranges_lock));

    sched::thread *curr = sched::thread::current();

    // Wait for whom?
    if (curr == reclaimer_thread._thread.get()) {
        oom();
     }

#if CONF_fork
    // Fork COW-coherence for the reclaimer waiter node.  wait_node is normally a
    // stack local pushed into _waiters and later dereferenced (and its owner
    // woken / owner-field cleared) by the AS0 reclaimer thread in wake_waiters().
    // When the waiting thread is a forked PostgreSQL backend, its stack lives at
    // a same-VA-but-COW-private address; the AS0 reclaimer walking _waiters reads
    // its OWN physical copy of that stack VA -> stale/garbage wait_node ->
    // general-protection fault in wake_waiters().  This is the same cross-AS
    // stack-resident-list-node hazard already handled for condvar/mutex
    // wait_records (see coherent_wait_record).  For a fork-child waiter, place
    // the wait_node on the identity kernel heap (coherent VA in every AS); AS0
    // and the non-fork initial process keep the zero-overhead stack fast path.
    // (Forked backends started blocking here once large ZFS kmem allocations
    // were routed to the linear map under memory pressure.)
    if (fork_child_needs_heap_wait_record()) {
        wait_node *wr;
        {
            fork_arena::kernel_heap_scope kh;
            wr = new wait_node();
        }
        wr->owner = curr;
        wr->bytes = bytes;
        _waiters.push_back(*wr);
        reclaimer_thread.wake();
        sched::thread::wait_until(&free_page_ranges_lock, [&] { return !wr->owner; });
        // wr->owner was cleared by the waker under free_page_ranges_lock (held
        // here), and erase() in wake_waiters() already removed it from _waiters,
        // so the node is no longer referenced -- safe to free.
        {
            fork_arena::kernel_heap_scope kh;
            delete wr;
        }
        return;
    }
#endif

    wait_node wr;
    wr.owner = curr;
    wr.bytes = bytes;
    _waiters.push_back(wr);

    // At this point the reclaimer thread already knows there are waiters,
    // because the _waiters_list was already updated.
    reclaimer_thread.wake();
    sched::thread::wait_until(&free_page_ranges_lock, [&] { return !wr.owner; });
}

reclaimer::reclaimer()
    : _oom_blocked(), _thread(sched::thread::make([&] { _do_reclaim(); }, sched::thread::attr().detached().name("reclaimer").stack(mmu::page_size)))
{
    osv_reclaimer_thread = reinterpret_cast<unsigned char *>(_thread.get());
    _thread->start();
}

bool reclaimer::_can_shrink()
{
    auto p = pressure_level();
    // The active fields are protected by the _shrinkers_mutex lock, but there
    // is no need to take it. Worst that can happen is that we either defer
    // this pass, or take an extra pass without need for it.
    if (p == pressure::PRESSURE) {
        return _active_shrinkers != 0;
    }
    return false;
}

void reclaimer::_shrinker_loop(size_t target, std::function<bool ()> hard)
{
    // FIXME: This simple loop works only because we have a single shrinker
    // When we have more, we need to probe them and decide how much to take from
    // each of them.
    WITH_LOCK(_shrinkers_mutex) {
        // We execute this outside the free_page_ranges lock, so the threads
        // freeing memory (or allocating, for that matter) will have the chance
        // to manipulate the free_page_ranges structure.  Executing the
        // shrinkers with the lock held would result in a deadlock.
        for (auto s : _shrinkers) {
            // FIXME: If needed, in the future we can introduce another
            // intermediate threshold that will put is into hard mode even
            // before we have waiters.
            size_t freed = s->request_memory(target, hard());
            trace_memory_reclaim(s->name().c_str(), target, freed);
        }
    }
}

void reclaimer::_do_reclaim()
{
    ssize_t target;
    emergency_alloc_level = 1;

    while (true) {
        WITH_LOCK(free_page_ranges_lock) {
            _blocked.wait(free_page_ranges_lock);
            target = bytes_until_normal();
        }

#if CONF_memory_jvm_balloon
        // This means that we are currently ballooning, we should
        // try to serve the waiters from temporary memory without
        // going on hard mode. A big batch of more memory is likely
        // in its way.
        if (_oom_blocked.has_waiters() && throttling_needed()) {
            _shrinker_loop(target, [] { return false; });
            WITH_LOCK(free_page_ranges_lock) {
                if (_oom_blocked.wake_waiters()) {
                        continue;
                }
            }
        }
#endif

        _shrinker_loop(target, [this] { return _oom_blocked.has_waiters(); });

        WITH_LOCK(free_page_ranges_lock) {
            if (target >= 0) {
                // Wake up all waiters that are waiting and now have a chance to succeed.
                // If we could not wake any, there is nothing really we can do.
                if (!_oom_blocked.wake_waiters()) {
                    oom();
                }
            }

#if CONF_memory_jvm_balloon
            if (balloon_api) {
                balloon_api->voluntary_return();
            }
#endif
        }
    }
}

// Return a page range back to free_page_ranges. Note how the size of the
// page range is range->size, but its start is at range itself.
static void free_page_range_locked(page_range *range)
{
    on_free(range->size);
    free_page_ranges.free(range);
}

// Return a page range back to free_page_ranges. Note how the size of the
// page range is range->size, but its start is at range itself.
static void free_page_range(page_range *range)
{
    WITH_LOCK(free_page_ranges_lock) {
        free_page_range_locked(range);
    }
}

static void free_page_range(void *addr, size_t size)
{
    new (addr) page_range(size);
    free_page_range(static_cast<page_range*>(addr));
}

static void free_large(void* obj)
{
#if CONF_fork
    if (auto size = headerless_size(obj)) {
        headerless_pages.load(std::memory_order_relaxed)[linear_page_index(obj)] = 0;
        return free_page_range(obj, size);
    }
#endif
    obj = align_down(obj - 1, page_size);
    free_page_range(static_cast<page_range*>(obj));
}

static size_t large_object_offset(void *&obj)
{
    void *original_obj = obj;
    obj = align_down(obj - 1, page_size);
    return reinterpret_cast<uint64_t>(original_obj) - reinterpret_cast<uint64_t>(obj);
}

static size_t large_object_size(void *obj)
{
#if CONF_fork
    if (auto size = headerless_size(obj)) {
        return size;
    }
#endif
    size_t offset = large_object_offset(obj);
    auto header = static_cast<page_range*>(obj);
    return header->size - offset;
}

namespace page_pool {

static std::vector<stats::pool_stats> l1_pool_stats;

// L1-pool (Percpu page buffer pool)
//
// if nr < max * 1 / 4
//    refill
//
// if nr > max * 3 / 4
//   unfill
//
// nr_cpus threads are created to help filling the L1-pool.
struct l1 {
    l1(sched::cpu* cpu)
        : _fill_thread(sched::thread::make([] { fill_thread(); },
            sched::thread::attr().pin(cpu).name(std::string("page_pool_l1_") + std::to_string(cpu->id))))
    {
        cpu_id = cpu->id;
        _fill_thread->start();
    }

    static void* alloc_page()
    {
        void* ret;
        while (!(ret = alloc_page_local())) {
            refill();
        }
        return ret;
    }

    static void free_page(void* v)
    {
        while (!free_page_local(v)) {
            unfill();
        }
    }
    static void* alloc_page_local();
    static bool free_page_local(void* v);
    void* pop()
    {
        assert(nr);
        l1_pool_stats[cpu_id]._nr = nr - 1;
        return _pages[--nr];
    }
    void push(void* page)
    {
        assert(nr < CONF_memory_l1_pool_size);
        _pages[nr++] = page;
        l1_pool_stats[cpu_id]._nr = nr;

    }
    void* top() { return _pages[nr - 1]; }
    void wake_thread() { _fill_thread->wake(); }
    static void fill_thread();
    static void refill();
    static void unfill();

    static constexpr size_t max = CONF_memory_l1_pool_size;
    static constexpr size_t watermark_lo = max * 1 / 4;
    static constexpr size_t watermark_hi = max * 3 / 4;
    size_t nr = 0;
    unsigned int cpu_id;

private:
    std::unique_ptr<sched::thread> _fill_thread;
    void* _pages[max];
};

struct page_batch {
    // Number of pages per batch
    static constexpr size_t nr_pages = CONF_memory_page_batch_size;
    void* pages[nr_pages];
};

// L2-pool (Global page buffer pool)
//
// if nr < max * 1 / 4
//    refill
//
// if nr > max * 3 / 4
//    unfill
//
// When L1-pool needs refill or unfill, it moves a batch of pages from or to
// L2-pool.
//
// When L2-pool needs refill or unfill, it moves a batch of pages from or to
// global free page list.
//
// Single thread is created to help filling the L2-pool.
class l2 {
public:
    // node == -1 is the node-agnostic global pool, used on single-node and
    // non-NUMA systems.  node >= 0 is a per-NUMA-node pool serving the ncpus
    // CPUs of that node, whose refill() prefers pages local to the node.
    explicit l2(int node = -1, size_t ncpus = sched::cpus.size())
        : _node(node)
        , _max(ncpus * (l1::max / page_batch::nr_pages))
        , _nr(0)
        , _watermark_lo(_max * 1 / 4)
        , _watermark_hi(_max * 3 / 4)
        , _stack(_max)
        , _fill_thread(sched::thread::make([=] { fill_thread(); },
              sched::thread::attr().name(node < 0 ? std::string("page_pool_l2") :
                  "page_pool_l2_" + std::to_string(node))))
    {
       _fill_thread->start();
    }

    page_batch* alloc_page_batch()
    {
        page_batch* pb;
        while (!(pb = try_alloc_page_batch())) {
            WITH_LOCK(migration_lock) {
                DROP_LOCK(preempt_lock) {
#if CONF_lazy_stack_invariant
                    assert(sched::preemptable());
#endif
                    refill();
                }
            }
        }
        return pb;
    }

    void free_page_batch(page_batch* pb)
    {
        while (!try_free_page_batch(pb)) {
            WITH_LOCK(migration_lock) {
                DROP_LOCK(preempt_lock) {
#if CONF_lazy_stack_invariant
                    assert(sched::preemptable());
#endif
                    unfill();
                }
            }
        }
    }

    page_batch* try_alloc_page_batch()
    {
        if (get_nr() < _watermark_lo) {
            _fill_thread->wake();
        }
        page_batch* pb;
        if (!_stack.pop(pb)) {
            return nullptr;
        }
        dec_nr();
        return pb;
    }

    bool try_free_page_batch(page_batch* pb)
    {
        if (get_nr() > _watermark_hi) {
            _fill_thread->wake();
        }
        if (!_stack.push(pb)) {
            return false;
        }
        inc_nr();
        return true;
    }

    void stats(stats::pool_stats &stats)
    {
        stats._nr = get_nr();
        stats._max = _max;
        stats._watermark_lo = _watermark_lo;
        stats._watermark_hi = _watermark_hi;
    }

    void fill_thread();
    void refill();
    void unfill();
    void free_batch(page_batch& batch);
    size_t get_nr() { return _nr.load(std::memory_order_relaxed); }
    void inc_nr() { _nr.fetch_add(1, std::memory_order_relaxed); }
    void dec_nr() { _nr.fetch_sub(1, std::memory_order_relaxed); }

private:
    int _node;
    size_t _max;
    std::atomic<size_t> _nr;
    size_t _watermark_lo;
    size_t _watermark_hi;
    boost::lockfree::stack<page_batch*, boost::lockfree::fixed_sized<true>> _stack;
    std::unique_ptr<sched::thread> _fill_thread;
};

std::atomic<unsigned int> l1_initialized_cnt{};
static void smp_allocator_ready();
PERCPU(l1*, percpu_l1);
static sched::cpu::notifier _notifier([] () {
    *percpu_l1 = new l1(sched::cpu::current());
    if (++l1_initialized_cnt == sched::cpus.size()) {
        l1_pool_stats.resize(sched::cpus.size());
    }
    smp_allocator_ready();
});
static inline l1& get_l1()
{
    return **percpu_l1;
}

class l2 global_l2;

// Per-NUMA-node L2 pools.  On a single-node or non-NUMA system node_l2 stays
// empty and every CPU uses global_l2.  On a multi-node system each node with
// CPUs gets its own L2, sized for its own CPUs, whose refill() prefers pages
// local to the node; each CPU draws from its node's pool, and global_l2 stays
// empty.  A drained node falls back to any page.
static std::vector<l2*> node_l2;

static void init_node_l2_pools()
{
    if (!numa::available() || numa::nr_nodes() <= 1) {
        return;
    }
    // A CPU the firmware does not place is on node 0, as node_of_cpu() says.
    std::vector<size_t> ncpus(numa::nr_nodes());
    for (auto* c : sched::cpus) {
        ncpus[numa::node_of_cpu(c->id)]++;
    }
    node_l2.resize(numa::nr_nodes());
    for (unsigned n = 0; n < numa::nr_nodes(); n++) {
        if (ncpus[n]) {
            node_l2[n] = new l2(int(n), ncpus[n]);
        }
    }
}

// Each of the N per-CPU L1 notifiers and the global L2 fill thread calls this
// once.  The last of the N + 1 creates the per-node pools, so the first SMP
// allocation already draws node-local pages, and switches on smp_allocator.
static void smp_allocator_ready()
{
    if (smp_allocator_cnt++ == sched::cpus.size()) {
        init_node_l2_pools();
        // A CPU that sees smp_allocator set goes on to read node_l2, so the
        // compiler must not move the last node_l2 store below this one.
        std::atomic_thread_fence(std::memory_order_release);
        smp_allocator = true;
    }
}

// Return the L2 pool for the calling CPU's NUMA node, or the global pool when
// per-node pools are not in use.  Every CPU's node has a pool.
static inline l2& get_l2()
{
    if (node_l2.empty()) {
        return global_l2;
    }
    return *node_l2[numa::node_of_cpu(sched::cpu::current()->id)];
}

// Percpu thread for L1 page pool
void l1::fill_thread()
{
    sched::thread::wait_until([] {return smp_allocator;});
    auto& pbuf = get_l1();
    for (;;) {
        sched::thread::wait_until([&] {
#if CONF_lazy_stack_invariant
            assert(!sched::thread::current()->is_app());
#endif
            WITH_LOCK(preempt_lock) {
                return pbuf.nr < pbuf.watermark_lo || pbuf.nr > pbuf.watermark_hi;
            }
        });
        if (pbuf.nr < pbuf.watermark_lo) {
            while (pbuf.nr + page_batch::nr_pages < pbuf.max / 2) {
                refill();
            }
        }
        if (pbuf.nr > pbuf.watermark_hi) {
            while (pbuf.nr > page_batch::nr_pages + pbuf.max / 2) {
                unfill();
            }
        }
    }
}

void l1::refill()
{
#if CONF_lazy_stack_invariant
    assert(sched::preemptable() && arch::irq_enabled());
#endif
#if CONF_lazy_stack
    arch::ensure_next_stack_page();
#endif
    SCOPE_LOCK(preempt_lock);
    auto& pbuf = get_l1();
    if (pbuf.nr + page_batch::nr_pages < pbuf.max / 2) {
        auto& l2pool = get_l2();
        auto* pb = l2pool.alloc_page_batch();
        if (pb) {
            // Other threads might have filled the array while we waited for
            // the page batch.  Make sure there is enough room to add the pages
            // we just acquired, otherwise return them.
            if (pbuf.nr + page_batch::nr_pages <= pbuf.max) {
                for (auto& page : pb->pages) {
                    pbuf.push(page);
                }
            } else {
                l2pool.free_page_batch(pb);
            }
        }
    }
}

void l1::unfill()
{
#if CONF_lazy_stack_invariant
    assert(sched::preemptable() && arch::irq_enabled());
#endif
#if CONF_lazy_stack
    arch::ensure_next_stack_page();
#endif
    SCOPE_LOCK(preempt_lock);
    auto& pbuf = get_l1();
    if (pbuf.nr > page_batch::nr_pages + pbuf.max / 2) {
        auto* pb = static_cast<page_batch*>(pbuf.top());
        for (size_t i = 0 ; i < page_batch::nr_pages; i++) {
            pb->pages[i] = pbuf.pop();
        }
        get_l2().free_page_batch(pb);
    }
}

void* l1::alloc_page_local()
{
#if CONF_lazy_stack_invariant
    assert(sched::preemptable() && arch::irq_enabled());
#endif
#if CONF_lazy_stack
    arch::ensure_next_stack_page();
#endif
    SCOPE_LOCK(preempt_lock);
    auto& pbuf = get_l1();
    if (pbuf.nr < pbuf.watermark_lo) {
        pbuf.wake_thread();
    }
    if (pbuf.nr == 0) {
        return nullptr;
    }
    return pbuf.pop();
}

bool l1::free_page_local(void* v)
{
#if CONF_lazy_stack_invariant
    assert(sched::preemptable() && arch::irq_enabled());
#endif
#if CONF_lazy_stack
    arch::ensure_next_stack_page();
#endif
    SCOPE_LOCK(preempt_lock);
    auto& pbuf = get_l1();
    if (pbuf.nr > pbuf.watermark_hi) {
        pbuf.wake_thread();
    }
    if (pbuf.nr == pbuf.max) {
        return false;
    }
    pbuf.push(v);
    return true;
}

// Global thread for L2 page pool
void l2::fill_thread()
{
    if (_node < 0) {
        smp_allocator_ready();
    }

    sched::thread::wait_until([] {return smp_allocator;});
    if (_node < 0 && !node_l2.empty()) {
        // The per-node pools serve every CPU; filling this one would only hold
        // pages that no CPU takes.
        return;
    }
    for (;;) {
        sched::thread::wait_for([=] {
                auto nr = get_nr();
                return nr < _watermark_lo || nr > _watermark_hi;
        });
        if (get_nr() < _watermark_lo) {
            refill();
        }
        if (get_nr() > _watermark_hi) {
            unfill();
        }
    }
}

void l2::refill()
{
    page_batch batch;
    page_batch* pb;
    while (get_nr() < _max / 2) {
        WITH_LOCK(free_page_ranges_lock) {
            reclaimer_thread.wait_for_minimum_memory();
            if (free_page_ranges.empty()) {
                // That is almost a guaranteed oom, but we can still have some hope
                // if we the current allocation is a small one. Another advantage
                // of waiting here instead of oom'ing directly is that we can have
                // less points in the code where we can oom, and be more
                // predictable.
                reclaimer_thread.wait_for_memory(mmu::page_size);
            }
            size_t got = 0;
            // Prefer pages local to this pool's node.  Once the node has none
            // left, take any page for the rest of the batch rather than scan
            // the free lists again for each one.
            bool local = _node >= 0;
            for (; got < page_batch::nr_pages; got++) {
                page_range *pr = nullptr;
                if (local) {
                    pr = free_page_ranges.alloc_page_from_node(_node);
                    local = pr != nullptr;
                }
                if (!pr) {
                    pr = free_page_ranges.alloc(page_size);
                }
                if (!pr) {
                    // Out of memory mid-batch. A page_batch is only usable
                    // when completely filled: the last slot doubles as the
                    // batch header (written below), and alloc_page_batch
                    // hands out all nr_pages entries. A short batch with a
                    // null in any slot would fault, so stop here and return
                    // whatever we managed to grab. Checking inside the loop
                    // (rather than only the last slot afterwards) is what
                    // makes this sound: alloc can fail on any iteration.
                    break;
                }
                batch.pages[got] = pr;
            }
            on_alloc(got * page_size);
            if (got < page_batch::nr_pages) {
                for (size_t i = 0; i < got; i++) {
                    free_page_range_locked(
                        new (batch.pages[i]) page_range(page_size));
                }
                break;
            }
        }
        // Use the last page to store other page address
        pb = static_cast<page_batch*>(batch.pages[page_batch::nr_pages - 1]);
        *pb = batch;
        if (_stack.push(pb)) {
            inc_nr();
        } else {
            // FIXME: _nr can change within {alloc,free}_page_batch_{fast,slow}
            // _stack might be full at this point, so we need to free the newly
            // allocated pages!!!
            free_batch(batch);
        }
    }
}

void l2::unfill()
{
    page_batch batch;
    page_batch* pb;
    while (get_nr() > _max / 2) {
        if (_stack.pop(pb)) {
            batch = *pb;
            dec_nr();
            free_batch(batch);
        }
    }
}

void l2::free_batch(page_batch& batch)
{
    WITH_LOCK(free_page_ranges_lock) {
        for (size_t i = 0 ; i < page_batch::nr_pages; i++) {
            auto v = batch.pages[i];
            assert(v != nullptr);
            auto pr = new (v) page_range(page_size);
            free_page_range_locked(pr);
        }
    }
}

}

namespace stats {
    // With per-node pools in use, global_l2 serves no CPU and holds nothing,
    // so report the node pools' sum instead.
    void get_global_l2_stats(pool_stats &stats)
    {
        if (page_pool::node_l2.empty()) {
            page_pool::global_l2.stats(stats);
            return;
        }
        stats = {};
        for (auto* pool : page_pool::node_l2) {
            if (!pool) {
                continue;
            }
            pool_stats node_stats;
            pool->stats(node_stats);
            stats._max += node_stats._max;
            stats._nr += node_stats._nr;
            stats._watermark_lo += node_stats._watermark_lo;
            stats._watermark_hi += node_stats._watermark_hi;
        }
    }

    void get_l1_stats(unsigned int cpu_id, pool_stats &stats)
    {
        stats._nr = page_pool::l1_pool_stats[cpu_id]._nr;
        stats._max = page_pool::l1::max;
        stats._watermark_lo = page_pool::l1::watermark_lo;
        stats._watermark_hi = page_pool::l1::watermark_hi;
    }
}

static void* early_alloc_page()
{
    WITH_LOCK(free_page_ranges_lock) {
        on_alloc(page_size);
        return static_cast<void*>(free_page_ranges.alloc(page_size));
    }
}

static void early_free_page(void* v)
{
    auto pr = new (v) page_range(page_size);
    free_page_range(pr);
}
//
// Following variables and functions are used to implement simple
// early (pre-SMP) memory allocation scheme.
mutex early_alloc_lock;
// early_object_pages holds a pointer to the beginning of the current page
// intended to be used for next early object allocation
static void* early_object_page = nullptr;
// early_alloc_next_offset points to the 0-relative address of free
// memory within a page pointed by early_object_page. Normally it is an
// offset of the first byte right after last byte of the previously
// allocated object in current page. Typically it is NOT an offset
// of next object to be allocated as we need to account for proper
// alignment and space for 2-bytes size field preceding every
// allocated object.
static size_t early_alloc_next_offset = 0;
static size_t early_alloc_previous_offset = 0;

static early_page_header* to_early_page_header(void* object)
{
    return reinterpret_cast<early_page_header*>(
            reinterpret_cast<std::uintptr_t>(object) & ~(page_size - 1));
}

static void setup_early_alloc_page() {
    early_object_page = early_alloc_page();
    early_page_header *page_header = to_early_page_header(early_object_page);
    // Set the owner field to null so that functions that free objects
    // or compute object size can differentiate between post-SMP malloc pool
    // and early (pre-SMP) allocation
    page_header->owner = nullptr;
    page_header->allocations_count = 0;
    early_alloc_next_offset = sizeof(early_page_header);
}

static bool will_fit_in_early_alloc_page(size_t size, size_t alignment)
{
    auto lowest_offset = align_up(sizeof(early_page_header) + sizeof(unsigned short), alignment);
    return lowest_offset + size <= page_size;
}

//
// This function implements simple but effective scheme
// of allocating objects of size < 4096 before SMP is setup. It does so by
// remembering where within current page free memory starts. Then it
// calculates next closest offset matching specified alignment
// and verifies there is enough space until end of the current
// page to allocate from. If not it allocates next full page
// to find enough requested space.
static void* early_alloc_object(size_t size, size_t alignment)
{
    WITH_LOCK(early_alloc_lock) {
        if (!early_object_page) {
            setup_early_alloc_page();
        }

        // Each object is preceded by 2 bytes (unsigned short) of size
        // so make sure there is enough room between new object and previous one
        size_t offset = align_up(early_alloc_next_offset + sizeof(unsigned short), alignment);

        if (offset + size > page_size) {
            setup_early_alloc_page();
            offset = align_up(early_alloc_next_offset + sizeof(unsigned short), alignment);
        }

        // Verify we have enough space to satisfy this allocation
        assert(offset + size <= page_size);

        auto ret = early_object_page + offset;
        early_alloc_previous_offset = early_alloc_next_offset;
        early_alloc_next_offset = offset + size;

        // Save size of the allocated object 2 bytes before it address
        *reinterpret_cast<unsigned short *>(ret - sizeof(unsigned short)) =
                static_cast<unsigned short>(size);
        to_early_page_header(early_object_page)->allocations_count++;
        return ret;
    }
}

//
// This function fairly rarely actually frees previously
// allocated memory. It does so only if all objects
// have been freed in a page based on allocations_count or
// if the object being freed is the last one that was allocated.
static void early_free_object(void *object)
{
    WITH_LOCK(early_alloc_lock) {
        early_page_header *page_header = to_early_page_header(object);
        assert(!page_header->owner);
        unsigned short *size_addr = reinterpret_cast<unsigned short*>(object - sizeof(unsigned short));
        unsigned short size = *size_addr;
        if (!size) {
            return;
        }

        *size_addr = 0; // Reset size to 0 so that we know this object was freed and prevent from freeing again
        page_header->allocations_count--;
        if (page_header->allocations_count <= 0) { // Any early page
            early_free_page(page_header);
            if (early_object_page == page_header) {
                early_object_page = nullptr;
            }
        }
        else if(early_object_page == page_header) { // Current early page
            // Assuming we are freeing the object that was the last one allocated,
            // simply subtract its size from the early_alloc_next_offset to arrive at the previous
            // value of early_alloc_next_offset it was when allocating last object
            void *last_obj = static_cast<void *>(page_header) + (early_alloc_next_offset - size);
            // Check if we are freeing last allocated object (free followed by malloc)
            // and deallocate if so by moving the early_alloc_next_offset to the previous
            // position
            if (last_obj == object) {
                early_alloc_next_offset = early_alloc_previous_offset;
            }
        }
    }
}

static size_t early_object_size(void* v)
{
    return *reinterpret_cast<unsigned short*>(v - sizeof(unsigned short));
}

static void* untracked_alloc_page()
{
    void* ret;

    if (!smp_allocator) {
        ret = early_alloc_page();
    } else {
        ret = page_pool::l1::alloc_page();
    }
    trace_memory_page_alloc(ret);
    return ret;
}

void* alloc_page()
{
    void *p = untracked_alloc_page();
#if CONF_memory_tracker
    tracker_remember(p, page_size);
#endif
    return p;
}

// Allocate one page, preferring memory local to NUMA node `node`.  Falls back
// to a node-agnostic allocation when the node has no free memory local to it
// in the global page-range allocator (or NUMA is not available).
//
// This is a best-effort node-preferring hint that the scheduler and
// mbind/set_mempolicy can build on.  It only sees memory still held by the
// global page-range allocator, not the pages cached in the per-CPU L1 and the
// L2 pools, so once a node's global ranges are exhausted this falls back
// instead of failing.
void* alloc_page_on_node(int node)
{
    if (node < 0 || !numa::available() || (unsigned)node >= numa::nr_nodes()) {
        return alloc_page();
    }
    void* ret = nullptr;
    WITH_LOCK(free_page_ranges_lock) {
        page_range* pr = free_page_ranges.alloc_page_from_node(node);
        if (pr) {
            on_alloc(page_size);
            ret = static_cast<void*>(pr);
        }
    }
    if (!ret) {
        // No free memory on that node: fall back rather than fail.
        return alloc_page();
    }
    trace_memory_page_alloc(ret);
#if CONF_memory_tracker
    tracker_remember(ret, page_size);
#endif
    return ret;
}

static inline void untracked_free_page(void *v)
{
    trace_memory_page_free(v);
    if (!smp_allocator) {
        return early_free_page(v);
    }
    page_pool::l1::free_page(v);
}

#if CONF_fork
// [fork-stack / CONF_fork] Bounded per-CPU page-reclaim quarantine.
//
// Corruptor #2 is the page-path sibling of corruptor #1.  The small-object
// pool's lock-free MPSC cross-CPU garbage queue
// (lockfree::unordered_queue_mpsc) links freed objects through an intrusive
// free_object::next stored INSIDE the object's backing page:
//   push(): item->next = _head; CAS(_head, item)      // 8-byte 0x500-alias store
//   pop():  _poll_list = r->next                       // consumer look-ahead
// A pool backing page can be returned to page_pool (via pool::flush_empty_pages
// -> untracked_free_page, or after the page is recycled and re-grabbed by
// pool::add_page) while a push()/pop() from the drain window still touches an
// object in it.  The 8-byte next-link store then lands in a page that page_pool
// has already recycled into a live object (a ZFS abd chunk, a range_tree btree
// leaf, a thread TCB/TLS block -- all 4096B alloc_page pages), corrupting it:
// the observed wild writes (offset 64 / 1128, value = page's own mem_area::page
// alias) into range_tree metadata, ARC read buffers (EIO), and the s_current TLS
// slot.  Corruptor #1's fix deferred the pool's own page release to a drained
// point, but a producer's concurrent push (and the consumer's _poll_list
// look-ahead) leaves a residual window this closes.
//
// Fix: never hand a freed page straight back to page_pool for immediate reuse.
// Park it in a bounded per-CPU ring for PGQUAR_DEPTH subsequent frees, so any
// in-flight MPSC next-link store drains harmlessly onto a page that is not yet a
// live object before the page is recycled.  Bounded (PGQUAR_DEPTH pages per CPU),
// so a bursty free storm cannot pin unbounded memory (which a naive
// never-reclaim would turn into OOM-then-fault).  Gated under CONF_fork; with
// conf_fork=0 free_page is byte-identical to stock OSv.
static constexpr unsigned PGQUAR_DEPTH = 512;   // 512 pages * 4K = 2 MiB per CPU
struct pgquar { void* ring[PGQUAR_DEPTH] = {}; unsigned head = 0; unsigned filled = 0; };
static PERCPU(pgquar, percpu_pgquar);
static inline void free_page_quarantined(void* v)
{
    void* evict = nullptr;
    WITH_LOCK(preempt_lock) {
        auto* q = &*percpu_pgquar;
        if (q->filled == PGQUAR_DEPTH) {
            evict = q->ring[q->head];   // oldest parked page; safe to recycle now
        }
        q->ring[q->head] = v;
        q->head = (q->head + 1) % PGQUAR_DEPTH;
        if (q->filled < PGQUAR_DEPTH) {
            q->filled++;
        }
    }
    if (evict) {
        untracked_free_page(evict);
    }
}
#endif

void free_page(void* v)
{
#if CONF_fork
    if (fork_arena::ready()) {
        free_page_quarantined(v);
#if CONF_memory_tracker
        tracker_forget(v);
#endif
        return;
    }
#endif
    untracked_free_page(v);
#if CONF_memory_tracker
    tracker_forget(v);
#endif
}

/* Allocate a huge page of a given size N (which must be a power of two)
 * N bytes of contiguous physical memory whose address is a multiple of N.
 * Memory allocated with alloc_huge_page() must be freed with free_huge_page(),
 * not free(), as the memory is not preceded by a header.
 */
void* alloc_huge_page(size_t N)
{
    WITH_LOCK(free_page_ranges_lock) {
        auto pr = free_page_ranges.alloc_aligned(N, 0, N, true);
        if (pr) {
            on_alloc(N);
            return static_cast<void*>(pr);
            // TODO: consider using tracker.remember() for each one of the small
            // pages allocated. However, this would be inefficient, and since we
            // only use alloc_huge_page in one place, maybe not worth it.
        }
        // Definitely a sign we are somewhat short on memory. It doesn't *mean* we
        // are, because that might be just fragmentation. But we wake up the reclaimer
        // just to be sure, and if this is not real pressure, it will just go back to
        // sleep
        reclaimer_thread.wake();
        trace_memory_huge_failure(free_page_ranges.size());
        return nullptr;
    }
}

void free_huge_page(void* v, size_t N)
{
    free_page_range(v, N);
}

void free_initial_memory_range(void* addr, size_t size)
{
    if (!size) {
        return;
    }
    auto a = reinterpret_cast<uintptr_t>(addr);
    auto delta = align_up(a, page_size) - a;
    if (delta > size) {
        return;
    }
    addr += delta;
    size -= delta;
    size = align_down(size, page_size);
    if (!size) {
        return;
    }

    on_new_memory(size);

    on_free(size);

    auto pr = new (addr) page_range(size);
    free_page_ranges.initial_add(pr);
}

void  __attribute__((constructor(init_prio::mempool))) setup()
{
    arch_setup_free_memory();
}

}

extern "C" {
    void* malloc(size_t size);
    void free(void* object);
    size_t malloc_usable_size(void *object);
}

static inline void* std_malloc(size_t size, size_t alignment)
{
    if ((ssize_t)size < 0)
        return libc_error_ptr<void *>(ENOMEM);
    void *ret;
#if CONF_fork
    // Fork isolation: route APPLICATION allocations to the app-slot fork arena
    // (an ordinary COW-able anonymous mapping) instead of the identity-mapped
    // mempool heap, so a forked child's private address space isolates the
    // whole app heap.  Only app threads route here (kernel allocations keep
    // using the identity heap); the decision is by caller (is_app) at malloc
    // time, while free()/realloc() decide purely by address, so a buffer
    // allocated by an app thread and freed by a kernel thread (or vice versa)
    // is always handled by the allocator that owns its address range.
    // Preemption MUST be on to route to the arena: an allocation taken with
    // preemption off (e.g. a std::container grown/written while holding
    // osv::rcu_read_lock on the dladdr / dl_iterate_phdr / modules_get path)
    // must NOT land in the COW fork arena -- a concurrent fork() COW-protects
    // the arena page and the non-preemptable write then takes an illegal COW
    // fault (page_fault asserts preemptable()).  When !preemptable() we fall
    // through to the identity kernel heap, which is mapped verbatim in every
    // address space and so is never COW-protected.  This is the single-point,
    // arch-neutral enforcement of that invariant (fork_arena::alloc has no
    // other caller), covering modules_get AND every other preempt-off site.
    if (smp_allocator && fork_arena::ready() && !fork_arena::force_kernel_heap &&
        sched::preemptable() &&
        arch::irq_enabled() &&
        sched::thread::current()->is_app()) {
        // Never the identity heap from here: it is not COW-isolated and
        // nothing frees it when the process exits.  Out of memory or arena VA
        // is a NULL return with ENOMEM.
        if (fork_arena::serves(size, alignment)) {
            ret = fork_arena::alloc(size, alignment);
        } else {
            ret = memory::mapped_malloc_app(size, alignment);
        }
#if CONF_memory_tracker
        if (ret) {
            memory::tracker_remember(ret, size);
        }
#endif
        return ret;
    }
#endif
    size_t minimum_size = std::max(size, memory::pool::min_object_size);
    if (smp_allocator && size <= memory::pool::max_object_size && alignment <= minimum_size) {
        unsigned n = ilog2_roundup(minimum_size);
        ret = memory::malloc_pools[n].alloc();
        ret = translate_mem_area(mmu::mem_area::main, mmu::mem_area::mempool,
                                 ret);
        trace_memory_malloc_mempool(ret, size, 1 << n, alignment);
    } else if (smp_allocator && alignment <= memory::pool::max_object_size && minimum_size <= alignment) {
        unsigned n = ilog2_roundup(alignment);
        ret = memory::malloc_pools[n].alloc();
        ret = translate_mem_area(mmu::mem_area::main, mmu::mem_area::mempool,
                                 ret);
        trace_memory_malloc_mempool(ret, size, 1 << n, alignment);
    } else if (!smp_allocator && memory::will_fit_in_early_alloc_page(size,alignment)) {
        ret = memory::early_alloc_object(size, alignment);
        ret = translate_mem_area(mmu::mem_area::main, mmu::mem_area::mempool,
                                 ret);
    } else if (minimum_size <= mmu::page_size && alignment <= mmu::page_size) {
        ret = mmu::translate_mem_area(mmu::mem_area::main, mmu::mem_area::page,
                                       memory::alloc_page());
        trace_memory_malloc_page(ret, size, mmu::page_size, alignment);
    } else {
        ret = memory::malloc_large(size, alignment, true, false);
    }
#if CONF_memory_tracker
    memory::tracker_remember(ret, size);
#endif
    return ret;
}

void* calloc(size_t nmemb, size_t size)
{
    if (nmemb == 0 || size == 0)
        return malloc(0);
    if (nmemb > std::numeric_limits<size_t>::max() / size)
        return nullptr;
    auto n = nmemb * size;
    auto p = malloc(n);
    if (!p)
        return nullptr;
    memset(p, 0, n);
    return p;
}

static size_t object_size(void *object)
{
#if CONF_fork
    if (fork_arena::contains(object)) {
        return fork_arena::usable_size(object);
    }
    // The window lies in the debug area, whose allocator would read a header
    // that is not there.
    if (mmu::stack_window::contains(object)) {
        abort("object_size() of stack window memory %p\n", object);
    }
#endif
    if (!mmu::is_linear_mapped(object, 0)) {
        size_t offset = memory::large_object_offset(object);
        size_t* ret_header = static_cast<size_t*>(object);
        return *ret_header - offset;
    }

    switch (mmu::get_mem_area(object)) {
    case mmu::mem_area::main:
        return memory::large_object_size(object);
    case mmu::mem_area::mempool:
        object = mmu::translate_mem_area(mmu::mem_area::mempool,
                                         mmu::mem_area::main, object);
        {
            auto pool = memory::pool::from_object(object);
            if (pool)
                return pool->get_size();
            else
                return memory::early_object_size(object);
        }
    case mmu::mem_area::page:
        return mmu::page_size;
    case mmu::mem_area::debug:
        return dbg::object_size(object);
    default:
        abort();
    }
}

static inline void* std_realloc(void* object, size_t size)
{
    if (!object)
        return malloc(size);
    if (!size) {
        free(object);
        return nullptr;
    }

    size_t old_size = object_size(object);
    size_t copy_size = size > old_size ? old_size : size;
    void* ptr = malloc(size);
    if (ptr) {
        memcpy(ptr, object, copy_size);
        free(object);
    }

    return ptr;
}

void free(void* object)
{
    trace_memory_free(object);
    if (!object) {
        return;
    }
#if CONF_memory_tracker
    memory::tracker_forget(object);
#endif

#if CONF_fork
    // Fork-arena allocations live below phys_mem (so is_linear_mapped() is
    // false for them); dispatch them by address range BEFORE the linear-map
    // check so they never fall into the large/mmap free path.
    if (fork_arena::contains(object)) {
        return fork_arena::free(object);
    }
    // Window memory is freed only by free_kernel_stack(), which knows its size.
    if (mmu::stack_window::contains(object)) {
        abort("free() of stack window memory %p\n", object);
    }
#endif

    if (!mmu::is_linear_mapped(object, 0)) {
        return memory::mapped_free_large(object);
    }

    switch (mmu::get_mem_area(object)) {
    case mmu::mem_area::page:
        object = mmu::translate_mem_area(mmu::mem_area::page,
                                         mmu::mem_area::main, object);
        return memory::free_page(object);
    case mmu::mem_area::main:
         return memory::free_large(object);
    case mmu::mem_area::mempool:
        object = mmu::translate_mem_area(mmu::mem_area::mempool,
                                         mmu::mem_area::main, object);
        {
            auto pool = memory::pool::from_object(object);
            if (pool)
                return pool->free(object);
            else
                return memory::early_free_object(object);
        }
    case mmu::mem_area::debug:
        return dbg::free(object);
    default:
        abort();
    }
}

namespace dbg {

// debug allocator - give each allocation a new virtual range, so that
// any use-after-free will fault.

bool enabled;

using mmu::debug_base;
// FIXME: we assume the debug memory space is infinite (which it nearly is)
// and don't reuse space
std::atomic<char*> free_area{debug_base};
struct header {
    explicit header(size_t sz) : size(sz), size2(sz) {
        memset(fence, '$', sizeof fence);
    }
    ~header() {
        assert(size == size2);
        assert(std::all_of(fence, std::end(fence), [=](char c) { return c == '$'; }));
    }
    size_t size;
    char fence[16];
    size_t size2;
};
static const size_t pad_before = 2 * mmu::page_size;
static const size_t pad_after = mmu::page_size;

static __thread bool recursed;

void* malloc(size_t size, size_t alignment)
{
    if (!enabled || recursed) {
        return std_malloc(size, alignment);
    }

    recursed = true;
    auto unrecurse = defer([&] { recursed = false; });

    WITH_LOCK(memory::free_page_ranges_lock) {
        memory::reclaimer_thread.wait_for_minimum_memory();
    }

    // There will be multiple allocations needed to satisfy this allocation; request
    // access to the emergency pool to avoid us holding some lock and then waiting
    // in an internal allocation
    WITH_LOCK(memory::reclaimer_lock) {
        auto asize = align_up(size, mmu::page_size);
        auto padded_size = pad_before + asize + pad_after;
        if (alignment > mmu::page_size) {
            // Our allocations are page-aligned - might need more
            padded_size += alignment - mmu::page_size;
        }
        char* v = free_area.fetch_add(padded_size, std::memory_order_relaxed);
        // The large malloc area is the upper half of the debug area.
        assert(v + padded_size <= reinterpret_cast<char*>(mmu::large_malloc_area_base));
        // change v so that (v + pad_before) is aligned.
        v += align_up(v + pad_before, alignment) - (v + pad_before);
        mmu::vpopulate(v, mmu::page_size);
        new (v) header(size);
        v += pad_before;
        mmu::vpopulate(v, asize);
        memset(v + size, '$', asize - size);
        // fill the memory with garbage, to catch use-before-init
        uint8_t garbage = 3;
        std::generate_n(v, size, [&] { return garbage++; });
        return v;
    }
}

void free(void* v)
{
    assert(!recursed);
    recursed = true;
    auto unrecurse = defer([&] { recursed = false; });
    WITH_LOCK(memory::reclaimer_lock) {
        auto h = static_cast<header*>(v - pad_before);
        auto size = h->size;
        auto asize = align_up(size, mmu::page_size);
        char* vv = reinterpret_cast<char*>(v);
        assert(std::all_of(vv + size, vv + asize, [=](char c) { return c == '$'; }));
        h->~header();
        mmu::vdepopulate(h, mmu::page_size);
        mmu::vdepopulate(v, asize);
        mmu::vcleanup(h, pad_before + asize);
    }
}

static inline size_t object_size(void* v)
{
    return static_cast<header*>(v - pad_before)->size;
}

}

void* malloc(size_t size)
{
    static_assert(alignof(max_align_t) >= 2 * sizeof(size_t),
                  "alignof(max_align_t) smaller than glibc alignment guarantee");
    auto alignment = alignof(max_align_t);
    if (alignment > size) {
        alignment = 1ul << ilog2_roundup(size);
    }
#if CONF_memory_debug == 0
    void* buf = std_malloc(size, alignment);
#else
    void* buf = dbg::malloc(size, alignment);
#endif

    trace_memory_malloc(buf, size, alignment);
    return buf;
}

OSV_LIBC_API
void* realloc(void* obj, size_t size)
{
    void* buf = std_realloc(obj, size);
    trace_memory_realloc(obj, size, buf);
    return buf;
}

extern "C" OSV_LIBC_API
void *reallocarray(void *ptr, size_t nmemb, size_t elem_size)
{
    size_t bytes;
    if (__builtin_mul_overflow(nmemb, elem_size, &bytes)) {
        errno = ENOMEM;
        return 0;
    }
    return realloc(ptr, nmemb * elem_size);
}

OSV_LIBC_API
size_t malloc_usable_size(void* obj)
{
    if ( obj == nullptr ) {
        return 0;
    }
    return object_size(obj);
}

// posix_memalign() and C11's aligned_alloc() return an aligned memory block
// that can be freed with an ordinary free().

int posix_memalign(void **memptr, size_t alignment, size_t size)
{
    // posix_memalign() but not aligned_alloc() adds an additional requirement
    // that alignment is a multiple of sizeof(void*). We don't verify this
    // requirement, and rather always return memory which is aligned at least
    // to sizeof(void*), even if lesser alignment is requested.
    if (!is_power_of_two(alignment)) {
        return EINVAL;
    }
#if CONF_memory_debug == 0
    void* ret = std_malloc(size, alignment);
#else
    void* ret = dbg::malloc(size, alignment);
#endif
    trace_memory_malloc(ret, size, alignment);
    if (!ret) {
        return ENOMEM;
    }
    // Until we have a full implementation, just croak if we didn't get
    // the desired alignment.
    assert (!(reinterpret_cast<uintptr_t>(ret) & (alignment - 1)));
    *memptr = ret;
    return 0;

}

void *aligned_alloc(size_t alignment, size_t size)
{
    void *ret;
    int error = posix_memalign(&ret, alignment, size);
    if (error) {
        errno = error;
        return NULL;
    }
    return ret;
}

// memalign() is an older variant of aligned_alloc(), which does not require
// that size be a multiple of alignment.
// memalign() is considered to be an obsolete SunOS-ism, but Linux's glibc
// supports it, and some applications still use it.
OSV_LIBC_API
void *memalign(size_t alignment, size_t size)
{
    return aligned_alloc(alignment, size);
}

namespace memory {

void enable_debug_allocator()
{
    dbg::enabled = true;
}

#if CONF_fork
// Kernel thread and syscall stacks, which every address space must map
// identically.  Linear-map memory is preferred, but only for a free contiguous
// range: under fork, large kernel allocations may not fall back to a private
// mapping, so once physical memory fragments a blocking request for a 64 KiB
// or 256 KiB stack can wait forever with plenty of memory free.  When no
// contiguous range is free one comes from the stack window instead, which is
// shared by every address space and needs no contiguity.  See stack_window.hh
// for why a window stack is not physically contiguous and what that means for
// DMA from a stack buffer.
void* alloc_kernel_stack(size_t size)
{
    fork_arena::kernel_heap_scope kh;
    if (size <= page_size) {
        return malloc(size);
    }
    if (auto p = malloc_large(size, page_size, false, true)) {
        return p;
    }
    if (auto p = mmu::stack_window::alloc(size)) {
        return p;
    }
    return malloc_large(size, page_size, true, true);
}

void headerless_init()
{
    size_t n;
    WITH_LOCK(free_page_ranges_lock) {
        n = free_page_ranges.nr_pages();
    }
    auto t = static_cast<uint16_t*>(alloc_phys_contiguous_aligned(n * sizeof(uint16_t), page_size));
    memset(t, 0, n * sizeof(uint16_t));
    headerless_n = n;
    headerless_pages.store(t, std::memory_order_release);
}

void free_kernel_stack(void* p, size_t size)
{
    if (mmu::stack_window::contains(p)) {
        mmu::stack_window::free(p, size);
    } else {
        free(p);
    }
}
#endif

void* alloc_phys_contiguous_aligned(size_t size, size_t align, bool block)
{
    assert(is_power_of_two(align));
    // make use of the standard large allocator returning properly aligned
    // physically contiguous memory:
    auto ret = malloc_large(size, align, block, true);
    assert (!(reinterpret_cast<uintptr_t>(ret) & (align - 1)));
    return ret;
}

void free_phys_contiguous_aligned(void* p)
{
    free_large(p);
}

bool throttling_needed()
{
#if CONF_memory_jvm_balloon
    if (!balloon_api) {
        return false;
    }

    return balloon_api->ballooning();
#else
    return false;
#endif
}

#if CONF_memory_jvm_balloon
jvm_balloon_api *balloon_api = nullptr;
#endif
}

extern "C" void* alloc_contiguous_aligned(size_t size, size_t align)
{
    return memory::alloc_phys_contiguous_aligned(size, align, true);
}

extern "C" void free_contiguous_aligned(void* p)
{
    memory::free_phys_contiguous_aligned(p);
}
