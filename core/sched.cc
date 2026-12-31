/*
 * Copyright (C) 2013 Cloudius Systems, Ltd.
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

#include <osv/sched.hh>
#include <osv/mmu.hh>
#include <list>
#include <osv/mutex.h>
#include <osv/rwlock.h>
#include <mutex>
#include <osv/debug.hh>
#include <osv/irqlock.hh>
#include <osv/align.hh>
#include <osv/interrupt.hh>
#include <smp.hh>
#include "osv/trace.hh"
#include <osv/percpu.hh>
#include <osv/prio.hh>
#include <osv/elf.hh>
#include <stdlib.h>
#include <math.h>
#include <unordered_map>
#include <osv/wait_record.hh>
#include <osv/preempt-lock.hh>
#include <osv/condvar.h>
#include <osv/printf.hh>
#include <osv/kernel_config_fork.h>
#include <osv/mempool.hh>
#if CONF_fork
#include <osv/fork_arena.hh>
// Defined in libc/process/fork.cc: take and drop a reference on the fork
// process a thread of an exec'd program belongs to (see fork_process()).
extern "C" void fork_process_get(void *p);
extern "C" void fork_process_put(void *p);
#endif
#include <osv/app.hh>
#include <osv/kernel_config_sched_load_balance_ms.h>
#include <osv/symbols.hh>
#include <osv/stubbing.hh>
#include <algorithm>
#include <osv/kernel_config_lazy_stack.h>
#include <osv/kernel_config_lazy_stack_invariant.h>
#include <osv/kernel_config_sched_wake_pull.h>

MAKE_SYMBOL(sched::thread::current);
MAKE_SYMBOL(sched::cpu::current);
MAKE_SYMBOL(sched::get_preempt_counter);
MAKE_SYMBOL(sched::preemptable);
MAKE_SYMBOL(sched::preempt);
MAKE_SYMBOL(sched::preempt_disable);
MAKE_SYMBOL(sched::preempt_enable);

int futex(int *uaddr, int op, int val, const struct timespec *timeout, int *uaddr2, uint32_t val3);

__thread char* percpu_base;

extern char _percpu_start[], _percpu_end[];

using namespace osv;
using namespace osv::clock::literals;

namespace sched {

TRACEPOINT(trace_sched_idle, "");
TRACEPOINT(trace_sched_idle_ret, "");
TRACEPOINT(trace_sched_switch, "to %p vold=%g vnew=%g", thread*, float, float);
TRACEPOINT(trace_sched_wait, "");
TRACEPOINT(trace_sched_wait_ret, "");
TRACEPOINT(trace_sched_wake, "wake %p", thread*);
TRACEPOINT(trace_sched_migrate, "thread=%p cpu=%d", thread*, unsigned);
TRACEPOINT(trace_sched_queue, "thread=%p", thread*);
TRACEPOINT(trace_sched_load, "load=%d", size_t);
TRACEPOINT(trace_sched_preempt, "");
TRACEPOINT(trace_sched_ipi, "cpu %d", unsigned);
TRACEPOINT(trace_sched_yield, "");
TRACEPOINT(trace_sched_yield_switch, "");
TRACEPOINT(trace_sched_sched, "");
TRACEPOINT(trace_timer_set, "timer=%p time=%d", timer_base*, s64);
TRACEPOINT(trace_timer_reset, "timer=%p time=%d", timer_base*, s64);
TRACEPOINT(trace_timer_cancel, "timer=%p", timer_base*);
TRACEPOINT(trace_timer_fired, "timer=%p", timer_base*);
TRACEPOINT(trace_thread_create, "thread=%p", thread*);

std::vector<cpu*> cpus __attribute__((init_priority((int)init_prio::cpus)));

#if CONF_sched_wake_pull
// An idle CPU pulls only from a victim whose runqueue holds at least this
// many threads.  The idle thread waits in the runqueue whenever it is not
// running, so 2 means one queued thread besides the idle thread.
static constexpr unsigned wake_pull_min_depth = 2;
#endif

thread __thread * s_current;
cpu __thread * current_cpu;

unsigned __thread preempt_counter = 1;
bool __thread need_reschedule = false;

elf::tls_data tls;

inter_processor_interrupt wakeup_ipi{IPI_WAKEUP, [] {}};

#if CONF_sched_wake_pull
// An idle CPU sends this IPI to the busiest CPU to ask it for one runnable
// thread.  The handler runs on the busiest CPU with interrupts disabled, so it
// changes only that CPU's own runqueue, as load_balance() does when it
// migrates a thread away.
inter_processor_interrupt sched_pull_ipi{IPI_SCHED_PULL,
    [] { cpu::current()->donate_to_puller(); }};
#endif

constexpr float cmax = 0x1P63;
constexpr float cinitial = 0x1P-63;

static inline float exp_tau(thread_runtime::duration t) {
    // return expf((float)t/(float)tau);
    // Approximate e^x as much faster 1+x for x<0.001 (the error is O(x^2)).
    // Further speed up by comparing and adding integers as much as we can:
    static constexpr int m = tau.count() / 1000;
    static constexpr float invtau = 1.0f / tau.count();
    if (t.count() < m && t.count() > -m)
        return (tau.count() + t.count()) * invtau;
    else
        return expf(t.count() * invtau);
}

// fastlog2() is an approximation of log2, designed for speed over accuracy
// (it is accurate to roughly 5 digits).
// The function is copyright (C) 2012 Paul Mineiro, released under the
// BSD license. See https://code.google.com/p/fastapprox/.
static inline float
fastlog2 (float x)
{
    union { float f; u32 i; } vx = { x };
    union { u32 i; float f; } mx = { (vx.i & 0x007FFFFF) | 0x3f000000 };
    float y = vx.i;
    y *= 1.1920928955078125e-7f;
    return y - 124.22551499f - 1.498030302f * mx.f
            - 1.72587999f / (0.3520887068f + mx.f);
}

static inline float taulog(float f) {
    //return tau * logf(f);
    // We don't need the full accuracy of logf - we use this in time_until(),
    // where it's fine to overshoot, even significantly, the correct time
    // because a thread running a bit too much will "pay" in runtime.
    // We multiply by 1.01 to ensure overshoot, not undershoot.
    static constexpr float tau2 = tau.count() * 0.69314718f * 1.01;
    return tau2 * fastlog2(f);
}

static constexpr runtime_t inf = std::numeric_limits<runtime_t>::infinity();

mutex cpu::notifier::_mtx;
std::list<cpu::notifier*> cpu::notifier::_notifiers __attribute__((init_priority((int)init_prio::notifiers)));

}

#include "arch-switch.hh"

namespace sched {

void *alloc_thread_storage(size_t align, size_t size)
{
#if CONF_fork
    // Force the identity kernel heap: a thread object is dereferenced by the
    // scheduler from every address space, so it must not land in the COW fork
    // arena (which would give each address space a private copy).
    fork_arena::kernel_heap_scope kh;
    // The object embeds its exception stack (64 KiB on aarch64), so like a
    // kernel stack it must not wait for a free contiguous range: try one
    // without blocking, then the stack window (page-aligned), then wait.
    if (size > mmu::page_size && align <= mmu::page_size) {
        if (auto p = memory::alloc_phys_contiguous_aligned(size, align, false)) {
            return p;
        }
        if (auto p = mmu::stack_window::alloc(size)) {
            return p;
        }
    }
    return aligned_alloc(align, size);
#else
    return aligned_alloc(align, size);
#endif
}

void free_thread_storage(void *p)
{
#if CONF_fork
    // Only alloc_thread_storage(..., sizeof(thread)) hands out window memory.
    memory::free_kernel_stack(p, sizeof(thread));
#else
    free(p);
#endif
}

// Detached threads are cleaned up by a pool of reaper threads, one per CPU
// (at least two).
// _mtx only guards the zombie list: a reaper takes one zombie under it and
// joins and cleans it up without it.  A cleanup can be slow (a fork child's
// tears down its address space and fds, and can sleep on I/O), and every
// thread that ends meanwhile needs _mtx in add_zombie(), so holding it across
// a cleanup would stall them all; one reaper would also make every cleanup
// wait for the one before it.  Cleanups of different threads run in parallel.
class thread::reaper {
public:
    reaper();
    void reap();
    void add_zombie(thread* z);
private:
    mutex _mtx;
    condvar _cond;
    // Intrusive zombie list (no node allocation on add_zombie -- see the
    // _zombie_link comment in sched.hh).
    bi::list<thread,
             bi::member_hook<thread, bi::list_member_hook<>, &thread::_zombie_link>,
             bi::constant_time_size<false>> _zombies;
};

cpu::cpu(unsigned _id)
    : id(_id)
    , preemption_timer(*this)
    , idle_thread()
    , terminating_thread(nullptr)
    , c(cinitial)
    , renormalize_count(0)
{
    auto pcpu_size = _percpu_end - _percpu_start;
    // We want the want the per-cpu area to be aligned as the most strictly
    // aligned per-cpu variable. This is probably CACHELINE_ALIGNED (64 bytes)
    // but we'll be even stricter, and go for page (4096 bytes) alignment.
    percpu_base = (char *) aligned_alloc(4096, pcpu_size);
    memcpy(percpu_base, _percpu_start, pcpu_size);
    percpu_base -= reinterpret_cast<size_t>(_percpu_start);
    if (id == 0) {
        ::percpu_base = percpu_base;
    }
}

void cpu::init_idle_thread()
{
    running_since = osv::clock::uptime::now();
    std::string name = std::string("idle") + std::to_string(id);
    idle_thread = thread::make([this] { idle(); }, thread::attr().pin(this).name(name));
    idle_thread->set_priority(thread::priority_idle);
}

// Estimating a *running* thread's total cpu usage (in thread::thread_clock())
// requires knowing a pair [running_since, cpu_time_at_running_since].
// Since we can't read a pair of u64 values atomically, nor want to slow down
// context switches by additional memory fences, our solution is to write
// a single 64 bit "_cputime_estimator" which is atomically written with
// 32 bits from each of the above values. We arrive at 32 bits by dropping
// the cputime_shift=10 lowest bits (so we get microsec accuracy instead of ns)
// and the 22 highest bits (so our range is reduced to about 2000 seconds, but
// since context switches occur much more frequently than that, we're ok).
constexpr unsigned cputime_shift = 10;
void thread::cputime_estimator_set(
        osv::clock::uptime::time_point running_since,
        osv::clock::uptime::duration total_cpu_time)
{
    u32 rs = running_since.time_since_epoch().count() >> cputime_shift;
    u32 tc = total_cpu_time.count() >> cputime_shift;
    _cputime_estimator.store(rs | ((u64)tc << 32), std::memory_order_relaxed);
}
void thread::cputime_estimator_get(
        osv::clock::uptime::time_point &running_since,
        osv::clock::uptime::duration &total_cpu_time)
{
    u64 e = _cputime_estimator.load(std::memory_order_relaxed);
    u64 rs = ((u64)(u32) e) << cputime_shift;
    u64 tc = (e >> 32) << cputime_shift;
    // Recover the (64-32-cputime_shift) high-order bits of rs and tc that we
    // didn't save in _cputime_estimator, by taking the current values of the
    // bits in the current time and _total_cpu_time, respectively.
    // These high bits usually remain the same if little time has passed, but
    // there's also the chance that the old value was close to the cutoff, and
    // just a short passing time caused the high-order part to increase by one
    // since we saved _cputime_estimator. We recognize this case, and
    // decrement the high-order part when recovering the saved value. To do
    // this correctly, we need to assume that less than 2^(32+cputime_shift-1)
    // ns have passed since the estimator was saved. This is 2200 seconds for
    // cputime_shift=10, way longer than our typical context switches.
    constexpr u64 ho = (std::numeric_limits<u64>::max() &
            ~(std::numeric_limits<u64>::max() >> (64 - 32 - cputime_shift)));
    u64 rs_ref = osv::clock::uptime::now().time_since_epoch().count();
    u64 tc_ref = _total_cpu_time.count();
    u64 rs_ho = rs_ref & ho;
    u64 tc_ho = tc_ref & ho;
    if ((rs_ref & ~ho) < rs) {
        rs_ho -= (1ULL << (32 + cputime_shift));
    }
    if ((tc_ref & ~ho) < tc) {
        tc_ho -= (1ULL << (32 + cputime_shift));
    }
    running_since = osv::clock::uptime::time_point(
            osv::clock::uptime::duration(rs_ho | rs));
    total_cpu_time = osv::clock::uptime::duration(tc_ho | tc);
}

// Note that this is a static (class) function, which can only reschedule
// on the current CPU, not on an arbitrary CPU. Allowing to run one CPU's
// scheduler on a different CPU would be disastrous.
void cpu::schedule()
{
#if CONF_lazy_stack
    sched::ensure_next_stack_page_if_preemptable();
#endif
    WITH_LOCK(irq_lock) {
#ifdef __aarch64__
        reschedule_from_interrupt(sched::cpu::current(), false, thyst);
#else
        current()->reschedule_from_interrupt();
#endif
    }
}

// In aarch64 port, the reschedule_from_interrupt() needs to be implemented
// in assembly (please see arch/aarch64/sched.S) to give us better control
// which registers are used and which ones are saved and restored during
// the context switch. In essence, most of the original reschedule_from_interrupt()
// code up to switch_to() is shared with aarch64-specific cpu::schedule_next_thread()
// that is called from reschedule_from_interrupt() in arch/arch64/sched.S assembly.
// The logic executed after switch_to() that makes up destroy_current_cpu_terminating_thread()
// is called from arch/arch64/sched.S as well.
// At the end, we define reschedule_from_interrupt() in C++ for x86_64 and schedule_next_thread()
// and destroy_current_cpu_terminating_thread() in C++ for aarch64.
#ifdef __aarch64__
inline thread_switch_data cpu::schedule_next_thread(bool called_from_yield,
                                                    thread_runtime::duration preempt_after)
{
    thread_switch_data switch_data;
#else
void cpu::reschedule_from_interrupt(bool called_from_yield,
                                    thread_runtime::duration preempt_after)
{
#endif
    trace_sched_sched();
    assert(sched::exception_depth <= 1);
    need_reschedule = false;
    handle_incoming_wakeups();

    auto now = osv::clock::uptime::now();
    auto interval = now - running_since;
    running_since = now;
    if (interval <= 0) {
        // During startup, the clock may be stuck and we get zero intervals.
        // To avoid scheduler loops, let's make it non-zero.
        // Also ignore backward jumps in the clock.
        interval = context_switch_penalty;
    }
    thread* p = thread::current();

    const auto p_status = p->_detached_state->st.load();
    assert(p_status != thread::status::queued);

    p->_total_cpu_time += interval;
    p->_runtime.ran_for(interval);

    if (p_status == thread::status::running) {
        // The current thread is still runnable. Check if it still has the
        // lowest runtime, and update the timer until the next thread's turn.
        if (runqueue.empty()) {
            preemption_timer.cancel();
#ifdef __aarch64__
            return switch_data;
#else
            return;
#endif
        } else if (!called_from_yield) {
            auto &t = *runqueue.begin();
            if (p->_realtime._priority > 0) {
                // Only switch to a higher-priority realtime thread
                if (t._realtime._priority <= p->_realtime._priority) {
#ifdef __aarch64__
                    return switch_data;
#else
                    return;
#endif
                }
            } else if (t._realtime._priority == 0 && p->_runtime.get_local() < t._runtime.get_local()) {
                preemption_timer.cancel();
                auto delta = p->_runtime.time_until(t._runtime.get_local());
                if (delta > 0) {
                    preemption_timer.set_with_irq_disabled(now + delta);
                }
#ifdef __aarch64__
                return switch_data;
#else
                return;
#endif
            }
        } else { /* called_from_yield */
            if (p->_realtime._priority > 0) {
                auto &t = *runqueue.begin();
                // When yielding, only switch if the next thread has a higher
                // or same priority as p (i.e., don't switch if t it has a
                // lesser priority than p).
                if (t._realtime._priority < p->_realtime._priority) {
#ifdef __aarch64__
                    return switch_data;
#else
                    return;
#endif
                }
            }
        }
        // If we're here, p no longer has the lowest runtime. Before queuing
        // p, return the runtime it borrowed for hysteresis.
        p->_runtime.hysteresis_run_stop();
        p->_detached_state->st.store(thread::status::queued);

        if (!called_from_yield) {
            // POSIX requires that if a real-time thread doesn't yield but
            // rather is preempted by a higher-priority thread, it be
            // reinserted into the runqueue first, not last, among its equals.
            enqueue_first_equal(*p);
        }

        trace_sched_preempt();
        p->stat_preemptions.incr();
    } else {
        // p is no longer running, so we'll switch to a different thread.
        // Return the runtime p borrowed for hysteresis.
        p->_runtime.hysteresis_run_stop();
    }

    auto ni = runqueue.begin();
    auto n = &*ni;
    runqueue.erase(ni);
    n->cputime_estimator_set(now, n->_total_cpu_time);
    assert(n->_detached_state->st.load() == thread::status::queued);
    trace_sched_switch(n, p->_runtime.get_local(), n->_runtime.get_local());

    if (called_from_yield) {
        enqueue(*p);
    }

    if (n == idle_thread) {
        trace_sched_idle();
    } else if (p == idle_thread) {
        trace_sched_idle_ret();
    }
    n->stat_switches.incr();

    trace_sched_load(runqueue.size());

    n->_detached_state->st.store(thread::status::running);
    n->_runtime.hysteresis_run_start();

    assert(n!=p);

    if (p->_detached_state->st.load(std::memory_order_relaxed) == thread::status::queued
            && p != idle_thread) {
        n->_runtime.add_context_switch_penalty();
    }
    preemption_timer.cancel();
    if (n->_realtime._priority == 0) {
        if (!called_from_yield) {
            if (!runqueue.empty()) {
                auto& t = *runqueue.begin();
                auto delta = n->_runtime.time_until(t._runtime.get_local());
                if (delta > 0) {
                    preemption_timer.set_with_irq_disabled(now + delta);
                }
            }
        } else {
            preemption_timer.set_with_irq_disabled(now + preempt_after);
        }
    }

    bool idle = n == idle_thread;
    if (running_idle_thread.load(std::memory_order_relaxed) != idle) { // don't write into a cache line if it can be avoided
        running_idle_thread.store(idle, std::memory_order_seq_cst);
    }
    if (lazy_flush_tlb.exchange(false, std::memory_order_seq_cst)) {
        mmu::flush_tlb_local();
    }
