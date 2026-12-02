/*
 * Copyright (C) 2026 Greg Burd
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

// Small multiqueue completion smoke test: drive concurrent writes+reads from
// several threads, spread round-robin over the CPUs and pinned there, with a
// bounded total size, and assert they all COMPLETE.  make_request() picks the
// queue by the submitting CPU, but file I/O on ZFS is submitted by ZFS's own
// threads, so each worker also reads the raw root disk itself: those bios are
// submitted on the worker's CPU, which puts I/O on every virtio-blk queue.
//
// Usage: tst-mq-smoke.so [<disk>].  With no argument the raw reads go to
// /dev/vblk0 and are skipped if it does not exist.  scripts/test.py's
// multiqueue runs name the disk; then a missing disk is a failure, and a
// watchdog aborts the test if the I/O has not finished within WATCHDOG_S
// seconds.
//
// This distinguishes a real multiqueue-completion hang (a bio submitted to
// queue N whose interrupt is never serviced) from mere throughput slowness:
// the data here is tiny.
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cstdint>
#include <chrono>
#include <thread>
#include <vector>
#include <atomic>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <unistd.h>

static const char *DIR = "/tmp";   // writable on the zfs image root
static const int NTHREADS = 8;
static const size_t PER_THREAD = 4 * 1024 * 1024;   // 4 MiB each -> 32 MiB total
static const size_t CHUNK = 64 * 1024;
static const char *DISK = "/dev/vblk0";
static bool disk_required = false;
static const int RAW_READS = 32;
static const int WATCHDOG_S = 60;

static std::atomic<int> failures{0};

static int worker_cpu(int id)
{
    return id % sysconf(_SC_NPROCESSORS_ONLN);
}

static void* worker(void* arg)
{
    int id = (int)(intptr_t)arg;
    int cpu = worker_cpu(id);
    if (sched_getcpu() != cpu) {
        fprintf(stderr, "mq-smoke: worker %d runs on CPU %d, not %d\n", id, sched_getcpu(), cpu);
        failures++;
        return nullptr;
    }

    int dfd = open(DISK, O_RDONLY);
    if (dfd < 0 && disk_required) {
        fprintf(stderr, "mq-smoke: cannot open %s\n", DISK);
        failures++;
        return nullptr;
    } else if (dfd < 0) {
        fprintf(stderr, "mq-smoke: no %s, raw reads skipped\n", DISK);
    } else {
        void *sector = nullptr;
        if (posix_memalign(&sector, 4096, 4096) != 0) { failures++; close(dfd); return nullptr; }
        for (int i = 0; i < RAW_READS; i++) {
            if (pread(dfd, sector, 4096, 0) != 4096) { failures++; break; }
        }
        free(sector);
        close(dfd);
    }

    char path[64];
    snprintf(path, sizeof(path), "%s/mq-smoke-%d", DIR, id);
    int fd = open(path, O_CREAT | O_RDWR | O_TRUNC, 0644);
    if (fd < 0) { failures++; return nullptr; }

    std::vector<char> buf(CHUNK, (char)(0x40 + id));
    size_t written = 0;
    while (written < PER_THREAD) {
        ssize_t n = write(fd, buf.data(), CHUNK);
        if (n != (ssize_t)CHUNK) { failures++; goto done; }
        written += n;
    }
    if (fsync(fd) != 0) { failures++; goto done; }

    // Read it back and verify - read completions also route per-queue.
    lseek(fd, 0, SEEK_SET);
    {
        std::vector<char> rbuf(CHUNK);
        size_t read_total = 0;
        while (read_total < PER_THREAD) {
            ssize_t n = read(fd, rbuf.data(), CHUNK);
            if (n != (ssize_t)CHUNK) { failures++; break; }
            if (memcmp(rbuf.data(), buf.data(), CHUNK) != 0) { failures++; break; }
            read_total += n;
        }
    }
done:
    close(fd);
    unlink(path);
    return nullptr;
}

int main(int argc, char **argv)
{
    if (argc > 1) {
        DISK = argv[1];
        disk_required = true;
    }
    fprintf(stderr, "mq-smoke: %d threads x %zu bytes\n", NTHREADS, PER_THREAD);
    // A request whose completion is never handled blocks its worker forever,
    // so fail loudly instead of hanging the harness.  The watchdog polls with
    // sleep_for(): a timed condition-variable wait would need
    // pthread_cond_clockwait(), which is a stub in OSv.  It runs only when the
    // caller named the disk, so a slow run under emulation is not cut short.
    std::atomic<bool> done{false};
    std::thread watchdog([&] {
        if (!disk_required) {
            return;
        }
        for (int i = 0; i < WATCHDOG_S * 10 && !done.load(); i++) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        if (!done.load()) {
            fprintf(stderr, "mq-smoke FAILED: I/O did not complete within %d s\n", WATCHDOG_S);
            abort();
        }
    });
    // Create each worker already pinned to its CPU: a new thread starts on its
    // creator's CPU, and the load balancer moves it only slowly, so without
    // pinning most of the I/O would stay on one queue.
    std::vector<pthread_t> ts(NTHREADS);
    for (int i = 0; i < NTHREADS; i++) {
        pthread_attr_t attr;
        cpu_set_t set;
        CPU_ZERO(&set);
        CPU_SET(worker_cpu(i), &set);
        if (pthread_attr_init(&attr) != 0 ||
            pthread_attr_setaffinity_np(&attr, sizeof(set), &set) != 0 ||
            pthread_create(&ts[i], &attr, worker, (void*)(intptr_t)i) != 0) {
            fprintf(stderr, "mq-smoke: cannot start worker %d on CPU %d\n", i, worker_cpu(i));
            abort();
        }
        pthread_attr_destroy(&attr);
    }
    for (auto &t : ts)
        pthread_join(t, nullptr);
    done.store(true);
    watchdog.join();

    if (failures.load() != 0) {
        fprintf(stderr, "mq-smoke FAILED (%d failures)\n", failures.load());
        return 1;
    }
    fprintf(stderr, "mq-smoke PASSED\n");
    return 0;
}
