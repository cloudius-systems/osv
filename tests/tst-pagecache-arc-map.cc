/*
 * Copyright (C) 2026 Nadav Har'El
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

// Regression test for pagecache::map_arc_buf() when the page it maps is
// already in the ARC read cache.  That happens when two threads fault on the
// same page of a file on the legacy BSD ZFS: pagecache::get() drops its lock
// while it reads the page in, so both threads read it and both map it.
// The second map_arc_buf() must leave no trace.  It used to register its
// page with the ARC buffer although the read cache didn't take it, so when
// the page that the cache did take was dropped, the buffer still looked
// mapped and was never unshared.
//
// The test calls map_arc_buf() directly, with a fake ARC buffer and fake
// share and unshare callbacks that count the calls for that buffer.

#include <cstdio>

#include <osv/elf.hh>
#include <osv/mmu.hh>
#include <osv/pagecache.hh>

extern void (*arc_share_buf_fun)(arc_buf_t*);
extern void (*arc_unshare_buf_fun)(arc_buf_t*);

namespace pagecache {
void remove_arc_read_mapping(hashkey& key, mmu::hw_ptep<0> ptep);
}

// The fake callbacks run with arc_read_lock held, where a page fault on the
// test's own code, read from ZFS, could deadlock: map the whole test object
// up front.
OSV_ELF_MLOCK_OBJECT();

static int failures;

static void report(bool ok, const char *what)
{
    printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) {
        failures++;
    }
}

static char fake_buf;
static arc_buf_t* const ab = reinterpret_cast<arc_buf_t*>(&fake_buf);
static void (*real_share)(arc_buf_t*);
static void (*real_unshare)(arc_buf_t*);
static int shares, unshares;

// Count the calls for the fake buffer, and pass on any other call, which
// can only come from real ZFS activity during the test.
static void count_share(arc_buf_t* b)
{
    if (b == ab) {
        shares++;
    } else if (real_share) {
        real_share(b);
    }
}

static void count_unshare(arc_buf_t* b)
{
    if (b == ab) {
        unshares++;
    } else if (real_unshare) {
        real_unshare(b);
    }
}

int main()
{
    alignas(4096) static char page[4096];
    // A device number no file system uses, so the key matches no real page.
    pagecache::hashkey key {dev_t(0x7e57000000000001ULL), 1, 0};

    real_share = arc_share_buf_fun;
    real_unshare = arc_unshare_buf_fun;
    arc_share_buf_fun = count_share;
    arc_unshare_buf_fun = count_unshare;

    // The first thread to read the page maps it; the second maps it again.
    pagecache::map_arc_buf(&key, ab, page);
    pagecache::map_arc_buf(&key, ab, page);
    report(shares == 1, "the buffer is shared once");

    // The last mapping of the cached page goes away (the page records no
    // mapping, so any PTE pointer will do), which drops the page.  Nothing
    // else holds the buffer now, so it must be unshared.
    mmu::pt_element<0> pte = mmu::make_empty_pte<0>();
    pagecache::remove_arc_read_mapping(key, mmu::hw_ptep<0>::force(&pte));
    report(unshares == 1, "the buffer is unshared when its cached page is dropped");

    // What the ARC does when it destroys the buffer: forget every page
    // still registered with it.
    pagecache::unmap_arc_buf(ab);

    arc_share_buf_fun = real_share;
    arc_unshare_buf_fun = real_unshare;

    printf("SUMMARY: %d failures\n", failures);
    return failures ? 1 : 0;
}
