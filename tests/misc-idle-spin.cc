/*
 * Copyright (C) 2026 Greg Burd
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

// Measure how long an idle CPU polls for work before it halts, which the
// --idle-spin-max boot option caps.  scripts/tests/test_idle_spin_max.py boots
// this probe with several values of the option and checks the result.
//
// A kernel thread pinned to CPU 1 blocks over and over, and the main thread,
// pinned to CPU 0, watches CPU 1's idle_poll flag, which is set while its idle
// thread polls.  Before each measurement the main thread wakes the kernel
// thread while CPU 1 polls: a wake caught that way sets the CPU's idle-spin
// window to the cap.  The thread blocks again, and the main thread times the
// next stretch of polling, which ends in a halt.  A stretch that ends because
// something else woke a thread on CPU 1 is not counted.  The probe prints the
// median of the counted stretches.

#include <osv/sched.hh>
#include <osv/clock.hh>
#include <osv/elf.hh>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <vector>

using namespace std::chrono;
using uptime = osv::clock::uptime;

// The kernel thread's wait_until() must not sleep in a lazy symbol
// resolution or a page fault.
OSV_ELF_MLOCK_OBJECT();

// Wait until pred() holds, or until the timeout passes.  Returns pred().
template <typename Pred>
static bool spin_until(Pred pred, nanoseconds timeout)
{
    auto end = uptime::now() + timeout;
    while (!pred()) {
        if (uptime::now() >= end) {
            return pred();
        }
    }
    return true;
}

int main()
{
    if (sched::cpus.size() < 2) {
        printf("SKIP: needs at least 2 CPUs\n");
        return 0;
    }
    sched::thread::pin(sched::cpus[0]);
    sched::cpu* c = sched::cpus[1];

    // The kernel thread on CPU 1 counts its blocks and runs once per wake.
    std::atomic<unsigned> blocks{0};
    std::atomic<bool> go{false}, quit{false};
    std::unique_ptr<sched::thread> t(sched::thread::make([&] {
        for (;;) {
            blocks.fetch_add(1);
            sched::thread::wait_until([&] { return go.load(); });
            go.store(false);
            if (quit.load()) {
                return;
            }
        }
    }, sched::thread::attr().pin(c).name("idle-spin-probe")));
    t->start();

    auto polling = [&] { return c->idle_poll.load(std::memory_order_relaxed); };
    // Wake the thread and wait until it is about to block again.
    auto run_once = [&] {
        unsigned n = blocks.load();
        go.store(true);
        t->wake();
        return spin_until([&] { return blocks.load() != n; }, milliseconds(100));
    };

    std::vector<double> stretches;
    constexpr int warmup = 3, wanted = 15, max_cycles = 200;
    int cycles = 0;
    for (; cycles < max_cycles && (int)stretches.size() < wanted; cycles++) {
        // CPU 1 is halted: wake the thread with an IPI.  When it blocks, CPU 1
        // polls, and a wake catches it polling.  Do that twice: the first
        // caught wake sets the window to the cap, so the second catch cannot
        // miss, even if the window had shrunk to the floor.  With a cap too
        // small to see CPU 1 poll, there is no window to set.
        if (!run_once()) {
            break;
        }
        bool stuck = false;
        for (int k = 0; k < 2 && !stuck; k++) {
            stuck = spin_until(polling, milliseconds(10)) && !run_once();
        }
        if (stuck) {
            break;
        }
        // Time the next stretch of polling.  If it was too short to see,
        // count it as 0 once CPU 1 has halted.
        auto t0 = uptime::now();
        bool seen = spin_until(polling, milliseconds(10));
        if (seen) {
            t0 = uptime::now();
            if (!spin_until([&] { return !polling(); }, milliseconds(10))) {
                continue;
            }
        }
        auto t1 = uptime::now();
        // A CPU that halted keeps running its idle thread; one that switched
        // to a thread soon after stopped polling for another reason.
        bool halted = !spin_until([&] {
            return !c->running_idle_thread.load(std::memory_order_relaxed);
        }, microseconds(50));
        if (halted && cycles >= warmup) {
            stretches.push_back(seen ? duration<double, std::micro>(t1 - t0).count() : 0);
        }
    }

    quit.store(true);
    run_once();
    t->join();

    if ((int)stretches.size() < wanted) {
        printf("idle-spin probe: only %zu stretches in %d cycles\n", stretches.size(), cycles);
        return 1;
    }
    std::sort(stretches.begin(), stretches.end());
    printf("idle-spin median_us=%.1f min_us=%.1f max_us=%.1f counted=%zu cycles=%d\n",
           stretches[stretches.size() / 2], stretches.front(), stretches.back(),
           stretches.size(), cycles);
    return 0;
}