#ifdef __aarch64__
#if CONF_fork
    // Fork timer-park (see the x86 block below and cpu::park_timers): remove the
    // OUTGOING app thread's app-stack timers from THIS cpu's per-CPU timer list
    // while its address space is still loaded, so a later timer IRQ in a foreign
    // address space never dereferences its on-stack timer nodes.  Cheap no-op
    // until a fork child address space exists.
    if (p->is_app()) {
        park_timers(*p);
    }
    // Fork COW address-space reload: tell the context switch (arch/aarch64/sched.S)
    // which TTBR0_EL1 to load when switching INTO n.  Only when n's address space
    // differs from the outgoing thread's, so the common single-AS case reloads
    // nothing (and triggers no TLB flush).  Stored in n's thread_state and read
    // at the stack swap in the asm -- the aarch64 analogue of x86 reloading CR3
    // at the rsp/rbp swap.  0 means "no address-space change".
    n->_state.reload_ttbr0 = (n->_current_as != p->_current_as)
                                 ? mmu::pt_root_phys(n->_current_as) : 0;
#endif
    switch_data.old_thread_state = &(p->_state);
    switch_data.new_thread_state = &(n->_state);
    return switch_data;
}
#else
#if CONF_fork
    // Fork timer-park: remove the OUTGOING app thread's app-stack timers from
    // THIS cpu's per-CPU timer list before we switch (its address space is
    // still loaded, so its on-stack timer nodes are valid to walk here).  We
    // park on EVERY app-thread switch-out, not just AS-crossing ones: the
    // per-CPU timer list is walked from IRQ context in whatever AS the CPU
    // holds, so it must only ever contain the CURRENTLY-running app thread's
    // app-stack timers (plus kernel/identity timers, which are valid in every
    // AS).  An app thread's timers left in the list after it stops running
    // would be dereferenced through a foreign AS on the next timer IRQ -> a
    // wild page fault in non-preemptable context (arch/x64/mmu.cc:38).  Kernel
    // threads (!is_app) keep identity-memory timers, so they are never parked.
    // See cpu::park_timers.
    if (p->is_app()) {
        park_timers(*p);
    }
#endif
    n->switch_to();
#if CONF_fork
    // We are now running as the thread that this reschedule scheduled OUT
    // earlier and is now resuming; its own address space is loaded.  Re-insert
    // its parked app-stack timers (safe -- its AS is current).  cpu::current()
    // because 'this' is stale after switch_to.
    cpu::current()->unpark_timers(*thread::current());
#endif
#endif

    // Note: after the call to n->switch_to(), we should no longer use any of
    // the local variables, nor "this" object, because we just switched to n's
    // stack and the values we can access now are those that existed in the
    // reschedule call which scheduled n out, and will now be returning.
    // So to get the current cpu, we must use cpu::current(), not "this".
#ifdef __aarch64__
extern "C" void destroy_current_cpu_terminating_thread()
{
#if CONF_fork
    // Now running as the thread this reschedule switched IN; its address space
    // is loaded, so re-inserting its on-stack app timers is safe (foreign-AS
    // IRQ walks can no longer hit them).  cpu::current() because 'this' from the
    // scheduling frame is stale after the asm context switch.
    cpu::current()->unpark_timers(*thread::current());
#endif
#endif
    if (cpu::current()->terminating_thread) {
        cpu::current()->terminating_thread->destroy();
        cpu::current()->terminating_thread = nullptr;
    }
}

#ifdef __aarch64__
extern "C" thread_switch_data cpu_schedule_next_thread(cpu* cpu,
                                                       bool called_from_yield,
                                                       thread_runtime::duration preempt_after)
{
    return cpu->schedule_next_thread(called_from_yield, preempt_after);
}
#endif

void cpu::timer_fired()
{
    // nothing to do, preemption will happen if needed
}

struct idle_poll_lock_type {
    explicit idle_poll_lock_type(cpu& c) : _c(c) {}
    void lock() { _c.idle_poll_start(); }
    void unlock() { _c.idle_poll_end(); }
    cpu& _c;
};

void cpu::idle_poll_start()
{
    idle_poll.store(true, std::memory_order_relaxed);
}

void cpu::idle_poll_end()
{
    idle_poll.store(false, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_seq_cst);
}

void cpu::send_wakeup_ipi()
{
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (!idle_poll.load(std::memory_order_relaxed) && runqueue.size() <= 1) {
        trace_sched_ipi(id);
        wakeup_ipi.send(this);
    }
}

// How long an idle CPU polls incoming_wakeups before it halts. Halting
// (arch::wait_for_interrupt) is a VM exit under a hypervisor, and waking a
// halted CPU takes an IPI, so on a request/reply workload, where a CPU's thread
// is woken again shortly after it blocks, catching the wake while spinning
// saves several VM exits per request. Spinning on a CPU that stays idle only
// burns host CPU, so the window adapts per CPU, like Linux's halt-polling
// (halt_poll_ns) but in the guest:
//   - A wake caught while spinning, or just before halting, sets the window to
//     idle_spin_max, so a CPU that is woken often stays fully polled.
//   - A halt is not enough to shrink it, since a busy CPU also halts now and
//     then. After idle_shrink_after consecutive halts, each further halt halves
//     the window, down to idle_spin_floor.
// idle_spin_max comes from the --idle-spin-max boot option. A lower cap saves
// host CPU where it is billed or shared, and gives up the gain on the wakes
// that come later than the cap. The cap must stay well below the period of
// OSv's own periodic threads (pagecache's access scanner runs every
// millisecond): an otherwise idle CPU that one of them wakes within the window
// keeps spinning forever. So the loader accepts at most idle_spin_max_limit.
// The floor is more than zero, so that send_wakeup_ipi()'s idle_poll handshake
// can still avoid the IPI for a CPU that is about to halt. A cap below the
// floor lowers the floor to the cap: with a cap of 0, an idle CPU halts after
// one round of 64 polls.
static constexpr std::chrono::nanoseconds idle_spin_floor{2000};
static constexpr unsigned idle_shrink_after = 4;
constexpr std::chrono::nanoseconds cpu::idle_spin_max_limit;
std::chrono::nanoseconds cpu::idle_spin_max = cpu::idle_spin_max_limit;

