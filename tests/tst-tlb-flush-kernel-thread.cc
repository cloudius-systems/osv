/*
 * Copyright (C) 2026 Nadav Har'El
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

// Checks that after an application thread unmaps a page, a kernel thread
// running on another CPU no longer sees the page through its TLB.
//
// flush_tlb_all() used to skip CPUs running a kernel thread when called
// from an application thread, letting them flush only at their next context
// switch, on the assumption that kernel threads do not access application
// memory. They do: netisr, for example, wakes threads through wait records
// on their mmap()ed stacks. Here a kernel thread spins on one CPU, without
// context switches, and reads a page mapped by an application thread on
// another CPU. The application thread replaces the page - munmap(), then
// mmap() of a new page at the same address - and the kernel thread must
// read the new page's content, not the old page's.
//
// Before mapping the new page, the application thread maps a "decoy" page
// elsewhere: the page allocator would otherwise likely give the new mapping
// the page that munmap() just freed, and a stale translation would then
// happen to point to the right page.

#include <osv/sched.hh>

#include <sys/mman.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <thread>

static constexpr long page = 4096;

static long* map_page(void* addr, long value)
{
    int flags = MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE | (addr ? MAP_FIXED : 0);
    void* p = mmap(addr, page, PROT_READ | PROT_WRITE, flags, -1, 0);
    if (p == MAP_FAILED) {
        perror("mmap");
        abort();
    }
    *static_cast<long*>(p) = value;
    return static_cast<long*>(p);
}

int main()
{
    if (sched::cpus.size() < 2) {
        printf("SKIP: needs at least 2 CPUs\n");
        return 0;
    }

    enum { idle, read, quit };
    std::atomic<int> command{idle};
    std::atomic<long*> addr{nullptr};
    std::atomic<long> result{0};

    // The kernel thread: busy-waits on CPU 1, so it never context-switches,
    // and reads the page whenever asked to.
    std::unique_ptr<sched::thread> reader(sched::thread::make([&] {
        for (;;) {
            int c = command.load(std::memory_order_acquire);
            if (c == read) {
                result.store(*static_cast<volatile long*>(addr.load()), std::memory_order_relaxed);
                command.store(idle, std::memory_order_release);
            } else if (c == quit) {
                return;
            }
        }
    }, sched::thread::attr().pin(sched::cpus[1]).name("tlb-reader")));
    reader->start();

    auto read_page = [&] {
        command.store(read, std::memory_order_release);
        while (command.load(std::memory_order_acquire) != idle) {
        }
        return result.load(std::memory_order_relaxed);
    };

    constexpr int iterations = 1000;
    constexpr long decoy_value = 0xdec0;
    int stale = 0, decoy = 0;
    // The unmapping thread must be an application thread on another CPU
    // than the reader's: a std::thread is an application thread.
    std::thread app([&] {
        sched::thread::pin(sched::cpus[0]);
        if (!sched::thread::current()->is_app()) {
            printf("FAIL: the unmapping thread is not an application thread\n");
            abort();
        }
        // Two adjacent pages: p, which the reader reads, and d, for the
        // decoy. Both are always mapped with MAP_FIXED, so the decoy can't
        // take p's address.
        void* area = mmap(nullptr, 2 * page, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (area == MAP_FAILED) {
            perror("mmap");
            abort();
        }
        long* p = static_cast<long*>(area);
        long* d = p + page / sizeof(long);
        addr.store(p, std::memory_order_relaxed);
        for (int i = 1; i <= iterations; i++) {
            map_page(p, i);
            // The reader must see the new page (the previous iteration
            // replaced it too), and this fills its TLB.
            if (read_page() != i) {
                stale++;
            }
            munmap(p, page);
            map_page(d, decoy_value);
            map_page(p, -i);
            long v = read_page();
            if (v != -i) {
                stale++;
                decoy += v == decoy_value;
            }
            munmap(d, page);
            munmap(p, page);
        }
    });
    app.join();
    command.store(quit, std::memory_order_release);
    reader->join();

    printf("%d iterations, %d stale reads (%d of them read the decoy page)\n",
           iterations, stale, decoy);
    printf("%s: kernel thread sees a page replaced by munmap() and mmap()\n",
           stale ? "FAIL" : "PASS");
    printf("SUMMARY: 1 tests, %d failures\n", stale ? 1 : 0);
    return stale ? 1 : 0;
}
