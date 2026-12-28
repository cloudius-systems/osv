/*
 * Copyright (C) 2026 Greg Burd
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

// mprotect(PROT_NONE) must take away every access to a page that is already
// populated, not only to one that was never touched, and must keep the page
// so that a later mprotect() gives its contents back.  Each case below
// populates memory, protects it, and checks that a read and a write each
// raise SIGSEGV with si_code SEGV_ACCERR at the address accessed; it then
// restores the protection and checks the contents.  The cases differ in the
// page table entry that holds the page: a 4K page, a 2M page, a 4K page
// split out of a 2M page, 4K and 2M pages populated by mmap() itself, and a
// page of a shared file mapping.  One more gives access back to a 4K page
// inside a protected 2M page.  The last two cases check that
// mprotect(PROT_WRITE) does not take all access away from a page that is
// mapped copy-on-write, and that munmap() frees memory that is PROT_NONE.
//
// To compile this test on Linux, use:
// g++ -O2 -o tst-mprotect-none tests/tst-mprotect-none.cc

#include <sys/mman.h>
#include <fcntl.h>
#include <setjmp.h>
#include <signal.h>
#include <unistd.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

static constexpr size_t page = 4096;
static constexpr size_t huge = 2 * 1024 * 1024;

static int tests, failures;

static void report(bool ok, const std::string &what)
{
    tests++;
    if (!ok) {
        failures++;
    }
    printf("%s: %s\n", ok ? "PASS" : "FAIL", what.c_str());
}

static sigjmp_buf fault_env;
static int fault_code;
static void *fault_addr;

static void fault_handler(int sig, siginfo_t *si, void *unused)
{
    fault_code = si->si_code;
    fault_addr = si->si_addr;
    // Skip the faulting access.
    siglongjmp(fault_env, 1);
}

// Make the access that access() does, and return whether it raised SIGSEGV.
template <typename Access>
static bool faults(Access access)
{
    fault_code = 0;
    fault_addr = nullptr;
    if (sigsetjmp(fault_env, 1)) {
        return true;
    }
    access();
    return false;
}

// The value the byte at offset i of a test area holds.  Consecutive bytes
// and consecutive pages differ.
static unsigned char pattern(size_t i)
{
    return i * 151 + (i / page) * 7 + 29;
}

static void fill(char *p, size_t size)
{
    for (size_t i = 0; i < size; i++) {
        p[i] = pattern(i);
    }
}

static bool intact(const char *p, size_t size)
{
    for (size_t i = 0; i < size; i++) {
        if ((unsigned char) p[i] != pattern(i)) {
            return false;
        }
    }
    return true;
}

// Check that a read of addr and a write to it each raise SIGSEGV, reported
// as an access that the mapping doesn't allow.
static void check_no_access(char *addr, const std::string &what)
{
    bool faulted = faults([addr] { (void) *(volatile char*)addr; });
    report(faulted && fault_code == SEGV_ACCERR && fault_addr == addr,
           what + ": a read raises SIGSEGV");
    faulted = faults([addr] { *(volatile char*)addr = 1; });
    report(faulted && fault_code == SEGV_ACCERR && fault_addr == addr,
           what + ": a write raises SIGSEGV");
}

// Check that addr can be read and written.  The write stores the value
// that is already there.
static bool accessible(char *addr)
{
    return !faults([addr] { *(volatile char*)addr = *(volatile char*)addr; });
}

static void test_small_page()
{
    const std::string what = "4K page";
    char *p = (char*) mmap(NULL, page, PROT_READ | PROT_WRITE,
                           MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
    report(p != MAP_FAILED, what + ": mmap");
    if (p == MAP_FAILED) {
        return;
    }
    fill(p, page);
    report(mprotect(p, page, PROT_NONE) == 0, what + ": mprotect(PROT_NONE)");
    check_no_access(p + 100, what);
    report(mprotect(p, page, PROT_READ | PROT_WRITE) == 0 && accessible(p + 100),
           what + ": mprotect() gives access back");
    report(intact(p, page), what + ": contents kept");
    munmap(p, page);
}

static void test_huge_page()
{
    // A mapping of three huge pages' size holds at least two aligned huge
    // pages, each of which OSv populates with a single 2M page table entry.
    char *buf = (char*) mmap(NULL, 3 * huge, PROT_READ | PROT_WRITE,
                             MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
    report(buf != MAP_FAILED, "2M page: mmap");
    if (buf == MAP_FAILED) {
        return;
    }
    char *hp = (char*) (((uintptr_t) buf + huge - 1) & ~(huge - 1));
    fill(hp, huge);

    // Protect the whole huge page.
    std::string what = "2M page";
    report(mprotect(hp, huge, PROT_NONE) == 0, what + ": mprotect(PROT_NONE)");
    check_no_access(hp + 5 * page + 7, what);
    check_no_access(hp + huge - 1, what + ", last byte");
    report(mprotect(hp, huge, PROT_READ | PROT_WRITE) == 0 && accessible(hp + 5 * page + 7),
           what + ": mprotect() gives access back");
    report(intact(hp, huge), what + ": contents kept");

    // Protect one 4K page of it, which splits the 2M entry.  The pages on
    // both sides must stay accessible.
    what = "4K page inside a 2M page";
    char *p = hp + 3 * page;
    report(mprotect(p, page, PROT_NONE) == 0, what + ": mprotect(PROT_NONE)");
    check_no_access(p + 11, what);
    report(accessible(p - 1) && accessible(p + page), what + ": its neighbours stay accessible");
    report(mprotect(p, page, PROT_READ | PROT_WRITE) == 0 && accessible(p + 11),
           what + ": mprotect() gives access back");
    report(intact(hp, huge), what + ": contents kept");

    // Protect a huge page's worth of the 4K entries the split left.
    what = "split 2M page";
    report(mprotect(hp, huge, PROT_NONE) == 0, what + ": mprotect(PROT_NONE)");
    check_no_access(hp + 200 * page + 3, what);
    report(mprotect(hp, huge, PROT_READ | PROT_WRITE) == 0 && accessible(hp + 200 * page + 3),
           what + ": mprotect() gives access back");
    report(intact(hp, huge), what + ": contents kept");

    // Protect the second huge page, then give access back to one 4K page
    // of it, which splits a 2M entry that allows no access.  The pages on
    // both sides must stay inaccessible.
    what = "4K page inside a PROT_NONE 2M page";
    char *hp2 = hp + huge;
    fill(hp2, huge);
    p = hp2 + 9 * page;
    report(mprotect(hp2, huge, PROT_NONE) == 0 &&
           mprotect(p, page, PROT_READ | PROT_WRITE) == 0 && accessible(p + 13),
           what + ": mprotect() gives access back");
    check_no_access(p - 1, what + ", page before");
    check_no_access(p + page, what + ", page after");
    report(mprotect(hp2, huge, PROT_READ | PROT_WRITE) == 0 && intact(hp2, huge),
           what + ": contents kept");
    munmap(buf, 3 * huge);
}

// Memory that mmap() populates in a mapping that allows no access.  The
// byte in the middle of a mapping of two huge pages' size always lies in an
// aligned huge page.
static void test_populate(size_t size, const std::string &what)
{
    char *p = (char*) mmap(NULL, size, PROT_NONE,
                           MAP_ANONYMOUS | MAP_PRIVATE | MAP_POPULATE, -1, 0);
    report(p != MAP_FAILED, what + ": mmap(PROT_NONE)");
    if (p == MAP_FAILED) {
        return;
    }
    check_no_access(p + size / 2, what);
    report(mprotect(p, size, PROT_READ | PROT_WRITE) == 0 && accessible(p + size / 2),
           what + ": mprotect() gives access");
    bool zero = true;
    for (size_t i = 0; i < size; i++) {
        zero = zero && p[i] == 0;
    }
    report(zero, what + ": zero-filled");
    munmap(p, size);
}

static void test_shared_file()
{
    const std::string what = "shared file page";
    const char *path = "/tmp/tst-mprotect-none";
    char data[page];
    fill(data, page);
    int fd = open(path, O_CREAT | O_RDWR | O_TRUNC, 0644);
    bool ok = fd >= 0 && write(fd, data, page) == (ssize_t) page;
    char *p = ok ? (char*) mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0)
                 : (char*) MAP_FAILED;
    report(p != MAP_FAILED, what + ": mmap");
    if (p != MAP_FAILED) {
        // Populate the page with a read, as a file mapping can map a page
        // differently for a read and for a write.
        report(intact(p, page), what + ": contents before");
        report(mprotect(p, page, PROT_NONE) == 0, what + ": mprotect(PROT_NONE)");
        check_no_access(p + 500, what);
        report(mprotect(p, page, PROT_READ | PROT_WRITE) == 0 && accessible(p + 500),
               what + ": mprotect() gives access back");
        report(intact(p, page), what + ": contents kept");
        munmap(p, page);
    }
    if (fd >= 0) {
        close(fd);
        unlink(path);
    }
}

// A page of a private file mapping that a read populated is mapped
// copy-on-write: read-only for now, whatever the mapping allows.  When
// mprotect() then allows writes only, the page has no permission left that
// its page table entry can show, but it is not a page without access: a
// write must get its private copy.
static void test_cow_write_only()
{
    const std::string what = "copy-on-write page made write-only";
    const char *path = "/tmp/tst-mprotect-none-cow";
    char data[page];
    fill(data, page);
    int fd = open(path, O_CREAT | O_RDWR | O_TRUNC, 0644);
    bool ok = fd >= 0 && write(fd, data, page) == (ssize_t) page;
    char *p = ok ? (char*) mmap(NULL, page, PROT_READ, MAP_PRIVATE, fd, 0)
                 : (char*) MAP_FAILED;
    report(p != MAP_FAILED, what + ": mmap");
    if (p != MAP_FAILED) {
        report(intact(p, page), what + ": contents before");
        report(mprotect(p, page, PROT_WRITE) == 0, what + ": mprotect(PROT_WRITE)");
        report(!faults([p] { *(volatile char*)(p + 600) = ~pattern(600); }),
               what + ": a write succeeds");
        bool kept = mprotect(p, page, PROT_READ) == 0 &&
                    (unsigned char) p[600] == (unsigned char) ~pattern(600);
        if (kept) {
            p = (char*) mmap(p, page, PROT_READ, MAP_PRIVATE | MAP_FIXED, fd, 0);
            kept = p != MAP_FAILED && intact(p, page);
        }
        report(kept, what + ": the write stays private");
        if (p != MAP_FAILED) {
            munmap(p, page);
        }
    }
    if (fd >= 0) {
        close(fd);
        unlink(path);
    }
}

// Populate, protect and unmap more memory than a test guest has (4G in
// all, in 4M mappings).  If munmap() did not free the pages of a PROT_NONE
// mapping, this would run out of memory.
static void test_munmap_frees()
{
    constexpr size_t size = 2 * huge;
    bool ok = true;
    for (int i = 0; ok && i < 1024; i++) {
        char *p = (char*) mmap(NULL, size, PROT_READ | PROT_WRITE,
                               MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
        ok = p != MAP_FAILED;
        if (ok) {
            memset(p, 1, size);
            ok = mprotect(p, size, PROT_NONE) == 0 && munmap(p, size) == 0;
        }
    }
    report(ok, "munmap() of PROT_NONE memory frees it");
}

int main(int argc, char **argv)
{
    struct sigaction sa = {};
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    sa.sa_sigaction = fault_handler;
    sigaction(SIGSEGV, &sa, NULL);

    test_small_page();
    test_huge_page();
    test_populate(page, "MAP_POPULATE 4K page");
    test_populate(2 * huge, "MAP_POPULATE 2M page");
    test_shared_file();
    test_cow_write_only();
    test_munmap_frees();

    printf("SUMMARY: %d tests, %d failures\n", tests, failures);
    return failures ? 1 : 0;
}