void cpu::do_idle()
{
    do {
        idle_poll_lock_type idle_poll_lock{*this};
#if CONF_sched_wake_pull
        // Ask the busiest CPU to donate one runnable thread.  This runs once
        // per idle entry, not per spin iteration, so the IPI rate is bounded
        // by the number of idle CPUs rather than by the wake rate.  The
        // donated thread arrives through incoming_wakeups and is picked up by
        // the spin loop below.
        try_pull_from_busiest();
#endif
        WITH_LOCK(idle_poll_lock) {
            // spin for a bit before halting
            auto end = osv::clock::uptime::now() + idle_spin_window;
            for (unsigned ctr = 1; ; ++ctr) {
                handle_incoming_wakeups();
                if (!runqueue.empty()) {
                    idle_spin_window = idle_spin_max;
                    idle_halt_streak = 0;
                    return;
                }
                // Reading the clock costs more than a poll, so check it only
                // every 64 polls.
                if (ctr % 64 == 0 && osv::clock::uptime::now() >= end) {
                    break;
                }
            }
        }
#if CONF_lazy_stack_invariant
        assert(!thread::current()->is_app());
#endif
        std::unique_lock<irq_lock_type> guard(irq_lock);
        handle_incoming_wakeups();
        if (!runqueue.empty()) {
            idle_spin_window = idle_spin_max;
            idle_halt_streak = 0;
            return;
        }
        if (idle_halt_streak < idle_shrink_after) {
            ++idle_halt_streak;
        } else {
            idle_spin_window = std::max(idle_spin_window / 2,
                                        std::min(idle_spin_floor, idle_spin_max));
        }
        guard.release();
        arch::wait_for_interrupt(); // this unlocks irq_lock
        handle_incoming_wakeups();
    } while (runqueue.empty());
}

void start_early_threads();

void cpu::idle()
{
    // The idle thread must not sleep, because the whole point is that the
    // scheduler can always find at least one runnable thread.
    // We set preempt_disable just to help us verify this.
#if CONF_lazy_stack_invariant
    assert(!thread::current()->is_app());
#endif
    preempt_disable();
    idle_spin_window = idle_spin_max;

    if (id == 0) {
        start_early_threads();
    }

    while (true) {
        do_idle();
        // We have idle priority, so this runs the thread on the runqueue:
        schedule();
    }
}

void cpu::handle_incoming_wakeups()
{
#if CONF_lazy_stack_invariant
    assert(!arch::irq_enabled() || !thread::current()->is_app());
#endif
    cpu_set queues_with_wakes{incoming_wakeups_mask.fetch_clear()};
    if (!queues_with_wakes) {
        return;
    }
    // The idle thread may run with a deferred TLB flush (see
    // flush_tlb_all()), but resume_timers() below touches the timers of the
    // threads coming to this CPU, which may be on their stacks - in memory
    // that may have been mapped again since this CPU last flushed its TLB.
    // Every wakeup, even from this CPU, comes through here, so check the
    // flag before paying for the exchange. A relaxed load is enough: if a
    // flush is needed, its munmap() happened before the memory was mapped
    // again and before a thread using it was queued here, and the
    // fetch_clear() above synchronizes with that queueing.
    if (lazy_flush_tlb.load(std::memory_order_relaxed) &&
            lazy_flush_tlb.exchange(false, std::memory_order_seq_cst)) {
        mmu::flush_tlb_local();
    }
    for (auto i : queues_with_wakes) {
        irq_save_lock_type irq_lock;
        WITH_LOCK(irq_lock) {
            auto& q = incoming_wakeups[i];
            while (!q.empty()) {
                auto& t = q.front();
                q.pop_front();
                if (&t == thread::current()) {
                    // Special case of current thread being woken before
                    // having a chance to be scheduled out.
                    t._detached_state->st.store(thread::status::running);
                } else if (t.tcpu() != this) {
                    // Thread was woken on the wrong cpu. Can be a side-effect
                    // of sched::thread::pin(thread*, cpu*). Do nothing.
                } else {
                    t._detached_state->st.store(thread::status::queued);
                    // Make sure the CPU-local runtime measure is suitably
                    // normalized. We may need to convert a global value to the
                    // local value when waking up after a CPU migration, or to
                    // perform renormalizations which we missed while sleeping.
                    t._runtime.update_after_sleep();
                    enqueue(t);
#if CONF_fork
                    // A parked fork thread's timers must be resumed in ITS OWN
                    // address space (on switch-in, via cpu::unpark_timers), not
                    // here -- this runs in whatever AS the waking CPU holds, and
                    // resume_timers() would walk the thread's on-stack timer
                    // nodes through a foreign AS and fault.  Skip the resume for
                    // a parked thread; unpark_timers does it when it runs.
                    if (!t._timers_parked) {
                        t.resume_timers();
                    }
#else
                    t.resume_timers();
#endif
                }
            }
        }
    }

    trace_sched_load(runqueue.size());
}

void cpu::enqueue(thread& t)
{
    trace_sched_queue(&t);
    runqueue.insert_equal(t);
}

// When the run queue has several threads with equal thread_runtime_compare,
// enqueue() puts a thread after its equals, while enqueue_first_equal()
// puts it before its equals. The distinction is mostly interesting for real-
// time priority threads.
void cpu::enqueue_first_equal(thread& t)
{
    trace_sched_queue(&t);
    runqueue.insert_before(runqueue.lower_bound(t), t);
}

void cpu::init_on_cpu()
{
    arch.init_on_cpu();
    clock_event->setup_on_cpu();
}

unsigned cpu::load()
{
    return runqueue.size();
}

// function to pin the *current* thread:
void thread::pin(cpu *target_cpu)
{
    // Note that this code may proceed to migrate the current thread even if
    // it was protected by a migrate_disable(). It is the thread's own fault
    // for doing this to itself... The function to pin a different thread
    // (below) waits for that different thread to leave migrate_disable().
    thread &t = *current();
    if (!t._pinned) {
        // _pinned comes with a +1 increase to _migration_counter.
        migrate_disable();
        t._pinned = true;
    }
    // A concurrent wake() or another thread's pin() of this thread can keep
    // it from moving in one pass (see below), so try until it runs on the
    // target.
    for (cpu *source_cpu; (source_cpu = cpu::current()) != target_cpu;) {
        // We want to wake this thread on the target CPU, but can't do this
        // while it is still running on this CPU. So we need a different thread
        // to complete the wakeup. We could re-use an existing thread (e.g., the
        // load balancer thread) but a "good-enough" dirty solution is to
        // temporarily create a new ad-hoc thread, "wakeme".
        //
        // wakeme also moves t to the target CPU, because only it can do so
        // safely: until t has switched out, t is still this CPU's running
        // thread, and the scheduler call below must find t's CPU, its
        // per-CPU variables and its runtime as they were.  Changing them
        // first would make that call account t's run time to the target CPU
        // and move this CPU's preemption timer in and out of the target CPU's
        // timer list, without the target's interrupts disabled.
        bool do_wakeme = false;
        thread_unique_ptr wakeme(thread::make_unique([&] () {
            wait_until([&] { return do_wakeme; });
            // wakeme is pinned to source_cpu and was woken there with
            // interrupts disabled, so t has switched out by now.  Move it the
            // way load_balance() moves a queued thread; the target CPU
            // resumes its timers and converts its runtime when it enqueues
            // it.  t must still belong to this CPU.  Another thread's
            // pin(&t, ...) may have moved it meanwhile, or load_balance() may
            // have, after another thread's unpin(&t).  Only code on this CPU
            // can move it off this CPU, so the check holds under irq_lock.
            // The exchange keeps a concurrent wake() from queueing t on this
            // CPU while it is being moved.  A signal handler may also have
            // held t here since pin() checked (hold_here() sees t on this
            // CPU until it is moved), and a held thread stays.  If any check
            // fails, wakeme leaves t alone and pin() tries again.
            WITH_LOCK(irq_lock) {
                auto expected = status::waiting;
                if (t.tcpu() == cpu::current() &&
                    t._interrupt_holds.load(std::memory_order_seq_cst) == 0 &&
                    t._detached_state->st.compare_exchange_strong(expected, status::waking)) {
                    trace_sched_migrate(&t, target_cpu->id);
                    t.stat_migrations.incr();
#if CONF_fork
                    // t switched out as an app thread may have parked its
                    // timers on this CPU's list: unlink it here, as
                    // load_balance() does, so it is never left on a foreign
                    // CPU's list.  It stays parked and unparks when it runs.
                    cpu::unlink_parked(t);
#endif
                    t.suspend_timers();
                    t._runtime.export_runtime();
                    t._detached_state->_cpu = target_cpu;
                    t.remote_thread_local_var(::percpu_base) = target_cpu->percpu_base;
                    t.remote_thread_local_var(current_cpu) = target_cpu;
                    t._detached_state->st.store(status::waiting);
                }
            }
            t.wake();
        }, sched::thread::attr().pin(source_cpu)));
        wakeme->start();
#if CONF_lazy_stack
        sched::ensure_next_stack_page_if_preemptable();
#endif
        WITH_LOCK(irq_lock) {
            // A held thread runs only while its signal handler is blocked;
            // leaving now would let it run beside the handler once the
            // handler resumes.
            while (t._interrupt_holds.load(std::memory_order_seq_cst)) {
                DROP_LOCK(irq_lock) {
                    thread::sleep(std::chrono::milliseconds(1));
                }
            }
            // Note that wakeme is on source_cpu, and irq is disabled, so it
            // will not actually run until we stop running.  Starting it may
            // have preempted us, and meanwhile another thread's pin(&t, ...)
            // may have moved us, or load_balance() may have, after another
            // thread's unpin(&t).  Then only let wakeme finish, and try again
            // from the CPU we are on now.
            if (cpu::current() == source_cpu) {
                t._detached_state->st.store(thread::status::waiting);
                wakeme->wake_with_irq_or_preemption_disabled([&] { do_wakeme = true; });
#ifdef __aarch64__
                reschedule_from_interrupt(source_cpu, false, thyst);
#else
                source_cpu->reschedule_from_interrupt();
#endif
            } else {
                wakeme->wake_with_irq_or_preemption_disabled([&] { do_wakeme = true; });
            }
        }
        // wakeme will be implicitly join()ed here.
    }
}

