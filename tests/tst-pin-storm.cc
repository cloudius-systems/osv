/*
 * Copyright (C) 2026 Greg Burd
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

// Threads that pin themselves to one CPU after another, while other threads
// keep every CPU's run queue busy.  sched::thread::pin() on the running
// thread migrates it through the scheduler of the CPU it leaves; that path
// must not touch the destination CPU's timers or scheduler state.  A failure
// shows up as a crash in the timer code or as a hang, so the test checks that
// every pin lands on the CPU asked for and that it finishes.
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>
#include <pthread.h>
#include <sched.h>
#include <unistd.h>

static std::atomic<bool> stop{false};
static std::atomic<int> failures{0};

static void spinner()
{
    // Run, then yield, so every CPU always has a queued thread and its
    // scheduler arms the preemption timer on every switch.
    while (!stop.load(std::memory_order_relaxed)) {
        for (volatile int i = 0; i < 1000; i++) {
        }
        sched_yield();
    }
}

static void pinner(int id, int ncpu, int rounds)
{
    for (int r = 0; r < rounds; r++) {
        int cpu = (id + r) % ncpu;
        cpu_set_t set;
        CPU_ZERO(&set);
        CPU_SET(cpu, &set);
        if (pthread_setaffinity_np(pthread_self(), sizeof(set), &set) != 0 ||
            sched_getcpu() != cpu) {
            fprintf(stderr, "pin-storm: thread %d is on CPU %d, not %d\n", id, sched_getcpu(), cpu);
            failures++;
            return;
        }
        usleep(r % 3);
    }
}

int main(int argc, char **argv)
{
    int ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    int rounds = argc > 1 ? atoi(argv[1]) : 2000;
    if (ncpu < 2) {
        printf("SKIP: tst-pin-storm needs at least 2 CPUs\n");
        return 0;
    }
    std::vector<std::thread> spinners, pinners;
    for (int i = 0; i < 2 * ncpu; i++) {
        spinners.emplace_back(spinner);
    }
    for (int i = 0; i < 2 * ncpu; i++) {
        pinners.emplace_back(pinner, i, ncpu, rounds);
    }
    for (auto& t : pinners) {
        t.join();
    }
    stop.store(true);
    for (auto& t : spinners) {
        t.join();
    }
    if (failures.load()) {
        printf("FAIL: %d threads ended on the wrong CPU\n", failures.load());
        return 1;
    }
    printf("PASS: %d threads x %d pins on %d CPUs\n", 2 * ncpu, rounds, ncpu);
    return 0;
}
