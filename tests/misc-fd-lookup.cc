/*
 * Copyright (C) 2026 Greg Burd
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

// The cost of a descriptor lookup: a loop of 1-byte pipe write() + read()
// pairs and a loop of fstat() calls, in the top-level program and in a fork
// child (where a lookup may consult the process's descriptor overlay).
//
//   misc-fd-lookup [iterations]
//
// Prints one line per loop: "<where> <loop> <ns per call>".  Not a test.

#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static double now_ns()
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e9 + ts.tv_nsec;
}

// Run both loops @n times and print their per-call cost, labeled @where.
static void measure(const char *where, long n)
{
    int p[2];
    if (pipe(p) != 0) {
        perror("pipe");
        exit(1);
    }
    char c = 'x';
    double t0 = now_ns();
    for (long i = 0; i < n; i++) {
        if (write(p[1], &c, 1) != 1 || read(p[0], &c, 1) != 1) {
            perror("pipe io");
            exit(1);
        }
    }
    double t1 = now_ns();
    struct stat st;
    for (long i = 0; i < n; i++) {
        if (fstat(p[0], &st) != 0) {
            perror("fstat");
            exit(1);
        }
    }
    double t2 = now_ns();
    printf("%s pipe-write-read %.1f\n", where, (t1 - t0) / n);
    printf("%s fstat %.1f\n", where, (t2 - t1) / n);
    fflush(stdout);
    close(p[0]);
    close(p[1]);
}

int main(int argc, char **argv)
{
    long n = argc > 1 ? atol(argv[1]) : 2000000;
    measure("top", n);
    pid_t pid = fork();
    if (pid == 0) {
        measure("child", n);
        _exit(0);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    return 0;
}