// function to pin another thread:
void thread::pin(thread *t, cpu *target_cpu)
{
    if (t == current()) {
        thread::pin(target_cpu);
        return;
    }
    // To work on the target thread, we need to run code on the same CPU on
    // where the target thread is currently running. We start here a new
    // helper thread to follow the target thread's CPU. We could have also
    // re-used an existing thread (e.g., the load balancer thread).
    thread_unique_ptr helper(thread::make_unique([&] {
#if CONF_lazy_stack_invariant
        assert(!thread::current()->is_app());
#endif
        WITH_LOCK(irq_lock) {
            // This thread started on the same CPU as t, but by now t might
            // have moved. If that happened, we need to move too.
            while (sched::cpu::current() != t->tcpu()) {
                DROP_LOCK(irq_lock) {
                    thread::pin(t->tcpu());
                }
            }
            // At this point, t is not running and it belongs to this CPU, and
            // we hold the irq lock, so we can mess with t's data structures.
            if (t->_pinned) {
                // The thread was already pin()ed, explaining 1 on
                // _migration_lock_counter. Remove this pinning, so the code
                // below can pin it again and not think a temporary
                // migration_disable() is in force.
                t->_migration_lock_counter--;
            }
            if (t->tcpu() == target_cpu) {
                t->_migration_lock_counter++;
                t->_pinned = true;
                return;
            }
            // The target thread might be temporarily holding a migration lock
            // and we must not migrate it in the middle of this, nor move it
            // away from a signal handler interrupting it (see hold_here()).
            // Currently we sleep a bit and retry, I don't know if there's a
            // better way.
            while (t->_migration_lock_counter ||
                   t->_interrupt_holds.load(std::memory_order_seq_cst)) {
                t->_migration_lock_counter++;
                DROP_LOCK(irq_lock) {
                    debug("sched::thread::pin() retrying\n");
                    // we drop the irq lock but still hold migration lock on t
                    // and also the helper thread is pinned, so when we get
                    // the irq lock back, they will still be on same CPU.
                    sched::thread::sleep(std::chrono::milliseconds(1));
                }
                t->_migration_lock_counter--;
            }
            t->_migration_lock_counter = 1;
            t->_pinned = true;
            // Racing with another CPU doing t->wake() is a complication.
            // The biggest risk is that t will be woken up on the new (target)
            // CPU, but read old values for some of its variables. Let's avoid
            // this risk by pretending that the thread is already waking up.
            // After this pretense we will have to really wake it up at the
            // end (if not, we may lose a real wakeup!). That may be a
            // spurious wakeup, but spurious wakeups are fine.
            // Importantly, if the thread was already woken on this CPU before
            // we moved it and woken it again, handle_incoming_wakeups() on
            // this CPU will notice it doesn't belong to it and ignore it.
            if (t->_detached_state->st.load(std::memory_order_relaxed)
                    == status::waiting) {
                t->_detached_state->st.store(status::waking);
            }
            switch (t->_detached_state->st.load(std::memory_order_relaxed)) {
            case status::prestarted:
            case status::sending_lock:
            case status::waking:
                trace_sched_migrate(t, target_cpu->id);
                t->stat_migrations.incr();
#if CONF_fork
                // Migrating a possibly-parked thread: unlink it from its
                // (source == this) cpu's parked list first, so it never stays
                // linked on a foreign cpu's list after the move.
                cpu::unlink_parked(*t);
#endif
                t->suspend_timers();
                t->_runtime.export_runtime();
                t->_detached_state->_cpu = target_cpu;
                t->remote_thread_local_var(::percpu_base) = target_cpu->percpu_base;
                t->remote_thread_local_var(current_cpu) = target_cpu;
                // May be a spurious wakeup, but that doesn't matter (see
                // comment above).
                if (t->_detached_state->st.load(std::memory_order_relaxed) == status::waking) {
                    t->_detached_state->st.store(status::waiting);
                    t->wake_with_irq_disabled();
                }
                break;
            case status::queued:
                current_cpu->runqueue.erase(current_cpu->runqueue.iterator_to(*t));
                trace_sched_migrate(t, target_cpu->id);
                t->stat_migrations.incr();
#if CONF_fork
                cpu::unlink_parked(*t);
#endif
                t->suspend_timers();
                t->_runtime.export_runtime();
                t->_detached_state->_cpu = target_cpu;
                t->remote_thread_local_var(::percpu_base) = target_cpu->percpu_base;
                t->remote_thread_local_var(current_cpu) = target_cpu;
                // pretend the thread was waiting, so we can wake it
                t->_detached_state->st.store(status::waiting);
                t->wake_with_irq_disabled();
                break;
            default:
                // Thread is in an unexpected state (for example, already
                // terminated, or not started), and cannot be moved.
                return;
            }
        }
    }, sched::thread::attr().pin(t->tcpu())));
    helper->start();
    helper->join();
}

// Each path that moves another thread off its CPU runs on that CPU with
// interrupts off and checks the hold under irq_lock: the load balancer and
// the idle CPUs' pull skip a held thread, pin(thread*)'s helper waits for the
// holds to drop, and the wakeme helper of a thread pinning itself leaves a
// held thread where it is (that thread's pin() also waits for its holds
// before it switches out).  So once this returns true the thread stays on
// this CPU until release_hold().
bool thread::hold_here()
{
    WITH_LOCK(irq_lock) {
        if (tcpu() != cpu::current()) {
            return false;
        }
        _interrupt_holds.fetch_add(1, std::memory_order_relaxed);
    }
    return true;
}

void thread::unpin()
{
    // Unpinning the current thread is straightforward. But to work on a
    // different thread safely, without risking races with concurrent attempts
    // to pin, unpin, or migrate the same thread, we need to run the actual
    // unpinning code on the same CPU as the target thread.
    if (this == current()) {
#if CONF_lazy_stack_invariant
        assert(arch::irq_enabled() && sched::preemptable());
#endif
#if CONF_lazy_stack
        arch::ensure_next_stack_page();
#endif
        WITH_LOCK(preempt_lock) {
            if (_pinned) {
                _pinned = false;
                 std::atomic_signal_fence(std::memory_order_release);
                _migration_lock_counter--;
            }
        }
        return;
    }
    thread_unique_ptr helper(thread::make_unique([this] {
#if CONF_lazy_stack_invariant
        assert(!thread::current()->is_app());
#endif
        WITH_LOCK(preempt_lock) {
            // helper thread started on the same CPU as "this", but by now
            // "this" might migrated. If that happened helper need to migrate.
            while (sched::cpu::current() != this->tcpu()) {
                DROP_LOCK(preempt_lock) {
                    thread::pin(this->tcpu());
                }
            }
            if (_pinned) {
                _pinned = false;
                 std::atomic_signal_fence(std::memory_order_release);
                _migration_lock_counter--;
            }
        }
    }, sched::thread::attr().pin(tcpu())));
    helper->start();
    helper->join();
}

// The load balancer is the only mechanism that spreads threads across CPUs:
// thread::start() places a new thread on its creator's CPU and thread::wake()
// re-wakes a blocked thread on the CPU it last ran on, so neither disperses
// work by itself.  Running once every 100ms and migrating a single thread per
// wakeup is far too slow for a workload that fans out many threads from one
// parent (e.g. a server that forks or spawns a worker per connection): the
// workers pile onto the few CPUs they were started/woken on while the rest of
// the machine sits idle, and a 1-thread-per-100ms drip cannot catch up under a
// high request rate.  So this runs more often (the interval is configurable via
// CONF_sched_load_balance_ms), and on each pass keeps migrating the
// most-migratable queued thread to the least-loaded CPU until this CPU is no
// longer more loaded than that CPU, or until it has sent its excess over the
// mean load.  So a pass drains this CPU's whole share of the imbalance (which
// can be larger than the CPU count) rather than a single thread of it, and the
// balancers of all CPUs together send no more than the total excess, even
// when they all pick the same destination at once.
void cpu::load_balance()
{
    notifier::fire();
    timer tmr(*thread::current());
    while (true) {
        tmr.set(osv::clock::uptime::now() + std::chrono::milliseconds(CONF_sched_load_balance_ms));
        thread::wait_until([&] { return tmr.expired(); });
        if (runqueue.empty()) {
            continue;
        }
        // Each thread we migrate this pass is queued on its destination CPU but
        // has not yet been dequeued there, so cpu::load() (runqueue.size()) does
        // not yet reflect it.  Track the migrations we have queued per CPU so
        // both the least-loaded selection and the stop condition use an
        // effective load (current load + pending arrivals); otherwise the same
        // destination would keep looking least-loaded and we would pile the
        // whole imbalance onto one CPU instead of spreading it.
        std::vector<unsigned> pending(cpus.size(), 0);
        // Send at most this CPU's excess over the mean load, or one thread if
        // it has none.  Other CPUs' balancers may pick the same destination in
        // the same pass, and its load() does not count what they sent until it
        // takes those threads in; capping each sender at its own excess bounds
        // what they send together.  load() is runqueue.size(), which leaves
        // out the running thread and counts the idle thread while it is
        // queued, so on every CPU it is the number of runnable threads other
        // than the idle thread.  Here it counts this thread too, which is not
        // migratable, hence the -1 in mine and in the total.
        unsigned total = 0;
        for (auto c : cpus) {
            total += c->load();
        }
        const unsigned mine = load() - 1;
        const unsigned mean = (total - 1 + cpus.size() - 1) / cpus.size();
        const unsigned budget = mine > mean ? mine - mean : 1;
        unsigned migrated = 0;
        while (migrated < budget) {
            auto min = *std::min_element(cpus.begin(), cpus.end(),
                    [&pending](cpu* c1, cpu* c2) {
                        return c1->load() + pending[c1->id] <
                               c2->load() + pending[c2->id];
                    });
            if (min == this) {
                break;
            }
            // Stop once this CPU has at most one more runnable thread than
            // that one (this thread aside, as above): moving one would only
            // swap the two loads.
            if (min->load() + pending[min->id] + 2 >= load()) {
                break;
            }
#if CONF_lazy_stack_invariant
            assert(!thread::current()->is_app());
#endif
            WITH_LOCK(irq_lock) {
                auto i = std::find_if(runqueue.rbegin(), runqueue.rend(),
                        [](thread& t) {
                            return t._migration_lock_counter == 0 &&
                                   t._interrupt_holds.load(std::memory_order_seq_cst) == 0;
                        });
                if (i == runqueue.rend()) {
                    break;
                }
                auto& mig = *i;
                trace_sched_migrate(&mig, min->id);
                runqueue.erase(std::prev(i.base()));  // i.base() returns off-by-one
                // we won't race with wake(), since we're not thread::waiting
                assert(mig._detached_state->st.load() == thread::status::queued);
                mig._detached_state->st.store(thread::status::waking);
#if CONF_fork
                // A preempted (queued) app thread may be parked on THIS cpu's list
                // (park_timers runs on every app-thread switch-out).  Unlink it here,
                // on its owning (source) cpu, before it migrates to `min`, so it is
                // never left linked on a foreign cpu's parked list.
                cpu::unlink_parked(mig);
#endif
                mig.suspend_timers();
                mig._detached_state->_cpu = min;
                // Convert the CPU-local runtime measure to a globally meaningful
                // measure
                mig._runtime.export_runtime();
                mig.remote_thread_local_var(::percpu_base) = min->percpu_base;
                mig.remote_thread_local_var(current_cpu) = min;
                mig.stat_migrations.incr();
                min->incoming_wakeups[id].push_back(mig);
                min->incoming_wakeups_mask.set(id);
                // FIXME: avoid if the cpu is alive and if the priority does not
                // FIXME: warrant an interruption
                min->send_wakeup_ipi();
                pending[min->id]++;
            }
            migrated++;
        }
    }
}

#if CONF_sched_wake_pull
// Called from the idle path when this CPU has an empty runqueue and is about
// to poll or halt.  Rather than wait up to 100ms for some CPU's load_balance()
// to notice the imbalance, ask the busiest CPU to give this one a queued
// thread.  This addresses OSv issue #396.
//
// The request rate is bounded by the number of idle CPUs, not by the wake
// rate: only idle CPUs ask, a CPU that receives a thread stops being idle,
// and each victim holds at most one outstanding request (pull_donate_to).
//
// The cost: when thread A wakes thread B on the same CPU, B is queued until A
// blocks.  An idle CPU that looks in that window takes B, and from then on
// every wake between A and B crosses CPUs.  A higher wake_pull_min_depth
// avoids that for a single pair but loses most of the gain for a fan-out to
// as many workers as CPUs, which is why this is off by default.
//
// Returns true if a request was sent.
bool cpu::try_pull_from_busiest()
{
    // Only pull when genuinely idle.
    if (!runqueue.empty()) {
        return false;
    }
    // Find the busiest CPU by runqueue depth.  Bounded scan over cpus[].
    cpu* busiest = nullptr;
    unsigned best = wake_pull_min_depth;
    for (cpu* c : cpus) {
        if (c == this) {
            continue;
        }
        unsigned d = c->load();
        if (d >= best) {
            best = d;
            busiest = c;
        }
    }
    if (!busiest) {
        return false;   // nobody has a queued thread to give
    }
    // Publish our request on the victim.  If another idle CPU already has a
    // request outstanding there, leave it: one at a time keeps the IPI rate
    // low and stops two idle CPUs from competing for the same thread.
    cpu* expected = nullptr;
    if (!busiest->pull_donate_to.compare_exchange_strong(
            expected, this, std::memory_order_acq_rel)) {
        return false;
    }
    sched_pull_ipi.send(busiest);
    return true;
}

