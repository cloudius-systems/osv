/*
 * Copyright (C) 2026 Greg Burd
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

// To compile this test on Linux, use:
// g++ -g -std=c++11 tests/tst-mremap.cc -o /tmp/tst-mremap && /tmp/tst-mremap

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <sys/mman.h>
#include <unistd.h>
#include <fcntl.h>
#include <string.h>
#include <stdlib.h>
#include <errno.h>

#include <cassert>
#include <cstdint>
#include <iostream>

static size_t page;

// Fill a region with a recognizable pattern derived from its length.
static void fill(void *p, size_t len)
{
    unsigned char *b = static_cast<unsigned char *>(p);
    for (size_t i = 0; i < len; i++) {
        b[i] = static_cast<unsigned char>((i * 31 + 7) & 0xff);
    }
}

static bool check(void *p, size_t len)
{
    unsigned char *b = static_cast<unsigned char *>(p);
    for (size_t i = 0; i < len; i++) {
        if (b[i] != static_cast<unsigned char>((i * 31 + 7) & 0xff)) {
            return false;
        }
    }
    return true;
}

// Grow an anonymous mapping.  With MREMAP_MAYMOVE it must always succeed and
// preserve the original bytes, wherever it lands.
static void test_grow_anon()
{
    void *p = mmap(nullptr, page, PROT_READ | PROT_WRITE,
                   MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
    assert(p != MAP_FAILED);
    fill(p, page);

    void *q = mremap(p, page, 4 * page, MREMAP_MAYMOVE);
    assert(q != MAP_FAILED);
    assert(check(q, page));            // original data survived the move/grow
    // The grown tail is usable.
    fill(q, 4 * page);
    assert(check(q, 4 * page));
    assert(munmap(q, 4 * page) == 0);
}

// Shrinking never moves the mapping and never fails.
static void test_shrink_anon()
{
    void *p = mmap(nullptr, 4 * page, PROT_READ | PROT_WRITE,
                   MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
    assert(p != MAP_FAILED);
    fill(p, 4 * page);

    void *q = mremap(p, 4 * page, page, 0);  // no MAYMOVE needed for shrink
    assert(q == p);                          // address unchanged
    assert(check(q, page));                  // kept bytes intact
    assert(munmap(q, page) == 0);
}

// Growing without MREMAP_MAYMOVE must fail with ENOMEM when the mapping cannot
// be extended in place.  Here the source is the first page of a larger single
// mapping, so the bytes immediately after it are occupied and in-place growth
// is impossible.
static void test_grow_no_maymove_blocked()
{
    void *p = mmap(nullptr, 8 * page, PROT_READ | PROT_WRITE,
                   MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
    assert(p != MAP_FAILED);
    errno = 0;
    void *q = mremap(p, page, 2 * page, 0 /* no MAYMOVE */);
    assert(q == MAP_FAILED);
    assert(errno == ENOMEM);
    assert(munmap(p, 8 * page) == 0);
}

// A file-backed mapping can be grown/moved and still reflect the file bytes.
static void test_file_move()
{
    char path[] = "/tmp/tst-mremap-XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0);
    // Write two pages of pattern to the file.
    unsigned char *buf = static_cast<unsigned char *>(malloc(2 * page));
    for (size_t i = 0; i < 2 * page; i++) {
        buf[i] = static_cast<unsigned char>((i * 17 + 3) & 0xff);
    }
    assert(write(fd, buf, 2 * page) == (ssize_t)(2 * page));

    void *p = mmap(nullptr, page, PROT_READ, MAP_PRIVATE, fd, 0);
    assert(p != MAP_FAILED);
    void *q = mremap(p, page, 2 * page, MREMAP_MAYMOVE);
    assert(q != MAP_FAILED);
    unsigned char *b = static_cast<unsigned char *>(q);
    for (size_t i = 0; i < 2 * page; i++) {
        assert(b[i] == static_cast<unsigned char>((i * 17 + 3) & 0xff));
    }
    assert(munmap(q, 2 * page) == 0);
    free(buf);
    close(fd);
    unlink(path);
}

