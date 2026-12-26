/*
 * Copyright (C) 2026 Nadav Har'El
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

// Regression test for pagecache::arc_hashkey's operator==.  The page-access
// scanner collects the keys of the ARC buffers whose mapped pages were
// accessed in an unordered_set, and then tells the ARC about each of them.
// operator== used to return the result of memcmp() as is, so equal keys
// compared unequal and different keys compared equal, and with libstdc++
// the set dropped most of the keys put into it.

#include <cstdint>
#include <cstdio>
#include <unordered_set>

#include <osv/pagecache.hh>

using pagecache::arc_hashkey;

static int failures;

static void report(bool ok, const char *what)
{
    printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) {
        failures++;
    }
}

// The same hash as core/pagecache.cc gives arc_hashkey.
struct arc_hashkey_hash {
    size_t operator()(const arc_hashkey& key) const noexcept {
        std::hash<uint64_t> h;
        return h(key.key[0]) ^ h(key.key[1]) ^ h(key.key[2]) ^ h(key.key[3]);
    }
};

int main()
{
    arc_hashkey a {{1, 2, 3, 4}};
    arc_hashkey b = a;
    arc_hashkey c {{1, 2, 3, 5}};
    report(a == b, "equal keys compare equal");
    report(!(a == c), "different keys compare unequal");

    // What the scanner does: collect the keys of the accessed buffers.  The
    // words are a pool's guid, a block address and a birth txg.
    std::unordered_set<arc_hashkey, arc_hashkey_hash> accessed;
    for (uint64_t i = 0; i < 1000; i++) {
        accessed.emplace(arc_hashkey{{0x1234567890abcdefULL, 0, 0x1000 + i * 0x100, 7}});
    }
    printf("1000 different keys: the set holds %zu\n", accessed.size());
    report(accessed.size() == 1000, "a set keeps 1000 different keys");
    accessed.clear();
    for (int i = 0; i < 5; i++) {
        accessed.emplace(a);
    }
    printf("one key added 5 times: the set holds %zu\n", accessed.size());
    report(accessed.size() == 1, "a set keeps one copy of a key added 5 times");

    printf("SUMMARY: %d failures\n", failures);
    return failures ? 1 : 0;
}
