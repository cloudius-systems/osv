/*
 * Copyright (C) 2026 Greg Burd
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

// Forked processes push more data through ZFS than the ARC can hold, so they
// block in arc_wait_for_eviction() until the ARC eviction thread frees
// space and signals them.  That thread runs in the global address space;
// if the waiter it signals lives on the forked process's stack (private to
// the child's copy-on-write address space) the signal touches the wrong
// copy: the guest faults in condvar::wake_one(), or the writer never wakes
// and the test times out.
//
// Usage: misc-fork-arc-evict.so [MiB per child] [children] [dir] [reads];
// the defaults are 64 MiB, 4 children, /tmp and 8 reads.
// scripts/tests/test_fork_arc_evict.py runs it in a guest booted with
// --zfs-arc-max=64M.  The cap stands in for a guest with little memory: the
// default ARC is larger than the free space of the test image, so without it
// the writers never wait.  Each child writes and fsyncs its file, then reads
// it back <reads> times; the cold reads refill the small ARC from the child's
// own thread, which is what makes the children wait reliably.  That takes
// about 4 x 30 MiB of live data.  A child writes at most the free space of dir
// divided by twice the number of children, so the files fit whatever else the
// image holds, and the test skips if that leaves less than min_mib per child.
// The last line starts with "arc-evict ": a skip, or the failure count.

#include <osv/kernel_config_fork.h>

#include <fcntl.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <unistd.h>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#if !CONF_fork

int main()
{
    printf("arc-evict skip: requires CONF_fork\n");
    return 0;
}

#else

static const size_t chunk = 128 * 1024;
static const size_t min_mib = 24;

// Write mib MiB to path, each 4 KiB block tagged with the writer and its
// offset, fsync it, then read the whole file back reads times.  Returns the
// child's exit status: 0, or the step that failed.
static int writer(const char *path, size_t mib, int id, int reads)
{
    char *buf = static_cast<char*>(malloc(chunk));
    if (!buf) {
        return 11;
    }
    int fd = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0644);
    if (fd < 0) {
        return 12;
    }
    for (size_t off = 0; off < mib << 20; off += chunk) {
        for (size_t i = 0; i < chunk; i += 4096) {
            snprintf(buf + i, 32, "%d:%zu", id, off + i);
        }
        if (write(fd, buf, chunk) != (ssize_t)chunk) {
            return 13;
        }
    }
    if (fsync(fd) != 0 || close(fd) != 0) {
        return 14;
    }
    for (int pass = 0; pass < reads; pass++) {
        fd = open(path, O_RDONLY);
        if (fd < 0) {
            return 15;
        }
        size_t got = 0;
        ssize_t n;
        while ((n = read(fd, buf, chunk)) > 0) {
            got += n;
        }
        close(fd);
        if (n < 0 || got != mib << 20) {
            return 16;
        }
    }
    return 0;
}

static bool verify(const char *path, size_t mib, int id)
{
    char *buf = static_cast<char*>(malloc(chunk));
    char want[32];
    int fd = open(path, O_RDONLY);
    if (!buf || fd < 0) {
        return false;
    }
    bool ok = true;
    for (size_t off = 0; ok && off < mib << 20; off += chunk) {
        ok = read(fd, buf, chunk) == (ssize_t)chunk;
        for (size_t i = 0; ok && i < chunk; i += 4096) {
            snprintf(want, sizeof(want), "%d:%zu", id, off + i);
            ok = strcmp(buf + i, want) == 0;
        }
    }
    close(fd);
    free(buf);
    return ok;
}

int main(int argc, char **argv)
{
    size_t mib = argc > 1 ? strtoul(argv[1], nullptr, 0) : 64;
    int n = argc > 2 ? atoi(argv[2]) : 4;
    const char *dir = argc > 3 ? argv[3] : "/tmp";
    int reads = argc > 4 ? atoi(argv[4]) : 8;
    char path[n][128];
    pid_t pid[n];
    int failures = 0;

    // Remove what a run that crashed left behind, then size the files from
    // the free space, so they fit the image.
    for (int i = 0; i < n; i++) {
        snprintf(path[i], sizeof(path[i]), "%s/arc-evict-%d.bin", dir, i);
        unlink(path[i]);
    }
    sync();
    struct statvfs st;
    if (statvfs(dir, &st) != 0) {
        printf("FAIL: statvfs(%s): %s\n", dir, strerror(errno));
        return 1;
    }
    size_t free_mib = ((size_t)st.f_bavail * st.f_frsize) >> 20;
    size_t fit = free_mib / (2 * n);
    if (fit < mib) {
        mib = fit;
    }
    if (mib < min_mib) {
        printf("arc-evict skip: %zu MiB free in %s, %zu MiB per writer is below %zu\n",
               free_mib, dir, mib, min_mib);
        return 0;
    }

    for (int i = 0; i < n; i++) {
        pid[i] = fork();
        if (pid[i] == 0) {
            _exit(writer(path[i], mib, i, reads));
        }
        if (pid[i] < 0) {
            printf("FAIL: fork: %s\n", strerror(errno));
            return 1;
        }
    }
    for (int i = 0; i < n; i++) {
        int status = 0;
        if (waitpid(pid[i], &status, 0) != pid[i] || !WIFEXITED(status) ||
            WEXITSTATUS(status) != 0) {
            printf("FAIL: writer %d status 0x%x\n", i, status);
            failures++;
        } else if (!verify(path[i], mib, i)) {
            printf("FAIL: writer %d data does not read back\n", i);
            failures++;
        }
        unlink(path[i]);
    }
    printf("arc-evict %d writers x %zu MiB, %d reads, %zu MiB free, %d failures\n",
           n, mib, reads, free_mib, failures);
    return failures ? 1 : 0;
}

#endif