// Reserve two adjacent pages, then map each again with MAP_FIXED, so the
// first cannot grow in place.  Returns the first; the second is the guard.
static char *map_fixed_pair(int fd)
{
    char *probe = static_cast<char *>(mmap(nullptr, 2 * page, PROT_READ,
                                           MAP_ANONYMOUS | MAP_PRIVATE, -1, 0));
    assert(probe != MAP_FAILED);
    void *a = fd < 0 ?
        mmap(probe, page, PROT_READ | PROT_WRITE,
             MAP_ANONYMOUS | MAP_PRIVATE | MAP_FIXED, -1, 0) :
        mmap(probe, page, PROT_READ, MAP_PRIVATE | MAP_FIXED, fd, 0);
    assert(a == probe);
    void *guard = mmap(probe + page, page, PROT_READ | PROT_WRITE,
                       MAP_ANONYMOUS | MAP_PRIVATE | MAP_FIXED, -1, 0);
    assert(guard == probe + page);
    strcpy(probe + page, "guard");
    return probe;
}

// A mapping made with MAP_FIXED that has to move goes to a free address,
// as any other: how it was placed plays no part in where it moves.
static void test_move_fixed_anon()
{
    char *a = map_fixed_pair(-1);
    fill(a, page);
    void *q = mremap(a, page, 16 * page, MREMAP_MAYMOVE);
    assert(q != MAP_FAILED);
    assert(q != nullptr && q != a);
    assert(check(q, page));
    fill(q, 16 * page);
    assert(strcmp(a + page, "guard") == 0);  // the guard page is untouched
    assert(munmap(q, 16 * page) == 0);
    assert(munmap(a + page, page) == 0);
}

static void test_move_fixed_file()
{
    char path[] = "/tmp/tst-mremap-fixed-XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0);
    unsigned char *buf = static_cast<unsigned char *>(malloc(2 * page));
    fill(buf, 2 * page);
    assert(write(fd, buf, 2 * page) == (ssize_t)(2 * page));

    char *a = map_fixed_pair(fd);
    void *q = mremap(a, page, 2 * page, MREMAP_MAYMOVE);
    assert(q != MAP_FAILED);
    assert(q != nullptr && q != a);
    assert(check(q, 2 * page));              // both pages come from the file
    assert(strcmp(a + page, "guard") == 0);
    assert(munmap(q, 2 * page) == 0);
    assert(munmap(a + page, page) == 0);
    free(buf);
    close(fd);
    unlink(path);
}

// Error paths.
static void test_errors()
{
    void *p = mmap(nullptr, page, PROT_READ | PROT_WRITE,
                   MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
    assert(p != MAP_FAILED);

    // new_size == 0 -> EINVAL
    errno = 0;
    assert(mremap(p, page, 0, MREMAP_MAYMOVE) == MAP_FAILED && errno == EINVAL);

    // old_size == 0 -> EINVAL (fresh-mirror form not supported on OSv)
    errno = 0;
    assert(mremap(p, 0, page, MREMAP_MAYMOVE) == MAP_FAILED && errno == EINVAL);

    // Remapping an unmapped address -> EFAULT (single-vma requirement).
    errno = 0;
    void *bogus = static_cast<char *>(p) + 0x40000000ull;  // far, unmapped
    assert(mremap(bogus, page, 2 * page, MREMAP_MAYMOVE) == MAP_FAILED &&
           errno == EFAULT);

    assert(munmap(p, page) == 0);
}

int main()
{
    std::cerr << "Running mremap tests\n";
    page = sysconf(_SC_PAGESIZE);

    test_grow_anon();
    test_shrink_anon();
    test_grow_no_maymove_blocked();
    test_file_move();
    test_move_fixed_anon();
    test_move_fixed_file();
    test_errors();

    std::cerr << "mremap tests PASSED\n";
    return 0;
}
