/*
 * Copyright (C) 2026 Greg Burd
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

// Cache maintenance instructions on pages that are not mapped in yet.
//
// A data abort taken by a cache maintenance instruction (DC CVAU, IC IVAU,
// ...) reports WnR = 1 together with CM = 1, but cleaning a cache line needs
// only read access.  A JIT that writes code through one view of a shared
// mapping and runs it through a second, read-only view cleans the caches
// through the second view before it runs the code; the first touch of that
// view is the DC CVAU.  This test also passes on Linux (aarch64):
// g++ -g -std=c++11 tests/tst-aarch64-dc-cvau.cc -o /tmp/tst-aarch64-dc-cvau

#include <sys/mman.h>
#include <fcntl.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int tests = 0, fails = 0;

static void report(bool ok, const char* msg)
{
    ++tests;
    fails += !ok;
    printf("%s: %s\n", ok ? "PASS" : "FAIL", msg);
}

static sigjmp_buf fault_env;

static void on_fault(int sig)
{
    siglongjmp(fault_env, 1);
}

// Run @access and return whether it took SIGSEGV.
template <typename Access>
static bool faults(Access access)
{
    if (sigsetjmp(fault_env, 1)) {
        return true;
    }
    access();
    return false;
}

static void dc_cvau(void* p)
{
    asm volatile("dc cvau, %0\n\tdsb ish" :: "r"(p) : "memory");
}

static void ic_ivau(void* p)
{
    asm volatile("ic ivau, %0\n\tdsb ish\n\tisb" :: "r"(p) : "memory");
}

int main()
{
    long page = sysconf(_SC_PAGESIZE);
    struct sigaction sa = {};
    sa.sa_handler = on_fault;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, nullptr);

    // A read-only anonymous page nothing has touched.
    char* ro = (char*)mmap(nullptr, page, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    report(ro != MAP_FAILED, "mmap PROT_READ");
    report(!faults([ro] { dc_cvau(ro); }), "DC CVAU on an untouched read-only page");
    report(faults([ro] { *(volatile char*)ro = 1; }), "a store to the page still faults");
    munmap(ro, page);

    // Code written through a writable view of a shared object and run
    // through a second, executable view, as a JIT with two views does.
    int fd = shm_open("/tst-aarch64-dc-cvau", O_CREAT | O_RDWR, 0600);
    report(fd >= 0 && ftruncate(fd, page) == 0, "shm_open and ftruncate");
    shm_unlink("/tst-aarch64-dc-cvau");
    uint32_t* rw = (uint32_t*)mmap(nullptr, page, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    char* rx = (char*)mmap(nullptr, page, PROT_READ | PROT_EXEC, MAP_SHARED, fd, 0);
    report(rw != MAP_FAILED && rx != MAP_FAILED, "two views of the shared object");
    rw[0] = 0x52800540;  // mov w0, #42
    rw[1] = 0xd65f03c0;  // ret
    bool cleaned = !faults([rx] { dc_cvau(rx); ic_ivau(rx); });
    report(cleaned, "DC CVAU and IC IVAU through the untouched executable view");
    if (cleaned) {
        int (*fn)() = (int (*)())rx;
        report(fn() == 42, "the code runs through the executable view");
    }
    munmap(rw, page);
    munmap(rx, page);
    close(fd);

    // A private file mapping: the clean maps the file's page, and a later
    // store still copies it rather than writing to the file.
    char path[] = "/tmp/tst-aarch64-dc-cvau-XXXXXX";
    fd = mkstemp(path);
    report(fd >= 0 && pwrite(fd, "file", 4, 0) == 4 && ftruncate(fd, page) == 0,
           "a one-page file");
    char* priv = (char*)mmap(nullptr, page, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    report(priv != MAP_FAILED, "mmap MAP_PRIVATE");
    report(!faults([priv] { dc_cvau(priv); }), "DC CVAU on an untouched private file page");
    priv[0] = 'F';
    char buf[4] = {};
    report(pread(fd, buf, 4, 0) == 4 && !memcmp(buf, "file", 4) && priv[0] == 'F',
           "a store after the clean stays private");
    munmap(priv, page);
    close(fd);
    unlink(path);

    printf("SUMMARY: %d tests, %d failures\n", tests, fails);
    return fails == 0 ? 0 : 1;
}
