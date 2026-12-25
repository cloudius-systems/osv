/*
 * Copyright (C) 2026 Greg Burd
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

// safe_load(p, data) must load exactly sizeof(T) bytes at p, store exactly
// sizeof(T) bytes into data, and return whether the load succeeded.  The
// trace serializer loads a string argument with it one byte at a time, and
// mmu::isreadable() and mincore() probe memory with a one-byte load.
// safe_store(p, data) must likewise store exactly sizeof(T) bytes at p.
//
// Each width is loaded and stored at every offset of a page followed by an
// unmapped page, through wrappers compiled as functions of their own, so the
// compiler allocates registers as it would for a real caller.  Every access
// must succeed and move exactly sizeof(T) bytes, including one that ends
// fewer than 8 bytes before the unmapped page.
//
// The kernel does not register the fault fixups of a shared object, so a
// faulting access here raises SIGSEGV, which the test catches and counts.
// The fault path is checked through the kernel's mmu::isreadable() instead:
// it must be true at every byte of the mapped page and false for the
// unmapped one.  mincore(), which probes each page with a one-byte
// safe_load(), must report the mapped page resident.

#include <osv/mmu.hh>
#include <safe-ptr.hh>

#include <sys/mman.h>
#include <setjmp.h>
#include <signal.h>

#include <cstdint>
#include <cstdio>
#include <cstring>

static constexpr size_t page = 4096;

static int tests, failures;

static void report(bool ok, const char *what)
{
    tests++;
    if (!ok) {
        failures++;
    }
    printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
}

static sigjmp_buf fault_env;

static void fault_handler(int sig, siginfo_t *si, void *unused)
{
    siglongjmp(fault_env, 1);
}

// Run access() and return whether it faulted.
template <typename Access>
static bool faults(Access access)
{
    if (sigsetjmp(fault_env, 1)) {
        return true;
    }
    access();
    return false;
}

template <typename T>
__attribute__((noipa)) static bool load(const T *p, T &data)
{
    return safe_load(p, data);
}

template <typename T>
__attribute__((noipa)) static bool store(T *p, const T &data)
{
    return safe_store(p, data);
}

// The value a byte of the test page holds.  Consecutive bytes differ, so an
// access of the wrong width shows.
static unsigned char pattern(size_t i)
{
    return i * 151 + 29;
}

static void fill(unsigned char *buf)
{
    for (size_t i = 0; i < page; i++) {
        buf[i] = pattern(i);
    }
}

// What went wrong with the accesses of one width, counted separately for
// those that end at least 8 bytes before the unmapped page and those that
// end closer to it.
struct width_result {
    int bad_inside = 0;
    int bad_tail = 0;
    int clobbered = 0;
};

static void count_bad(width_result &r, const char *what, size_t off, const char *why)
{
    if (off + 8 <= page) {
        r.bad_inside++;
    } else {
        r.bad_tail++;
    }
    if (r.bad_inside + r.bad_tail == 1) {
        printf("  %s at offset %zu: %s\n", what, off, why);
    }
}

static void report_width(const width_result &r, const char *what, size_t size)
{
    char line[128];
    printf("  %s: %d bad inside the page, %d bad near its end, %d clobbered\n",
           what, r.bad_inside, r.bad_tail, r.clobbered);
    snprintf(line, sizeof(line), "%s succeeds at every offset of a page", what);
    report(r.bad_inside == 0, line);
    if (size < 8) {
        snprintf(line, sizeof(line), "%s succeeds within 7 bytes of an unmapped page", what);
        report(r.bad_tail == 0, line);
        snprintf(line, sizeof(line), "%s writes only %zu bytes", what, size);
        report(r.clobbered == 0, line);
    }
}

// Load a T at every offset of the page at buf into a destination followed
// by guard bytes.
template <typename T>
static void check_load(unsigned char *buf, const char *name)
{
    width_result r;
    for (size_t off = 0; off + sizeof(T) <= page; off++) {
        const T *p = reinterpret_cast<const T *>(buf + off);
        union {
            T data;
            unsigned char bytes[16];
        } dest;
        memset(dest.bytes, 0xa5, sizeof(dest.bytes));
        bool ok = false;
        bool faulted = faults([&] { ok = load(p, dest.data); });
        if (faulted || !ok || memcmp(dest.bytes, p, sizeof(T)) != 0) {
            count_bad(r, name, off, faulted ? "SIGSEGV" : ok ? "wrong value" : "returned false");
        }
        for (size_t i = sizeof(T); i < sizeof(dest.bytes); i++) {
            if (dest.bytes[i] != 0xa5) {
                r.clobbered++;
                break;
            }
        }
    }
    char what[64];
    snprintf(what, sizeof(what), "safe_load(%s)", name);
    report_width(r, what, sizeof(T));
}

// Store a T at every offset of the page at buf, and check that the bytes
// after it keep their pattern.
template <typename T>
static void check_store(unsigned char *buf, const char *name)
{
    width_result r;
    T value;
    memset(&value, 0x5a, sizeof(value));
    for (size_t off = 0; off + sizeof(T) <= page; off++) {
        T *p = reinterpret_cast<T *>(buf + off);
        bool ok = false;
        bool faulted = faults([&] { ok = store(p, value); });
        if (faulted || !ok || memcmp(p, &value, sizeof(T)) != 0) {
            count_bad(r, name, off, faulted ? "SIGSEGV" : ok ? "wrong value" : "returned false");
        }
        for (size_t i = off + sizeof(T); i < page && i < off + 16; i++) {
            if (buf[i] != pattern(i)) {
                r.clobbered++;
                break;
            }
        }
        for (size_t i = off; i < page && i < off + 16; i++) {
            buf[i] = pattern(i);
        }
    }
    char what[64];
    snprintf(what, sizeof(what), "safe_store(%s)", name);
    report_width(r, what, sizeof(T));
}

int main()
{
    // A mapped page followed by an unmapped one.
    auto *buf = static_cast<unsigned char *>(mmap(nullptr, 2 * page, PROT_READ | PROT_WRITE,
        MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE, -1, 0));
    if (buf == MAP_FAILED || munmap(buf + page, page) != 0) {
        perror("mmap");
        return 1;
    }
    bool unmapped_readable = mmu::isreadable(buf + page, 1);
    fill(buf);

    struct sigaction sa = {}, old;
    sa.sa_sigaction = fault_handler;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGSEGV, &sa, &old) != 0) {
        perror("sigaction");
        return 1;
    }
    check_load<unsigned char>(buf, "char");
    check_load<uint16_t>(buf, "u16");
    check_load<uint32_t>(buf, "u32");
    check_load<uint64_t>(buf, "u64");
    check_store<unsigned char>(buf, "char");
    check_store<uint16_t>(buf, "u16");
    check_store<uint32_t>(buf, "u32");
    check_store<uint64_t>(buf, "u64");
    sigaction(SIGSEGV, &old, nullptr);

    int unreadable = 0;
    for (size_t off = 0; off < page; off++) {
        if (!mmu::isreadable(buf + off, 1)) {
            if (unreadable++ == 0) {
                printf("  mmu::isreadable() false at offset %zu\n", off);
            }
        }
    }
    printf("  mmu::isreadable(): %d of %zu bytes unreadable\n", unreadable, page);
    report(unreadable == 0, "mmu::isreadable() is true at every byte of a page");
    // Check the unmapped page again, in case something mapped it meanwhile.
    unmapped_readable |= mmu::isreadable(buf + page, 1);
    report(!unmapped_readable, "mmu::isreadable() is false for an unmapped page");

    unsigned char vec = 0;
    report(mincore(buf, page, &vec) == 0 && vec == 1, "mincore() reports a page resident");

    munmap(buf, page);
    printf("SUMMARY: %d tests, %d failures\n", tests, failures);
    return failures == 0 ? 0 : 1;
}
