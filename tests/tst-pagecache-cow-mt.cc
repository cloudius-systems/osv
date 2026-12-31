/*
 * Copyright (C) 2026 Greg Burd
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

// The first write to a file page that is mapped read-only from the page cache
// moves the mapping to another frame: a private copy for a MAP_PRIVATE
// mapping, the write cache's page for a MAP_SHARED one.  Every CPU that read
// the page before the write must read the new frame afterwards.
//
// One thread per CPU (up to 8), pinned, walks a fresh mapping one page per
// round:
//   1. every thread reads the page, so its CPU holds a translation of the
//      page-cache frame;
//   2. one thread writes a token: the copy-on-write fault.  The others either
//      wait, or keep reading the page until the write has returned;
//   3. every thread, the writer too, reads the token back: an old value is
//      a stale read;
//   4. every thread writes its own slot of the page, and reads all the slots
//      back: a missing value is a lost write.
// A private mapping's first frame comes from the read cache (the file was
// written with write()), or from the write cache (a MAP_SHARED mapping wrote
// the page first), or is the page cache's page of zeroes (a hole in the file);
// a shared mapping's comes from the read cache.  In one case the threads read
// a read-only shared mapping and write through a second shared mapping of the
// same pages, so the write fault moves a page that another mapping maps.  A
// file system that does not serve mmap() from the page cache has no such
// frames, and the test is skipped there.
//
// With an argument, the test maps that existing file instead of creating one
// (for a read-only root), and runs the read-cache cases only.

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>

// No more than 8 threads.  On the BSD ZFS port, each thread that loses the
// race to map a page that several threads read at once leaves an entry in the
// page cache's map of ARC buffers, and with more threads that map can outgrow
// what a page fault is able to allocate.
static const int max_threads = 8;
static const size_t page_size = 4096;
static const size_t max_pages = 1024;   // rounds per private mapping
static const size_t shared_pages = 64;  // rounds per shared mapping
static const int nmappings = 8;         // fresh mappings per case
// The file: the pages the private cases map, then one run of pages for each
// mapping of the three shared cases (a page moves to the write cache once),
// then a page for uses_page_cache().
static const size_t shared_start = max_pages;
static const size_t probe_page = shared_start + 3 * nmappings * shared_pages;

static int g_nthreads;
static size_t g_npages;                 // pages of the mapping under test
static char *g_pages;                   // the mapping under test
static char *g_wpages;                  // the mapping the threads write through
static uint64_t g_old[max_pages];       // each page's first word before the write
static uint64_t g_token;
static bool g_reading;                  // the other threads read during the write

static std::atomic<unsigned> g_arrived, g_generation;
static std::atomic<size_t> g_written;   // round + 1 once that round's write returned
static std::atomic<size_t> g_stale_round;
static std::atomic<long> g_rounds, g_first, g_stale, g_own, g_lost;

static void barrier()
{
    unsigned gen = g_generation.load(std::memory_order_acquire);
    if (g_arrived.fetch_add(1, std::memory_order_acq_rel) + 1 == unsigned(g_nthreads)) {
        g_arrived.store(0, std::memory_order_relaxed);
        g_generation.fetch_add(1, std::memory_order_acq_rel);
        return;
    }
    while (g_generation.load(std::memory_order_acquire) == gen) {
    }
}

static void report(std::atomic<long> &count, int me, size_t r, const char *what,
                   uint64_t got, uint64_t want)
{
    if (count.fetch_add(1) < 3) {
        printf("thread %d round %zu: %s reads %#llx, want %#llx\n", me, r, what,
               (unsigned long long)got, (unsigned long long)want);
    }
}

static void *worker(void *arg)
{
    int me = (int)(long)arg;
    cpu_set_t cs;
    CPU_ZERO(&cs);
    CPU_SET(me, &cs);
    if (sched_setaffinity(0, sizeof(cs), &cs)) {
        printf("FAIL: sched_setaffinity errno=%d\n", errno);
        exit(1);
    }
    barrier();
    for (size_t r = 0; r < g_npages; r++) {
        volatile uint64_t *p = reinterpret_cast<volatile uint64_t *>(g_pages + r * page_size);
        volatile uint64_t *w = reinterpret_cast<volatile uint64_t *>(g_wpages + r * page_size);
        uint64_t token = g_token | (r << 8);
        int writer = int(r % g_nthreads);
        uint64_t v = p[0];
        if (v != g_old[r]) {
            report(g_first, me, r, "the first read", v, g_old[r]);
        }
        barrier();
        if (me == writer) {
            w[0] = token;
            g_written.store(r + 1, std::memory_order_release);
        } else if (g_reading) {
            while (g_written.load(std::memory_order_acquire) != r + 1) {
                v = p[0];
            }
        }
        barrier();
        v = p[0];
        if (v != token) {
            g_stale_round.store(r + 1, std::memory_order_release);
            report(g_stale, me, r, "after the write", v, token);
            if (me == writer) {
                g_own.fetch_add(1);
            }
        }
        barrier();
        // A CPU left with a stale read-only translation faults on a write
        // until that entry leaves its TLB, so a round with a stale read
        // stops here.
        bool slots = g_stale_round.load(std::memory_order_acquire) != r + 1;
        if (slots) {
            w[8 * (me + 1)] = token | me;
        }
        barrier();
        for (int t = 0; slots && t < g_nthreads; t++) {
            v = p[8 * (t + 1)];
            if (v != (token | t)) {
                report(g_lost, me, r, "a slot", v, token | t);
            }
        }
        if (me == 0) {
            g_rounds.fetch_add(1, std::memory_order_relaxed);
        }
        barrier();
    }
    return nullptr;
}

// Runs the rounds over one fresh mapping of @npages of the file, whose first
// words are in g_old[].  With @second the threads read a read-only mapping
// and write through a second one.
static void run_mapping(int fd, int flags, size_t first_page, size_t npages, int id, int m,
                        bool second = false)
{
    g_npages = npages;
    g_token = 0x7000000000000000ull | (uint64_t(id) << 48) | (uint64_t(m) << 32);
    g_pages = static_cast<char *>(mmap(nullptr, npages * page_size,
                                       second ? PROT_READ : PROT_READ | PROT_WRITE,
                                       flags, fd, first_page * page_size));
    g_wpages = !second ? g_pages :
               static_cast<char *>(mmap(nullptr, npages * page_size, PROT_READ | PROT_WRITE,
                                        flags, fd, first_page * page_size));
    if (g_pages == MAP_FAILED || g_wpages == MAP_FAILED) {
        printf("FAIL: mmap errno=%d\n", errno);
        exit(1);
    }
    g_written.store(0);
    g_stale_round.store(0);
    pthread_t t[max_threads];
    for (int i = 1; i < g_nthreads; i++) {
        if (pthread_create(&t[i], nullptr, worker, (void *)(long)i)) {
            printf("FAIL: pthread_create errno=%d\n", errno);
            exit(1);
        }
    }
    worker(nullptr);
    for (int i = 1; i < g_nthreads; i++) {
        pthread_join(t[i], nullptr);
    }
    if (second) {
        munmap(g_wpages, g_npages * page_size);
    }
    munmap(g_pages, g_npages * page_size);
}

// Reports a case whose nmappings mappings ran @reps times over.
static int finish_case(const char *name, int reps = 1)
{
    long rounds = g_rounds.exchange(0), first = g_first.exchange(0);
    long stale = g_stale.exchange(0), own = g_own.exchange(0), lost = g_lost.exchange(0);
    bool ok = rounds == long(reps) * nmappings * long(g_npages) && !first && !stale && !lost;
    printf("%s: %s: %ld rounds, %ld stale reads (%ld by the writer), %ld lost writes, "
           "%ld bad first reads\n", ok ? "PASS" : "FAIL", name, rounds, stale, own, lost, first);
    return ok ? 0 : 1;
}

// Whether the file's mmap() uses the page cache: only then does a private
// mapping see at once what a shared mapping of the same page wrote.
static bool uses_page_cache(int fd, off_t offset)
{
    uint64_t *s = static_cast<uint64_t *>(mmap(nullptr, page_size, PROT_READ | PROT_WRITE,
                                               MAP_SHARED, fd, offset));
    uint64_t *p = static_cast<uint64_t *>(mmap(nullptr, page_size, PROT_READ,
                                               MAP_PRIVATE, fd, offset));
    if (s == MAP_FAILED || p == MAP_FAILED) {
        printf("FAIL: mmap probe errno=%d\n", errno);
        exit(1);
    }
    *s = 0x1234567812345678ull;
    bool cached = *p == *s;
    munmap(p, page_size);
    munmap(s, page_size);
    return cached;
}

static void read_old(int fd, size_t first_page, size_t npages)
{
    for (size_t r = 0; r < npages; r++) {
        if (pread(fd, &g_old[r], sizeof(g_old[r]), (first_page + r) * page_size) !=
            sizeof(g_old[r])) {
            printf("FAIL: pread errno=%d\n", errno);
            exit(1);
        }
    }
}

// A private mapping whose first frame is the read cache's (the file's data),
// or the page of zeroes (a hole).
static int private_read_cache_case(int fd, size_t npages, bool reading, int id, const char *name)
{
    read_old(fd, 0, npages);
    g_reading = reading;
    for (int m = 0; m < nmappings; m++) {
        run_mapping(fd, MAP_PRIVATE, 0, npages, id, m);
    }
    return finish_case(name);
}

// A private mapping of a file that is one hole.
static int private_hole_case(int id)
{
    const char *path = "/tmp/tst-pagecache-cow-mt-hole";
    int fd = open(path, O_CREAT | O_TRUNC | O_RDWR, 0644);
    if (fd < 0 || ftruncate(fd, max_pages * page_size)) {
        printf("FAIL: hole file errno=%d\n", errno);
        exit(1);
    }
    int failures = private_read_cache_case(fd, max_pages, true, id,
                                           "private, hole, readers reading");
    close(fd);
    unlink(path);
    return failures;
}

// A shared mapping whose first frame is the read cache's.  @run numbers the
// case's pages of the file.
static int shared_read_cache_case(int fd, int run, bool reading, bool second, int id)
{
    g_reading = reading;
    for (int m = 0; m < nmappings; m++) {
        size_t first_page = shared_start + (run * nmappings + m) * shared_pages;
        read_old(fd, first_page, shared_pages);
        run_mapping(fd, MAP_SHARED, first_page, shared_pages, id, m, second);
    }
    return finish_case(second ? "shared, read cache, written through a second mapping" :
                       reading ? "shared, read cache, readers reading" :
                                 "shared, read cache, readers waiting");
}

// The second-mapping case again, many times, each time over a fresh file whose
// pages are in the read cache only.  Its write faults empty the entries that
// map a page read-only in the other mapping while the readers there may take
// access flag faults on them (on aarch64 the BSD ZFS port's page-access scanner
// clears the access flag of those entries).  A fault that loses that race must
// leave the entry for the retried access to map again; setting the flag in the
// emptied entry leaves every reader of the page faulting on it forever, and the
// test hangs.  Few runs lose the race, hence the repetitions.  Each repetition
// takes a 2 MiB file, and the space of a removed one comes back only later, so
// more repetitions can run out of space on the test image.  Only aarch64 takes
// access flag faults: x86_64 sets the accessed bit in hardware, so there the
// repetitions would only repeat the case before them, at ten times its cost.
#ifdef __aarch64__
static int shared_second_mapping_repeated(int id)
{
    const char *path = "/tmp/tst-pagecache-cow-mt-second";
    const size_t npages = nmappings * shared_pages;
    const int reps = 100;
    static uint64_t buf[page_size / sizeof(uint64_t)];
    g_reading = true;
    for (int rep = 0; rep < reps; rep++) {
        int fd = open(path, O_CREAT | O_TRUNC | O_RDWR, 0644);
        if (fd < 0) {
            printf("FAIL: open %s errno=%d\n", path, errno);
            exit(1);
        }
        for (size_t r = 0; r < npages; r++) {
            for (auto &w : buf) {
                w = 0x5b5b5b5b00000000ull | (uint64_t(rep) << 16) | r;
            }
            if (write(fd, buf, page_size) != ssize_t(page_size)) {
                printf("FAIL: write errno=%d in repetition %d\n", errno, rep);
                exit(1);
            }
        }
        fsync(fd);
        sync();
        for (int m = 0; m < nmappings; m++) {
            read_old(fd, m * shared_pages, shared_pages);
            run_mapping(fd, MAP_SHARED, m * shared_pages, shared_pages, id, m, true);
        }
        close(fd);
        unlink(path);
    }
    return finish_case("shared, read cache, written through a second mapping, 100 files", reps);
}
#endif

// A private mapping whose first frame is the write cache's: a shared mapping
// wrote the page.
static int private_write_cache_case(int fd, bool reading, int id)
{
    uint64_t *s = static_cast<uint64_t *>(mmap(nullptr, max_pages * page_size,
                                               PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
    if (s == MAP_FAILED) {
        printf("FAIL: mmap shared errno=%d\n", errno);
        exit(1);
    }
    g_reading = reading;
    for (int m = 0; m < nmappings; m++) {
        for (size_t r = 0; r < max_pages; r++) {
            g_old[r] = 0x3c00000000000000ull | (uint64_t(id) << 48) | (uint64_t(m) << 32) | r;
            s[r * page_size / sizeof(*s)] = g_old[r];
        }
        run_mapping(fd, MAP_PRIVATE, 0, max_pages, id, m);
    }
    munmap(s, max_pages * page_size);
    return finish_case(reading ? "private, write cache, readers reading" :
                                 "private, write cache, readers waiting");
}

int main(int argc, char **argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    g_nthreads = ncpu < max_threads ? int(ncpu) : max_threads;
    if (g_nthreads < 2) {
        printf("SKIP: needs 2 or more CPUs\n");
        printf("SUMMARY: 0 failures\n");
        return 0;
    }

    const char *path = argc > 1 ? argv[1] : "/tmp/tst-pagecache-cow-mt";
    bool created = argc <= 1;
    int fd = open(path, created ? O_CREAT | O_TRUNC | O_RDWR : O_RDONLY, 0644);
    if (fd < 0) {
        printf("FAIL: open %s errno=%d\n", path, errno);
        return 1;
    }
    if (created) {
        static uint64_t buf[page_size / sizeof(uint64_t)];
        for (size_t r = 0; r <= probe_page; r++) {
            for (auto &w : buf) {
                w = 0x5a5a5a5a00000000ull | r;
            }
            if (write(fd, buf, page_size) != ssize_t(page_size)) {
                printf("FAIL: write errno=%d\n", errno);
                return 1;
            }
        }
        fsync(fd);
        sync();
        if (!uses_page_cache(fd, probe_page * page_size)) {
            printf("SKIP: mmap() of %s does not use the page cache\n", path);
            printf("SUMMARY: 0 failures\n");
            unlink(path);
            return 0;
        }
    }
    struct stat st;
    fstat(fd, &st);
    size_t npages = st.st_size / page_size < max_pages ? st.st_size / page_size : max_pages;
    if (npages < 16) {
        printf("FAIL: %s is shorter than 16 pages\n", path);
        return 1;
    }
    printf("=== tst-pagecache-cow-mt: %s, %zu pages x %d mappings, %d threads ===\n",
           path, npages, nmappings, g_nthreads);

    int failures = 0;
    failures += private_read_cache_case(fd, npages, false, 1,
                                        "private, read cache, readers waiting");
    failures += private_read_cache_case(fd, npages, true, 2,
                                        "private, read cache, readers reading");
    if (created) {
        failures += private_hole_case(8);
        failures += shared_read_cache_case(fd, 0, false, false, 3);
        failures += shared_read_cache_case(fd, 1, true, false, 4);
        failures += shared_read_cache_case(fd, 2, true, true, 5);
#ifdef __aarch64__
        failures += shared_second_mapping_repeated(9);
#endif
        failures += private_write_cache_case(fd, false, 6);
        failures += private_write_cache_case(fd, true, 7);
        unlink(path);
    }
    close(fd);
    printf("SUMMARY: %d failures\n", failures);
    return failures ? 1 : 0;
}