// IPI handler on the busiest CPU: give one migratable queued thread to the
// CPU recorded in pull_donate_to.  Interrupts are disabled here, so changing
// this CPU's runqueue and the thread's timers and runtime is safe; the steps
// are the same as in load_balance().
void cpu::donate_to_puller()
{
    cpu* dst = pull_donate_to.exchange(nullptr, std::memory_order_acq_rel);
    if (!dst || dst == this) {
        return;
    }
    // Give a thread only if one is still queued besides the idle thread, so
    // this CPU does not hand off its last runnable thread.
    if (runqueue.size() < wake_pull_min_depth) {
        return;
    }
    // Take the last migratable thread in the runqueue, as load_balance()
    // does, but never a fork timer-parked thread.
    auto i = std::find_if(runqueue.rbegin(), runqueue.rend(),
            [](thread& t) {
                if (t._migration_lock_counter != 0 ||
                    t._interrupt_holds.load(std::memory_order_seq_cst) != 0) {
                    return false;
                }
#if CONF_fork
                // A fork timer-parked thread's sched::timer nodes live on its
                // private (per-address-space COW) stack; their coherence relies
                // on the park machinery RESUMING them in the thread's OWN
                // address space on switch-in (cpu::unpark_timers).  The
                // wake-pull steal moves the thread cross-cpu from THIS IPI
                // handler (running in whatever AS the victim holds), which
                // races that AS-local resume and can leave a freed timer_base
                // linked in a per-cpu timer list; the next timer IRQ then walks
                // the dangling node in timer_set::expire() (reads _time at
                // offset 0x30 off a near-null node) and faults in
                // non-preemptable IRQ context.  The timer-driven load balancer
                // (a thread, not an IPI) still rebalances such threads; only the
                // opportunistic IPI steal of a parked thread is skipped.
                if (t._timers_parked) {
                    return false;
                }
#endif
                return true;
            });
    if (i == runqueue.rend()) {
        return;
    }
    auto& mig = *i;
    trace_sched_migrate(&mig, dst->id);
    runqueue.erase(std::prev(i.base()));
    assert(mig._detached_state->st.load() == thread::status::queued);
    mig._detached_state->st.store(thread::status::waking);
    mig.suspend_timers();
    mig._detached_state->_cpu = dst;
    mig._runtime.export_runtime();
    mig.remote_thread_local_var(::percpu_base) = dst->percpu_base;
    mig.remote_thread_local_var(current_cpu) = dst;
    mig.stat_migrations.incr();
    dst->incoming_wakeups[id].push_back(mig);
    dst->incoming_wakeups_mask.set(id);
    // Always send the IPI: the requester may already have halted in
    // wait_for_interrupt(), and send_wakeup_ipi() skips the IPI for a CPU
    // that is idle polling, so the thread could sit unnoticed.
    wakeup_ipi.send(dst);
}
#endif // CONF_sched_wake_pull

cpu::notifier::notifier(std::function<void ()> cpu_up)
    : _cpu_up(cpu_up)
{
    WITH_LOCK(_mtx) {
        _notifiers.push_back(this);
    }
}

cpu::notifier::~notifier()
{
    WITH_LOCK(_mtx) {
        _notifiers.remove(this);
    }
}

void cpu::notifier::fire()
{
    WITH_LOCK(_mtx) {
        for (auto n : _notifiers) {
            n->_cpu_up();
        }
    }
}

void thread::yield(thread_runtime::duration preempt_after)
{
    trace_sched_yield();
    auto t = current();
#if CONF_lazy_stack_invariant
    assert(arch::irq_enabled());
#endif
#if CONF_lazy_stack
    sched::ensure_next_stack_page_if_preemptable();
#endif
    std::lock_guard<irq_lock_type> guard(irq_lock);
    // FIXME: drive by IPI
    cpu::current()->handle_incoming_wakeups();
    // FIXME: what about other cpus?
    if (cpu::current()->runqueue.empty()) {
        return;
    }
    assert(t->_detached_state->st.load() == status::running);
    // Do not yield to a thread with idle priority
    thread &tnext = *(cpu::current()->runqueue.begin());
    if (tnext.priority() == thread::priority_idle) {
        return;
    }
    trace_sched_yield_switch();

#ifdef __aarch64__
    reschedule_from_interrupt(cpu::current(), true, preempt_after);
#else
    cpu::current()->reschedule_from_interrupt(true, preempt_after);
#endif
}

void thread::set_priority(float priority)
{
    _runtime.set_priority(priority);
}

float thread::priority() const
{
    return _runtime.priority();
}

void thread::set_realtime_priority(unsigned priority)
{
    _realtime._priority = priority;
}

unsigned thread::realtime_priority() const
{
    return _realtime._priority;
}

void thread::set_realtime_time_slice(thread_realtime::duration time_slice)
{
    if (time_slice > 0) {
        WARN_ONCE("set_realtime_time_slice() used but real-time time slices"
                " not yet supported");
    }
    _realtime._time_slice = time_slice;
}

thread_realtime::duration thread::realtime_time_slice() const {
    return _realtime._time_slice;
}

sched::thread::status thread::get_status() const
{
    return _detached_state->st.load(std::memory_order_relaxed);
}

thread::stack_info::stack_info()
    : begin(nullptr), size(0), deleter(nullptr)
{
}

thread::stack_info::stack_info(void* _begin, size_t _size)
    : begin(_begin), size(_size), deleter(nullptr)
{
    auto end = align_down(begin + size, 16);
    size = static_cast<char*>(end) - static_cast<char*>(begin);
}

void thread::stack_info::default_deleter(thread::stack_info si)
{
#if CONF_fork
    memory::free_kernel_stack(si.begin, si.size);
#else
    free(si.begin);
#endif
}

// thread_map is used for a list of all threads, but also as a map from
// numeric (4-byte) threads ids to the thread object, to support Linux
// functions which take numeric thread ids.
static mutex thread_map_mutex;
using id_type = std::result_of<decltype(&thread::id)(thread)>::type;
std::unordered_map<id_type, thread *> thread_map
    __attribute__((init_priority((int)init_prio::threadlist)));

static thread_runtime::duration total_app_time_exited(0);

thread_runtime::duration thread::thread_clock() {
    if (this == current()) {
#if CONF_lazy_stack_invariant
        assert(arch::irq_enabled() && sched::preemptable());
#endif
#if CONF_lazy_stack
        arch::ensure_next_stack_page();
#endif
        WITH_LOCK (preempt_lock) {
            // Inside preempt_lock, we are running and the scheduler can't
            // intervene and change _total_cpu_time or _running_since
            return _total_cpu_time +
                    (osv::clock::uptime::now() - tcpu()->running_since);
        }
    } else {
        auto status = _detached_state->st.load(std::memory_order_acquire);
        if (status == thread::status::running) {
            // The cputime_estimator set before the status is already visible.
            // Even if the thread stops running now, cputime_estimator will
            // remain; Our max overshoot will be the duration of this code.
            osv::clock::uptime::time_point running_since;
            osv::clock::uptime::duration total_cpu_time;
            cputime_estimator_get(running_since, total_cpu_time);
            return total_cpu_time +
                    (osv::clock::uptime::now() - running_since);
        } else {
            // _total_cpu_time is set before setting status, so it is already
            // visible. During this code, the thread might start running, but
            // it doesn't matter, total_cpu_time will remain. Our maximum
            // undershoot will be the duration that this code runs.
            // FIXME: we assume reads/writes to _total_cpu_time are atomic.
            // They are, but we should use std::atomic to guarantee that.
            return _total_cpu_time;
        }
    }
}

// Return the total amount of cpu time used by the process. This is the amount
// of time that passed since boot multiplied by the number of CPUs, from which
// we subtract the time spent in the idle threads.
// Besides the idle thread, we do not currently account for "steal time",
// i.e., time in which the hypervisor preempted us and ran other things.
// In other words, when a hypervisor gives us only a part of a CPU, we pretend
// it is still a full CPU, just a slower one. Ordinary CPUs behave similarly
// when faced with variable-speed CPUs.
osv::clock::uptime::duration process_cputime()
{
    // FIXME: This code does not handle the possibility of CPU hot-plugging.
    // See issue #152 for a suggested solution.
    auto ret = osv::clock::uptime::now().time_since_epoch();
    ret *= sched::cpus.size();
    for (sched::cpu *cpu : sched::cpus) {
        ret -= cpu->idle_thread->thread_clock();
    }
    // idle_thread->thread_clock() may make tiny (<microsecond) temporary
    // mistakes when racing with the idle thread's starting or stopping.
    // To ensure that process_cputime() remains monotonous, we monotonize it.
    static std::atomic<osv::clock::uptime::duration> lastret;
    auto l = lastret.load(std::memory_order_relaxed);
    while (ret > l &&
           !lastret.compare_exchange_weak(l, ret, std::memory_order_relaxed));
    if (ret < l) {
        ret = l;
    }
    return ret;
}

std::chrono::nanoseconds osv_run_stats()
{
    thread_runtime::duration total_app_time;

    WITH_LOCK(thread_map_mutex) {
        total_app_time = total_app_time_exited;
        for (auto th : thread_map) {
            thread *t = th.second;
            total_app_time += t->thread_clock();
        }
    }
    return std::chrono::duration_cast<std::chrono::nanoseconds>(total_app_time);
}

int thread::numthreads()
{
    SCOPE_LOCK(thread_map_mutex);
    return thread_map.size();
}

// We reserve a space in the end of the PID space, so we can reuse those
// special purpose ids for other things. 4096 positions is arbitrary, but
// <<should be enough for anybody>> (tm)
constexpr unsigned int tid_max = UINT_MAX - 4096;
unsigned long thread::_s_idgen = 0;

thread *thread::find_by_id(unsigned int id)
{
    auto th = thread_map.find(id);
    if (th == thread_map.end())
        return NULL;
    return (*th).second;
}

void* thread::do_remote_thread_local_var(void* var)
{
    auto tls_cur = static_cast<char*>(current()->_tcb->tls_base);
    auto tls_this = static_cast<char*>(this->_tcb->tls_base);
    auto offset = static_cast<char*>(var) - tls_cur;
    return tls_this + offset;
}

thread::thread(std::function<void ()> func, attr attr, bool main, bool app)
    : _func(func)
    , _runtime(thread::priority_default)
    , _detached_state(new detached_state(this))
    , _attr(attr)
    , _migration_lock_counter(0)
    , _pinned(false)
    , _id(0)
    , _cleanup([this] { dispose(this); })
    , _app(app)
    , _joiner(nullptr)
{
    trace_thread_create(this);
#if CONF_fork
    // Inherit the creating thread's address space (AS0 for the very first
    // threads).  fork() reassigns the child thread to its private child AS.
    _current_as = sched::s_current ? sched::s_current->_current_as
                                   : mmu::kernel_address_space();
    mmu::as_hold(_current_as);
    // An application thread of an exec'd fork child belongs to its process.
    if (app && sched::s_current && sched::s_current->_fork_process) {
        _fork_process = sched::s_current->_fork_process;
        fork_process_get(_fork_process);
    }
#endif

    if (!main && sched::s_current) {
        auto app = application::get_current().get();
        if (override_current_app) {
            app = override_current_app;
        }
        if (_app && app) {
            _app_runtime = app->runtime();
        }
    }
    setup_tcb();
    // module 0 is always the core:
    assert(_tls.size() == elf::program::core_module_index);
    _tls.push_back((char *)_tcb->tls_base);
    if (_app_runtime) {
        auto& offsets = _app_runtime->app.lib()->initial_tls_offsets();
        for (unsigned i = 1; i < offsets.size(); i++) {
            if (!offsets[i]) {
                _tls.push_back(nullptr);
            } else {
                _tls.push_back(reinterpret_cast<char*>(_tcb) + offsets[i]);
            }
        }
    }
    update_dtv();

    WITH_LOCK(thread_map_mutex) {
        if (!main) {
            auto ttid = _s_idgen;
            auto tid = ttid;
            do {
                tid++;
                if (tid > tid_max) { // wrap around
                    tid = 1;
                }
                if (!find_by_id(tid)) {
                    _s_idgen = _id = tid;
                    thread_map.insert(std::make_pair(_id, this));
                    break;
                }
            } while (tid != ttid); // One full round trip is enough
            if (tid == ttid) {
                abort("Can't allocate a Thread ID");
            }
        }
    }
    // setup s_current before switching to the thread, so interrupts
    // can call thread::current()
    // remote_thread_local_var() doesn't work when there is no current
    // thread, so don't do this for main threads (switch_to_first will
    // do that for us instead)
    if (!main && sched::s_current) {
        remote_thread_local_var(s_current) = this;
    }
    init_stack();

    if (_attr._detached) {
        _detach_state.store(detach_state::detached);
    }

    if (_attr._pinned_cpu) {
        ++_migration_lock_counter;
        _pinned = true;
    }

    if (main) {
        _detached_state->_cpu = attr._pinned_cpu;
        _detached_state->st.store(status::running);
        if (_detached_state->_cpu == sched::cpus[0]) {
            s_current = this;
        }
        remote_thread_local_var(current_cpu) = _detached_state->_cpu;
    }

    // For debugging purposes, it is useful for threads to have names. If no
    // name was set for this one, set one by prepending ">" to parent's name.
    if (!_attr._name[0] && s_current) {
        _attr._name[0] = '>';
        strlcpy(_attr._name.data()+1, s_current->_attr._name.data(),
                sizeof(_attr._name) - 1);
    }

    _parent_id = s_current ? s_current->id() : 0;

    _clear_id = nullptr;
    _robust_list_head = nullptr;
}

