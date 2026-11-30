/*
 * Copyright (C) 2026 Greg Burd
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

// Two threads using *at() calls through descriptors on a directory and on
// its grandchild must not deadlock.  This used to hang within a second:
// vfs_fun_at() held the descriptor's directory locked while the call looked
// up the absolute path from the root, which locks each directory on the way.
// fstatat(fd on b, "c/d/f") held b and needed d on its way down, while
// openat(fd on b/c/d, "g") held d and needed b.  The two calls use different
// files so that neither finds the other's file already looked up, which would
// skip the walk from the root.
//
// On a deadlock the test reports no progress and aborts, which also stops
// the guest even though the deadlocked threads are still there; a watchdog
// aborts it too if it hangs after its last progress check.

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

int main(int argc, char **argv)
{
    int seconds = argc > 1 ? atoi(argv[1]) : 5;
    const char *top = "/tmp/tst-at-deadlock";
    const char *b = "/tmp/tst-at-deadlock/b";
    const char *c = "/tmp/tst-at-deadlock/b/c";
    const char *d = "/tmp/tst-at-deadlock/b/c/d";
    const char *f = "/tmp/tst-at-deadlock/b/c/d/f";
    const char *g = "/tmp/tst-at-deadlock/b/c/d/g";
    unlink(f); unlink(g); rmdir(d); rmdir(c); rmdir(b); rmdir(top);
    int fd_f = -1, fd_g = -1;
    if (mkdir(top, 0755) || mkdir(b, 0755) || mkdir(c, 0755) || mkdir(d, 0755) ||
        (fd_f = open(f, O_CREAT | O_RDWR, 0644)) < 0 ||
        (fd_g = open(g, O_CREAT | O_RDWR, 0644)) < 0) {
        printf("FAIL: could not create %s and %s\n", f, g);
        return 1;
    }
    close(fd_f); close(fd_g);
    int fd_b = open(b, O_RDONLY | O_DIRECTORY);
    int fd_d = open(d, O_RDONLY | O_DIRECTORY);
    if (fd_b < 0 || fd_d < 0) {
        printf("FAIL: could not open %s and %s\n", b, d);
        return 1;
    }

    std::atomic<bool> done{false};
    std::thread watchdog([&] {
        for (int i = 0; i < (seconds + 10) * 10 && !done; i++) {
            usleep(100000);
        }
        if (!done) {
            printf("FAIL: still running 10 seconds after it should have ended: deadlock\n");
            fflush(stdout);
            abort();
        }
    });

    std::atomic<bool> stop{false};
    std::atomic<long> ops{0}, errors{0};
    std::vector<std::thread> threads;
    threads.emplace_back([&] {
        while (!stop) {
            struct stat st;
            if (fstatat(fd_b, "c/d/f", &st, 0)) {
                errors++;
            }
            ops++;
        }
    });
    threads.emplace_back([&] {
        while (!stop) {
            int fd = openat(fd_d, "g", O_RDONLY);
            if (fd < 0) {
                errors++;
            } else {
                close(fd);
            }
            ops++;
        }
    });
    long last = -1;
    for (int s = 0; s < seconds; s++) {
        sleep(1);
        long now = ops;
        if (now == last) {
            printf("FAIL: no progress for a second after %ld operations: deadlock\n", now);
            fflush(stdout);
            abort();
        }
        last = now;
    }
    stop = true;
    for (auto &t : threads) {
        t.join();
    }
    done = true;
    watchdog.join();
    close(fd_b); close(fd_d);
    unlink(f); unlink(g); rmdir(d); rmdir(c); rmdir(b); rmdir(top);
    printf("%s: %ld operations in %d seconds, %ld errors\n", errors ? "FAIL" : "PASS",
           ops.load(), seconds, errors.load());
    return errors ? 1 : 0;
}
