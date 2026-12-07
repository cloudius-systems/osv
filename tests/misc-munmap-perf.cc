/*
 * Copyright (C) 2026 Nadav Har'El
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

// Measures the latency of munmap() of one populated page. Unmapping a
// mapped page needs a TLB flush on the other CPUs, and munmap() returns
// only after they all confirmed it, so this mostly measures the cost of
// that cross-CPU flush - in particular of waking idle CPUs for it.
//
// Usage: misc-munmap-perf.so [iterations] [busy threads] [app|kernel]
//
// Busy threads spin in a loop, each pinned to a different CPU other than
// the measuring thread's, so that the flush finds those CPUs running a
// thread instead of being idle: an application thread (the default) or a
// kernel thread. OSv may treat the two differently - see flush_tlb_all().

#include <osv/sched.hh>

#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <thread>
#include <vector>

using clk = std::chrono::steady_clock;

static double one_munmap_ns()
{
    void* p = mmap(nullptr, 4096, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE, -1, 0);
    if (p == MAP_FAILED) {
        perror("mmap");
        exit(1);
    }
    auto start = clk::now();
    munmap(p, 4096);
    auto end = clk::now();
    return std::chrono::duration<double, std::nano>(end - start).count();
}

int main(int argc, char** argv)
{
    int iterations = argc > 1 ? atoi(argv[1]) : 20000;
    int nbusy = argc > 2 ? atoi(argv[2]) : 0;
    bool kernel = argc > 3 && !strcmp(argv[3], "kernel");
    if (nbusy >= (int)sched::cpus.size()) {
        fprintf(stderr, "at most %d busy threads\n", (int)sched::cpus.size() - 1);
        return 1;
    }

    sched::thread::pin(sched::cpus[0]);
    std::atomic<bool> stop{false};
    auto spin = [&stop] {
        while (!stop.load(std::memory_order_relaxed)) {
        }
    };
    std::vector<std::thread> app_busy;
    std::vector<std::unique_ptr<sched::thread>> kernel_busy;
    for (int i = 0; i < nbusy; i++) {
        sched::cpu* cpu = sched::cpus[i + 1];
        if (kernel) {
            kernel_busy.emplace_back(sched::thread::make(spin,
                    sched::thread::attr().pin(cpu).name("busy")));
            kernel_busy.back()->start();
        } else {
            app_busy.emplace_back([&spin, cpu] {
                sched::thread::pin(cpu);
                spin();
            });
        }
    }

    printf("munmap() of a populated page, %ld CPUs, %d busy %s threads, %d iterations per round\n",
           sysconf(_SC_NPROCESSORS_ONLN), nbusy, kernel ? "kernel" : "application", iterations);
    printf("round  median(us)  p90(us)  p99(us)  max(us)  mean(us)\n");
    for (int i = 0; i < 1000; i++) {
        one_munmap_ns();
    }
    std::vector<double> ns(iterations);
    for (int round = 1; round <= 5; round++) {
        double sum = 0;
        for (auto& x : ns) {
            x = one_munmap_ns();
            sum += x;
        }
        std::sort(ns.begin(), ns.end());
        auto pct = [&](double q) { return ns[std::min(ns.size() - 1, size_t(q * ns.size()))] / 1000; };
        printf("%5d  %10.2f  %7.2f  %7.2f  %7.1f  %8.2f\n", round,
               pct(0.5), pct(0.9), pct(0.99), ns.back() / 1000, sum / ns.size() / 1000);
    }

    stop = true;
    for (auto& t : app_busy) {
        t.join();
    }
    for (auto& t : kernel_busy) {
        t->join();
    }
    return 0;
}