static std::list<std::function<void ()>> exit_notifiers
        __attribute__((init_priority((int)init_prio::threadlist)));
static rwlock exit_notifiers_lock
        __attribute__((init_priority((int)init_prio::threadlist)));
void thread::register_exit_notifier(std::function<void ()> &&n)
{
    WITH_LOCK(exit_notifiers_lock.for_write()) {
        exit_notifiers.push_front(std::move(n));
    }
}
static void run_exit_notifiers()
{
    WITH_LOCK(exit_notifiers_lock.for_read()) {
        for (auto& notifier : exit_notifiers) {
            notifier();
        }
    }
}

// not in the header to avoid double inclusion between osv/app.hh and
// osv/sched.hh
osv::application *thread::current_app() {
    auto cur = current();

    if (!cur->_app_runtime) {
        return nullptr;
    }

    return &(cur->_app_runtime->app);
}

thread::~thread()
{
    if (!_attr._detached) {
        join();
    }
    // The thread has ended, so it cannot arm a timer again.
    cancel_thread_alarm(this);
    WITH_LOCK(thread_map_mutex) {
        thread_map.erase(_id);
        total_app_time_exited += _total_cpu_time;
    }
    if (_attr._stack.deleter) {
        _attr._stack.deleter(_attr._stack);
    }
    for (unsigned i = 1; i < _tls.size(); i++) {
        if (_app_runtime) {
            auto& offsets = _app_runtime->app.lib()->initial_tls_offsets();
            if (i < offsets.size() && offsets[i]) {
                continue;
            }
        }
        delete[] _tls[i];
    }
    free_tcb();
    free_syscall_stack();
    rcu_dispose(_detached_state.release());
#if CONF_fork
    fork_process_put(_fork_process);
    // Last: the last thread of a fork child's address space retires it.
    mmu::as_release(_current_as);
#endif
}

#if CONF_fork
void thread::set_address_space(mmu::address_space *as)
{
    mmu::as_hold(as);
    auto old = _current_as;
    _current_as = as;
    mmu::as_release(old);
    // A thread placed in an address space belongs to the process that
    // address space names, not to the exec'd program that created it.
    fork_process_put(_fork_process);
    _fork_process = nullptr;
}
#endif

void thread::start()
{
    assert(_detached_state->st == status::unstarted);

    if (!sched::s_current) {
        _detached_state->st.store(status::prestarted);
        return;
    }

    _detached_state->_cpu = _attr._pinned_cpu ? _attr._pinned_cpu : current()->tcpu();
    remote_thread_local_var(percpu_base) = _detached_state->_cpu->percpu_base;
    remote_thread_local_var(current_cpu) = _detached_state->_cpu;
    _detached_state->st.store(status::waiting);
    wake();
}

void thread::prepare_wait()
{
    // After setting the thread's status to "waiting", we must not preempt it,
    // as it is no longer in "running" state and therefore will not return.
#if CONF_lazy_stack_invariant
    assert(arch::irq_enabled());
    assert(sched::preemptable());
#endif
#if CONF_lazy_stack
    arch::ensure_next_stack_page();
#endif
    preempt_disable();
    assert(_detached_state->st.load() == status::running);
    _detached_state->st.store(status::waiting);
}

// This function is responsible for changing a thread's state from
// "terminating" to "terminated", while also waking a thread sleeping on
// join(), if any.
// This function cannot be called by the dying thread, because waking its
// joiner usually triggers deletion of the thread and its stack, and it
// must not be running at the same time.
// TODO: rename this function, perhaps to wake_joiner()?
void thread::destroy()
{
    // thread can't destroy() itself, because if it decides to wake joiner,
    // it will delete the stack it is currently running on.
    assert(thread::current() != this);

    assert(_detached_state->st.load(std::memory_order_relaxed) == status::terminating);
    // Solve a race between join() and the thread's completion. If join()
    // manages to set _joiner first, it will sleep and we need to wake it.
    // But if we set _joiner first, join() will never wait.
    sched::thread *joiner = nullptr;
    WITH_LOCK(rcu_read_lock_in_preempt_disabled) {
        auto ds = _detached_state.get();
        // Note we can't set status to "terminated" before the CAS on _joiner:
        // As soon as we set status to terminated, a concurrent join might
        // return and delete the thread, and _joiner will become invalid.
        if (_joiner.compare_exchange_strong(joiner, this)) {
            // In this case, the concurrent join() may have already noticed it
            // lost the race, returned, and the thread "this" may have been
            // deleted. But ds is still valid because of RCU lock.
            ds->st.store(status::terminated);
        } else {
            // The joiner won the race, and will wait. We need to wake it.
            joiner->wake_with_irq_or_preemption_disabled([&] { ds->st.store(status::terminated); });
        }
    }
}

// Must be called under rcu_read_lock
//
// allowed_initial_states_mask *must* contain status::waiting, and
// *may* contain status::sending_lock (for waitqueue wait morphing).
// it will transition from one of the allowed initial states to the
// waking state.
void thread::wake_impl(detached_state* st, unsigned allowed_initial_states_mask)
{
    // Defend against a null detached_state: a wait_record whose backing thread
    // is not resolvable in the waker's address space can yield a null st here.
    // Dereferencing it would fault, and on a preemption-disabled wake path that
    // fault aborts the instance (assert(preemptable()) in page_fault).  Skip
    // the wake.
    if (!st) {
        return;
    }
    status old_status = status::waiting;
    trace_sched_wake(st->t);
    while (!st->st.compare_exchange_weak(old_status, status::waking)) {
        if (!((1 << unsigned(old_status)) & allowed_initial_states_mask)) {
            return;
        }
    }
    auto tcpu = st->_cpu;
    WITH_LOCK(preempt_lock_in_rcu) {
        unsigned c = cpu::current()->id;
        // we can now use st->t here, since the thread cannot terminate while
        // it's waking, but not afterwards, when it may be running
#if CONF_lazy_stack_invariant
        assert(!sched::preemptable());
#endif
        irq_save_lock_type irq_lock;
        WITH_LOCK(irq_lock) {
            tcpu->incoming_wakeups[c].push_back(*st->t);
        }
        if (!tcpu->incoming_wakeups_mask.test_all_and_set(c)) {
            // FIXME: avoid if the cpu is alive and if the priority does not
            // FIXME: warrant an interruption
            if (tcpu != current()->tcpu()) {
                tcpu->send_wakeup_ipi();
            } else {
                need_reschedule = true;
            }
        }
    }
}

void thread::wake()
{
#if CONF_lazy_stack_invariant
    assert(arch::irq_enabled());
#endif
#if CONF_lazy_stack
    sched::ensure_next_stack_page_if_preemptable();
#endif
    WITH_LOCK(rcu_read_lock) {
        wake_impl(_detached_state.get());
    }
}

void thread::wake_with_irq_disabled()
{
#if CONF_lazy_stack_invariant
    assert(!arch::irq_enabled());
#endif
    WITH_LOCK(rcu_read_lock) {
        wake_impl(_detached_state.get());
    }
}

void thread::wake_lock(mutex* mtx, wait_record* wr)
{
    // must be called with mtx held
#if CONF_lazy_stack_invariant
    assert(sched::preemptable() && arch::irq_enabled());
#endif
#if CONF_lazy_stack
    arch::ensure_next_stack_page();
#endif
    WITH_LOCK(rcu_read_lock) {
        auto st = _detached_state.get();
        // We want to send_lock() to this thread, but we want to be sure we're the only
        // ones doing it, and that it doesn't wake up while we do
        auto expected = status::waiting;
        if (!st->st.compare_exchange_strong(expected, status::sending_lock, std::memory_order_relaxed)) {
            // make sure the thread can see wr->woken() == true.  We're still protected by
            // the mutex, so so need for extra protection
            wr->clear();
            // let the thread acquire the lock itself
            return;
        }
        // Send the lock to the thread, unless someone else already woke the us up,
        // and we're sleeping in mutex::lock().
        if (mtx->send_lock_unless_already_waiting(wr)) {
            st->lock_sent = true;
        } else {
            st->st.store(status::waiting, std::memory_order_relaxed);
            wr->clear();
        }
        // since we're in status::sending_lock, no one can wake us except mutex::unlock
    }
}

bool thread::unsafe_stop()
{
#if CONF_lazy_stack_invariant
    assert(sched::preemptable() && arch::irq_enabled());
#endif
#if CONF_lazy_stack
    arch::ensure_next_stack_page();
#endif
    WITH_LOCK(rcu_read_lock) {
        auto st = _detached_state.get();
        auto expected = status::waiting;
        return st->st.compare_exchange_strong(expected,
                status::terminated, std::memory_order_relaxed)
                || expected == status::terminated;
    }
}


void thread::main()
{
    _func();
}

void thread::wait()
{
    trace_sched_wait();
    cpu::schedule();
    trace_sched_wait_ret();
}

void thread::stop_wait()
{
    // Can only re-enable preemption of this thread after it is no longer
    // in "waiting" state (otherwise if preempted, it will not be scheduled
    // in again - this is why we disabled preemption in prepare_wait.
    status old_status = status::waiting;
    auto& st = _detached_state->st;
    if (st.compare_exchange_strong(old_status, status::running)) {
        preempt_enable();
        return;
    }
    preempt_enable();
    if (old_status == status::terminated) {
        // We raced with thread::unsafe_stop() and lost
        cpu::schedule();
    }
    while (st.load() == status::waking || st.load() == status::sending_lock) {
        cpu::schedule();
    }
    assert(st.load() == status::running);
}

// See https://www.kernel.org/doc/Documentation/robust-futexes.txt
#define FUTEX_OWNER_DIED       0x40000000
#define FUTEX_KEY_ADDR(x, o)    ((int *)((u8 *)(x) + (o)))

