/*
 * Copyright (C) 2026 Greg Burd
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

// The load balancers of many busy CPUs must not pile threads onto one idle
// CPU.  Each balancer pass may move several threads, and a destination's
// load() does not count the threads other CPUs just sent it until it takes
// them in, so balancers that see the same idle CPU in the same window can
// each send it a share of their own threads.
//
// On a guest with at least 10 CPUs (scripts/tests/test_sched_overshoot.py
// boots one; with fewer, too few balancers send at once for a pile-up to
// show), the last CPU is left idle and every other CPU gets `per_cpu`
// spinning kernel threads.  Each starts pinned to its CPU, unpins itself and
// blocks; the main thread then wakes them all at once, so they all become
// runnable, and migratable, on their own CPUs within microseconds.  For 1 s
// the main thread counts the threads on each CPU every 100 us, from CPU 0 at
// real-time priority, sleeping in between.  It counts by tcpu(), which
// includes the running thread and threads sent to a CPU but not taken in
// yet.  A repetition piles up if some CPU ever holds more than half again the
// mean number of threads, plus one (more than 15 on 10 CPUs).  The test fails
// if more than a quarter of the repetitions pile up.
//
// Usage: tst-sched-overshoot.so [reps=20] [per_cpu=10]

#include <osv/sched.hh>
#include <osv/clock.hh>
#include <osv/elf.hh>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <vector>

using namespace std::chrono;
using uptime = osv::clock::uptime;

// The workers must not block in a page fault or a lazy symbol lookup while
// the scenario is set up or running.
OSV_ELF_MLOCK_OBJECT();

struct worker {
    std::unique_ptr<sched::thread> t;
    std::atomic<bool> parked{false};
};

static std::atomic<bool> go;
static std::atomic<bool> stop;

static void worker_body(worker* w)
{
    sched::thread::current()->unpin();
    w->parked.store(true);
    sched::thread::wait_until([] { return go.load(); });
    while (!stop.load(std::memory_order_relaxed)) {
    }
}

// Start the workers parked on CPUs 0..busy-1, per_cpu on each.  Returns
// false if one of them was moved off its CPU before the wake.
static bool setup(std::vector<worker>& ws, unsigned per_cpu)
{
    go.store(false);
    stop.store(false);
    for (unsigned i = 0; i < ws.size(); i++) {
        auto* w = &ws[i];
        w->parked.store(false);
        w->t.reset(sched::thread::make([w] { worker_body(w); },
                sched::thread::attr().pin(sched::cpus[i / per_cpu]).name("overshoot")));
        w->t->start();
    }
    for (auto& w : ws) {
        while (!w.parked.load()) {
            sched::thread::sleep(microseconds(100));
        }
    }
    for (unsigned i = 0; i < ws.size(); i++) {
        if (ws[i].t->tcpu() != sched::cpus[i / per_cpu]) {
            return false;
        }
    }
    return true;
}

static void teardown(std::vector<worker>& ws)
{
    stop.store(true);
    go.store(true);
    for (auto& w : ws) {
        w.t->wake();
    }
    for (auto& w : ws) {
        w.t->join();
        w.t.reset();
    }
}

// Wake the workers and return the most of them seen on one CPU in 1 s.
static unsigned run_rep(std::vector<worker>& ws)
{
    unsigned ncpus = sched::cpus.size();
    std::vector<unsigned> count(ncpus);
    unsigned most = 0;
    auto t0 = uptime::now();
    go.store(true);
    for (auto& w : ws) {
        w.t->wake();
    }
    sched::timer tmr(*sched::thread::current());
    for (auto next = t0; next < t0 + 1s; next += 100us) {
        tmr.set(next);
        sched::thread::wait_until([&] { return tmr.expired(); });
        std::fill(count.begin(), count.end(), 0);
        for (auto& w : ws) {
            count[w.t->tcpu()->id]++;
        }
        most = std::max(most, *std::max_element(count.begin(), count.end()));
    }
    return most;
}

int main(int argc, char** argv)
{
    unsigned reps = argc > 1 ? atoi(argv[1]) : 20;
    unsigned per_cpu = argc > 2 ? atoi(argv[2]) : 10;
    unsigned ncpus = sched::cpus.size();
    if (ncpus < 10) {
        printf("SKIP: needs at least 10 CPUs\n");
        return 0;
    }
    unsigned busy = ncpus - 1;
    unsigned nthreads = busy * per_cpu;
    // Half again the mean, rounded up, plus one.
    unsigned mean = (nthreads + ncpus - 1) / ncpus;
    unsigned limit = mean + (mean + 1) / 2 + 1;
    sched::thread::pin(sched::cpus[0]);
    std::vector<worker> ws(nthreads);
    unsigned done = 0, redo = 0, piled = 0, most = 0;
    while (done < reps) {
        if (!setup(ws, per_cpu)) {
            teardown(ws);
            if (++redo > 3 * reps) {
                printf("FAIL: workers kept leaving their CPUs before the start\n");
                return 1;
            }
            continue;
        }
        sched::thread::current()->set_realtime_priority(1);
        unsigned m = run_rep(ws);
        sched::thread::current()->set_realtime_priority(0);
        teardown(ws);
        printf("rep %u: at most %u threads on one CPU\n", done, m);
        piled += m > limit;
        most = std::max(most, m);
        done++;
    }
    bool ok = piled * 4 <= reps;
    printf("%s: %u threads on %u of %u CPUs, %u of %u repetitions put more than %u on one CPU "
           "(at most %u)\n", ok ? "PASS" : "FAIL", nthreads, busy, ncpus, piled, reps, limit, most);
    return ok ? 0 : 1;
}