void thread::complete()
{
    run_exit_notifiers();
#if CONF_fork
    // If this thread was parked (its app-stack timers removed from the per-CPU
    // list and it is linked on some cpu::parked_threads), drop it from the
    // parked list now -- while it still runs on its own cpu in its own address
    // space.  Otherwise the reaper would later destroy it with a live
    // _parked_link, and the next rearm_park_timer() walk would dereference a
    // freed thread.  Erase from the OWNING cpu's list (t._parked_cpu), which
    // migration keeps in sync; it is this cpu in the common case.  Its timers
    // are all being torn down anyway, so no wakeup is lost.
    if (_parked_link.is_linked()) {
        auto *c = _parked_cpu;
        assert(c);
        c->parked_threads.erase(c->parked_threads.iterator_to(*this));
        _parked_cpu = nullptr;
        _timers_parked = false;
        c->rearm_park_timer();
    } else {
        _timers_parked = false;
    }
#endif

    //The logic below only applies when running statically
    //linked executables or dynamically linked ones launched by the
    //Linux dynamic linker. More specifically it gets triggered only
    //when set_tid_address and set_robust_list get called

    //See https://www.kernel.org/doc/Documentation/robust-futexes.txt for
    //details on this Linux specific logic
    if (_robust_list_head) {
        robust_list_head *h = _robust_list_head;
        robust_list *l;
        int *uaddr;

        if (h->list_op_pending) {
            uaddr = FUTEX_KEY_ADDR(h->list_op_pending, h->futex_offset);
            *uaddr |= FUTEX_OWNER_DIED;
            futex(uaddr, FUTEX_WAKE, 1, nullptr, nullptr, 0);
        }

        for (l = &h->list; (void*)l != (void*)h; l = l->next) {
            uaddr = FUTEX_KEY_ADDR(l, h->futex_offset);
            *uaddr |= FUTEX_OWNER_DIED;
            futex(uaddr, FUTEX_WAKE, 1, nullptr, nullptr, 0);
        }
    }

    //For more details about clear_id read CLONE_CHILD_CLEARTID section
    //of https://man7.org/linux/man-pages/man2/clone.2.html
    if (_clear_id) {
        *_clear_id = 0;
        futex(_clear_id, FUTEX_WAKE, 1, nullptr, nullptr, 0);
    }

    auto value = detach_state::attached;
    _detach_state.compare_exchange_strong(value, detach_state::attached_complete);
    if (value == detach_state::detached) {
        _s_reaper->add_zombie(this);
    }
    // If this thread gets preempted after changing status it will never be
    // scheduled again to set terminating_thread. So must disable preemption.
#if CONF_lazy_stack_invariant
    assert(arch::irq_enabled());
    assert(preemptable());
#endif
#if CONF_lazy_stack
    arch::ensure_next_stack_page();
#endif
    preempt_disable();
    _detached_state->st.store(status::terminating);
    // We want to run destroy() here, but can't because it cause the stack we're
    // running on to be deleted. Instead, set a _cpu field telling the next
    // thread running on this cpu to do the unref() for us.
    if (_detached_state->_cpu->terminating_thread) {
        assert(_detached_state->_cpu->terminating_thread != this);
        _detached_state->_cpu->terminating_thread->destroy();
    }
    _detached_state->_cpu->terminating_thread = this;
    // The thread is now in the "terminating" state, so on call to schedule()
    // it will never get to run again.
    while (true) {
        cpu::schedule();
    }
}

/*
 * Exit a thread.  Doesn't unwind any C++ ressources, and should
 * only be used to implement higher level threading abstractions.
 */
void thread::exit()
{
    thread* t = current();

    t->complete();
}

void timer_base::client::suspend_timers()
{
    if (_timers_need_reload) {
        return;
    }
    _timers_need_reload = true;
    cpu::current()->timers.suspend(_active_timers);
}

void timer_base::client::resume_timers()
{
    if (!_timers_need_reload) {
        return;
    }
    _timers_need_reload = false;
    cpu::current()->timers.resume(_active_timers);
}

#if CONF_fork
osv::clock::uptime::time_point timer_base::client::earliest_active_deadline() const
{
    auto best = osv::clock::uptime::time_point::max();
    for (auto& t : _active_timers) {
        if (t._time < best) {
            best = t._time;
        }
    }
    return best;
}

// --- Fork timer-park -------------------------------------------------------
//
// Called from the context switch (core/sched.cc) on every APP-thread switch-out
// / switch-in.  It only ever does real work once a fork has created a second
// address space (before that all app threads share AS0 and the per-CPU timer
// list is always walked in the one-and-only AS); the guards below make it a
// cheap no-op otherwise.  The invariant it maintains: the per-CPU timer list
// must only ever contain the currently-running app thread's app-stack timers
// (plus kernel/identity timers, valid in every AS), so an IRQ-context walk in
// any address space never dereferences a foreign-AS stack timer node.

void cpu::park_timers(thread& t)
{
    // Outgoing thread's AS is still loaded, so its on-stack _active_timers are
    // valid to walk.  Snapshot its earliest deadline, drop all its timers from
    // THIS cpu's per-CPU list (suspend_timers -- sets _timers_need_reload so a
    // concurrent migration suspend/resume of the same thread is a coherent
    // no-op), and park it so a foreign-AS timer IRQ never dereferences its
    // stack timer nodes.
    if (t._timers_parked || t.timers_suspended() || !t.has_active_timers()) {
        return;
    }
    t._parked_deadline = t.earliest_active_deadline();
    t.suspend_timers();
    // Never push_back a node that is already linked (would trip the intrusive
    // -list safe-link double-insert assert).  A migration may have left the
    // thread linked on ANOTHER cpu's list; the migration paths call
    // unlink_parked() to prevent that, but assert-guard here regardless.
    assert(!t._parked_link.is_linked());
    parked_threads.push_back(t);
    t._parked_cpu = this;
    t._timers_parked = true;
    rearm_park_timer();
}

void cpu::unpark_timers(thread& t)
{
    // Incoming thread's AS is loaded, so re-inserting its on-stack timers into
    // the per-CPU list is safe.
    if (!t._timers_parked) {
        return;
    }
    // If the thread is still linked on a parked list, it must be THIS cpu's:
    // a migration would have unlinked it from its source cpu (unlink_parked)
    // before it could run here.  Erase from the owning cpu's list.
    if (t._parked_link.is_linked()) {
        assert(t._parked_cpu);
        t._parked_cpu->parked_threads.erase(
            t._parked_cpu->parked_threads.iterator_to(t));
        cpu *owner = t._parked_cpu;
        t._parked_cpu = nullptr;
        owner->rearm_park_timer();
    }
    t._timers_parked = false;
    t.resume_timers();
}

// Migration helper: unlink a (migrating) parked thread from its owning cpu's
// parked list, WITHOUT resuming its timers.  Called on the source cpu (which is
// the owning cpu) by load_balance / thread::pin while migrating a parked thread
// to another cpu.  Its timers stay suspended (migration also calls
// suspend_timers, a no-op here) and _timers_parked stays set, so the AS-local
// resume still fires when the thread is next switched in on the target cpu.
// The migration path re-wakes the thread, so it does not need the parked list's
// deadline wakeup anymore.
void cpu::unlink_parked(thread& t)
{
    if (!t._parked_link.is_linked()) {
        return;
    }
    cpu *owner = t._parked_cpu;
    assert(owner);
    owner->parked_threads.erase(owner->parked_threads.iterator_to(t));
    t._parked_cpu = nullptr;
    owner->rearm_park_timer();
}

void cpu::rearm_park_timer()
{
    auto best = osv::clock::uptime::time_point::max();
    for (auto& t : parked_threads) {
        if (t._parked_deadline < best) {
            best = t._parked_deadline;
        }
    }
    if (best == osv::clock::uptime::time_point::max()) {
        park_wakeup_timer.cancel();
    } else {
        // Cancel first: park_wakeup_timer may already be armed (re-arm on every
        // park/unpark/fire).  set_with_irq_disabled unconditionally links the
        // timer, so double-arming a still-linked timer trips the intrusive-list
        // safe-link assert.  cancel() is a no-op when already free.
        park_wakeup_timer.cancel();
        park_wakeup_timer.set_with_irq_disabled(best);
    }
}

void cpu::park_timer_fired()
{
    // Fired from the timer IRQ.  We may be in ANY address space, so we must NOT
    // touch a parked thread's on-stack timer nodes.  Only wake the due threads
    // (that touches solely their identity thread objects).  A woken thread is
    // scheduled in via the normal path, and on switch-in unpark_timers() (in
    // ITS address space) re-inserts its now-expired real timer, which fires
    // there and completes the wait.  We leave the thread on the parked list
    // with _timers_parked set (unpark_timers removes it) but bump its parked
    // deadline to 'max' so we do not re-fire on it before it runs.
    auto now = osv::clock::uptime::now();
    for (auto& t : parked_threads) {
        if (t._parked_deadline <= now) {
            t._parked_deadline = osv::clock::uptime::time_point::max();
            t.wake_with_irq_disabled();
        }
    }
    rearm_park_timer();
}

void cpu::park_client::timer_fired()
{
    _cpu->park_timer_fired();
}
#endif

void thread::join()
{
    auto& st = _detached_state->st;
    if (st.load() == status::unstarted) {
        // To allow destruction of a thread object before start().
        return;
    }
    sched::thread *old_joiner = nullptr;
    if (!_joiner.compare_exchange_strong(old_joiner, current())) {
        // The thread is concurrently completing and took _joiner in destroy().
        // At this point we know that destroy() will no longer use 'this', so
        // it's fine to return and for our caller to delete the thread.
        return;
    }
    wait_until([&] { return st.load() == status::terminated; });
}

void thread::detach()
{
    _attr._detached = true;
    auto value = detach_state::attached;
    _detach_state.compare_exchange_strong(value, detach_state::detached);
    if (value == detach_state::attached_complete) {
        // Complete was called prior to our call to detach. If we
        // don't add ourselves to the reaper now, nobody will.
        _s_reaper->add_zombie(this);
    }
}

thread::stack_info thread::get_stack_info()
{
    return _attr._stack;
}

void thread::set_cleanup(std::function<void ()> cleanup)
{
    assert(_detached_state->st == status::unstarted);
    _cleanup = cleanup;
}

void thread::timer_fired()
{
    wake_with_irq_disabled();
}

unsigned int thread::id() const
{
    return _id;
}

void thread::set_name(std::string name)
{
    _attr.name(name);
}

std::string thread::name() const
{
    return _attr._name.data();
}

void* thread::setup_tls(ulong module, const void* tls_template,
        size_t init_size, size_t uninit_size)
{
#if CONF_fork
    // Dynamic TLS (dlopen module first-touch) must live on the identity kernel
    // heap, never the COW fork arena.  This runs in the touching thread's
    // context; for a fork child (an app thread in its COW address space) the
    // reallocated _tls vector backing and the per-module TLS block would route
    // to the arena, and the thread reaper -- running ~thread() in AS0 after
    // destroy_address_space() unmapped the child's arena window -- would
    // iterate _tls / free those pointers and page-fault at a COW-arena VA
    // (0x3080..).  thread::make() already forces the INITIAL _tls/_tcb onto the
    // identity heap for the same reason; mirror it here for the dynamic path.
    // The TLS block is per-thread private memory, so the identity heap is
    // correct and adds no cross-AS sharing (same as the static TLS).
    fork_arena::kernel_heap_scope kh;
#endif
    _tls.resize(std::max(module + 1, _tls.size()));
    _tls[module] = new char[init_size + uninit_size];
    update_dtv();
    auto p = _tls[module];
    memcpy(p, tls_template, init_size);
    memset(p + init_size, 0, uninit_size);
    return p;
}

void thread::sleep_impl(timer &t)
{
    wait_until([&] { return t.expired(); });
}

void thread_handle::wake()
{
#if CONF_lazy_stack_invariant
    assert(arch::irq_enabled());
    assert(sched::preemptable());
#endif
#if CONF_lazy_stack
    arch::ensure_next_stack_page();
#endif
    WITH_LOCK(rcu_read_lock) {
        thread::detached_state* ds = _t.read();
        if (ds) {
            thread::wake_impl(ds);
        }
    }
}

void thread_handle::wake_from_kernel_or_with_irq_disabled()
{
#if CONF_lazy_stack_invariant
    assert(!sched::thread::current()->is_app() || !arch::irq_enabled());
#endif
    WITH_LOCK(rcu_read_lock) {
        thread::detached_state* ds = _t.read();
        if (ds) {
            thread::wake_impl(ds);
        }
    }
}

timer_list::callback_dispatch::callback_dispatch()
{
    clock_event->set_callback(this);
}

void timer_list::fired()
{
    auto now = osv::clock::uptime::now();
 again:
#if CONF_fork
    // cpu::park_timer_fired() re-arms the park wakeup timer from the loop
    // below, and its next deadline may already have passed.  rearm() would
    // then program the clock event in the past, which calls fired() again
    // from inside this loop, one level per due parked thread, until the
    // interrupt stack overflows.  Keep rearm() from programming the clock
    // until the loop is done; the code after it programs it for whatever the
    // callbacks armed.
    _last = osv::clock::uptime::time_point::min();
#else
    _last = osv::clock::uptime::time_point::max();
#endif
    _list.expire(now);
    timer_base* timer;
    while ((timer = _list.pop_expired())) {
        assert(timer->_state == timer_base::state::armed);
        timer->expire();
    }
#if CONF_fork
    _last = osv::clock::uptime::time_point::max();
#endif
    if (!_list.empty()) {
        // We could have simply called rearm() here, but this would lead to
        // recursion if the next timer has already expired in the time that
        // passed above. Better iterate in that case, instead.
        now = osv::clock::uptime::now();
        auto t = _list.get_next_timeout();
        if (t <= now) {
            goto again;
        } else {
            _last = t;
            clock_event->set(t - now);
        }
    }
}

void timer_list::rearm()
{
    auto t = _list.get_next_timeout();
    if (t < _last) {
        _last = t;
        clock_event->set(t - osv::clock::uptime::now());
    }
}

// call with irq disabled
void timer_list::suspend(timer_base::client_list_t& timers)
{
    for (auto& t : timers) {
        assert(t._state == timer::state::armed);
        _list.remove(t);
    }
}

// call with irq disabled
void timer_list::resume(timer_base::client_list_t& timers)
{
    bool do_rearm = false;
    for (auto& t : timers) {
        assert(t._state == timer::state::armed);
        do_rearm |= _list.insert(t);
    }
    if (do_rearm) {
        rearm();
    }
}

void timer_list::callback_dispatch::fired()
{
    cpu::current()->timers.fired();
}

timer_list::callback_dispatch timer_list::_dispatch;

timer_base::timer_base(timer_base::client& t)
    : _t(t)
{
}

timer_base::~timer_base()
{
#if CONF_lazy_stack_invariant
    assert(arch::irq_enabled());
#endif
#if CONF_lazy_stack
    sched::ensure_next_stack_page_if_preemptable();
#endif
    cancel();
}

void timer_base::expire()
{
    trace_timer_fired(this);
    _state = state::expired;
    _t._active_timers.erase(_t._active_timers.iterator_to(*this));
    _t.timer_fired();
}

void timer_base::set_with_irq_disabled(osv::clock::uptime::time_point time)
{
#if CONF_lazy_stack_invariant
    assert(!arch::irq_enabled());
#endif
    trace_timer_set(this, time.time_since_epoch().count());
    _state = state::armed;
    _time = time;

    auto& timers = cpu::current()->timers;
    _t._active_timers.push_back(*this);
    if (timers._list.insert(*this)) {
        timers.rearm();
    }
};

void timer_base::set(osv::clock::uptime::time_point time)
{
    trace_timer_set(this, time.time_since_epoch().count());
#if CONF_lazy_stack_invariant
    assert(arch::irq_enabled());
    assert(sched::preemptable());
#endif
#if CONF_lazy_stack
    arch::ensure_next_stack_page();
#endif
    irq_save_lock_type irq_lock;
    WITH_LOCK(irq_lock) {
        _state = state::armed;
        _time = time;

        auto& timers = cpu::current()->timers;
        _t._active_timers.push_back(*this);
        if (timers._list.insert(*this)) {
            timers.rearm();
        }
    }
};

void timer_base::cancel()
{
    if (_state == state::free) {
        return;
    }
    trace_timer_cancel(this);
    irq_save_lock_type irq_lock;
    WITH_LOCK(irq_lock) {
        if (_state == state::armed) {
            _t._active_timers.erase(_t._active_timers.iterator_to(*this));
            cpu::current()->timers._list.remove(*this);
        }
        _state = state::free;
    }
    // even if we remove the first timer, allow it to expire rather than
    // reprogramming the timer
}

void timer_base::reset(osv::clock::uptime::time_point time)
{
    trace_timer_reset(this, time.time_since_epoch().count());

    auto& timers = cpu::current()->timers;

#if CONF_lazy_stack_invariant
    assert(!thread::current()->is_app() || !sched::preemptable());
#endif
    irq_save_lock_type irq_lock;
    WITH_LOCK(irq_lock) {
        if (_state == state::armed) {
            timers._list.remove(*this);
        } else {
            _t._active_timers.push_back(*this);
            _state = state::armed;
        }

        _time = time;

        if (timers._list.insert(*this)) {
            timers.rearm();
        }
    }
};

bool timer_base::expired() const
{
    return _state == state::expired;
}

bool operator<(const timer_base& t1, const timer_base& t2)
{
    if (t1._time < t2._time) {
        return true;
    } else if (t1._time == t2._time) {
        return &t1 < &t2;
    } else {
        return false;
    }
}

thread::reaper::reaper()
    : _mtx{}, _zombies{}
{
    // At least two, so one slow cleanup never stops reaping.
    unsigned n = std::max<size_t>(cpus.size(), 2);
    for (unsigned i = 0; i < n; i++) {
        auto *t = thread::make([=] { reap(); },
                               thread::attr().name(osv::sprintf("reaper%d", i)));
        t->start();
    }
}

void thread::reaper::reap()
{
    while (true) {
        thread *z;
        WITH_LOCK(_mtx) {
            while (_zombies.empty()) {
                _cond.wait(_mtx);
            }
            z = &_zombies.front();
            _zombies.pop_front();
        }
        // join() only waits for z to reach terminated; it needs no lock, and
        // z is on no list now, so no other reaper can see it.
        z->join();
        z->_cleanup();
    }
}

void thread::reaper::add_zombie(thread* z)
{
    assert(z->_attr._detached);
    WITH_LOCK(_mtx) {
        // Intrusive push -- no allocation, so this is safe from a
        // thread-termination context and coherent across address spaces even
        // when the terminating thread is a fork child running in its COW
        // address space (see _zombie_link in sched.hh).
        _zombies.push_back(*z);
        _cond.wake_one();
    }
}

thread::reaper *thread::_s_reaper;

void init_detached_threads_reaper()
{
    thread::_s_reaper = new thread::reaper;
}

void start_early_threads()
{
    // We're called from the idle thread, which must not sleep, hence this
    // strange try_lock() loop instead of just a lock().
    while (!thread_map_mutex.try_lock()) {
        cpu::schedule();
    }
    SCOPE_ADOPT_LOCK(thread_map_mutex);
    for (auto th : thread_map) {
        thread *t = th.second;
        if (t == sched::thread::current()) {
            continue;
        }
        t->remote_thread_local_var(s_current) = t;
        thread::status expected = thread::status::prestarted;
        if (t->_detached_state->st.compare_exchange_strong(expected,
                thread::status::unstarted, std::memory_order_relaxed)) {
            t->start();
        }
    }
}

void init(std::function<void ()> cont)
{
    thread::attr attr;
    attr.stack(4096*10).pin(smp_initial_find_current_cpu());
    attr.name("init");
    thread t{cont, attr, true};
    t.switch_to_first();
}

void init_tls(elf::tls_data tls_data)
{
    tls = tls_data;
}

size_t kernel_tls_size()
{
    return tls.size;
}

// For a description of the algorithms behind the thread_runtime::*
// implementation, please refer to:
// https://docs.google.com/document/d/1W7KCxOxP-1Fy5EyF2lbJGE2WuKmu5v0suYqoHas1jRM

void thread_runtime::export_runtime()
{
    if (_renormalize_count != -1) {
        _Rtt /= cpu::current()->c;;
        _renormalize_count = -1; // special signal to update_after_sleep()
    }
}

void thread_runtime::update_after_sleep()
{
    auto cpu_renormalize_count = cpu::current()->renormalize_count;
    if (_renormalize_count == cpu_renormalize_count) {
        return;
    }
    if (_renormalize_count == -1) {
        // export_runtime() was used to convert the CPU-local runtime to
        // a global value. We need to convert it back to a local value,
        // suitable for this CPU.
        _Rtt *= cpu::current()->c;
    } else if (_renormalize_count + 1 == cpu_renormalize_count) {
        _Rtt *= cinitial / cmax;
    } else if (_Rtt != inf) {
        // We need to divide by cmax^2 or even a higher power. We assume
        // this will bring Rtt to zero anyway, so no sense in doing an
        // accurate calculation
        _Rtt = 0;
    }
    _renormalize_count = cpu_renormalize_count;
}

void thread_runtime::ran_for(thread_runtime::duration time)
{
    assert (_priority > 0);
    assert (time >= 0);

    cpu *curcpu = cpu::current();

    // When a thread is created, it gets _Rtt = 0, so its _renormalize_count
    // is irrelevant, and couldn't be set correctly in the constructor.
    // So set it here.
    if (!_Rtt) {
        _renormalize_count = curcpu->renormalize_count;
    }

    const auto cold = curcpu->c;
    const auto cnew = cold * exp_tau(time);

    // During our boot process, unfortunately clock::time() jumps by the
    // amount of host uptime, which can be huge and cause the above
    // calculation to overflow. In that case, just ignore this time period.
    if (cnew == inf) {
        return;
    }
    curcpu->c = cnew;

    if (_priority == inf) {
        // The only reason we need this special case is when time is
        // tiny, resulting in cnew-cold==0, when we can end up with inf*0
        _Rtt = inf;
    } else {
        _Rtt += _priority * (cnew - cold);
    }

    assert (_renormalize_count != -1); // forgot to update_after_sleep?

    // As time goes by, the normalization constant c grows towards infinity.
    // To avoid an overflow, we need to renormalize if c becomes too big.
    // We only renormalize the runtime of the running or runnable threads.
    // Sleeping threads will be renormalized when they wake
    // (see update_after_sleep()), depending on the number of renormalization
    // steps they have missed (this is why we need to keep a counter).
    if (cnew < cmax) {
        return;
    }
    if (++curcpu->renormalize_count < 0) {
        // Don't use negative values (We use -1 to mark export_runtime())
        curcpu->renormalize_count = 0;
    }
    _Rtt *= cinitial / cmax;
    _renormalize_count = curcpu->renormalize_count;
    for (auto &t : curcpu->runqueue) {
        if (t._runtime._renormalize_count >= 0) {
            t._runtime._Rtt *= cinitial / cmax;
            t._runtime._renormalize_count++;
        }
    }
    curcpu->c *= cinitial / cmax;
}

const auto hysteresis_mul_exp_tau = exp_tau(thyst);
const auto hysteresis_div_exp_tau = exp_tau(-thyst);
const auto penalty_exp_tau = exp_tau(context_switch_penalty);

void thread_runtime::hysteresis_run_start()
{
    // Optimized version of ran_for(-thyst);
    if (!_Rtt) {
        _renormalize_count = cpu::current()->renormalize_count;
    }
    const auto cold = cpu::current()->c;
    const auto cnew = cold * hysteresis_div_exp_tau;
    cpu::current()->c = cnew;
    if (_priority == inf) {
        // TODO: the only reason we need this case is so that time<0
        // will bring us to +inf, not -inf. Think if there's a cleaner
        // alternative to doing this if.
        _Rtt = inf;
    } else {
        _Rtt += _priority * (cnew - cold);
    }
}

void thread_runtime::hysteresis_run_stop()
{
    // Optimized version of ran_for(thyst);
    if (!_Rtt) {
        _renormalize_count = cpu::current()->renormalize_count;
    }
    const auto cold = cpu::current()->c;
    const auto cnew = cold * hysteresis_mul_exp_tau;
    cpu::current()->c = cnew;
    _Rtt += _priority * (cnew - cold);
}

void thread_runtime::add_context_switch_penalty()
{
    // Does the same as: ran_for(context_switch_penalty);
    const auto cold = cpu::current()->c;
    const auto cnew = cold * penalty_exp_tau;
    cpu::current()->c = cnew;
    _Rtt += _priority * (cnew - cold);

}

thread_runtime::duration
thread_runtime::time_until(runtime_t target_local_runtime) const
{
    if (_priority == inf) {
        return thread_runtime::duration(-1);
    }
    if (target_local_runtime == inf) {
        return thread_runtime::duration(-1);
    }
    auto ret = taulog(runtime_t(1) +
            (target_local_runtime - _Rtt) / _priority / cpu::current()->c);
    if (ret > thread_runtime::duration::max().count())
        return thread_runtime::duration(-1);
    return thread_runtime::duration((thread_runtime::duration::rep) ret);
}

void with_all_threads(std::function<void(thread &)> f) {
    WITH_LOCK(thread_map_mutex) {
        for (auto th : thread_map) {
            f(*th.second);
        }
    }
}

void with_thread_by_id(unsigned id, std::function<void(thread *)> f) {
    WITH_LOCK(thread_map_mutex) {
        f(thread::find_by_id(id));
    }
}


}

irq_lock_type irq_lock;
