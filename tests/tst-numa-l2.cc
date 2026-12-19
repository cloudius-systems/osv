/*
 * Copyright (C) 2026 Greg Burd
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

// Verifies that a CPU's page and small-malloc allocations come from its own
// NUMA node.  On each CPU in turn, a thread pinned there allocates pages with
// memory::alloc_page() and small chunks with malloc(), maps each one to its
// node with numa::node_of_phys(), and reports the local fraction.  Every CPU
// must see at least 90% local memory.  On a single node the test prints SKIP.
// scripts/tests/test_numa_l2.py boots it on this two-node guest:
//
//   scripts/run.py -c 4 -m 2G --pass-args "-object memory-backend-ram,id=m0,size=1G
//     -numa node,nodeid=0,cpus=0-1,memdev=m0 -object memory-backend-ram,id=m1,size=1G
//     -numa node,nodeid=1,cpus=2-3,memdev=m1" -e /tests/tst-numa-l2.so

#include <osv/pagealloc.hh>
#include <osv/numa.hh>
#include <osv/mmu.hh>
#include <osv/sched.hh>

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

// Enough pages that the few the CPU's page cache held before the test (at
// most CONF_memory_l1_pool_size, 512 by default) cannot reach 10% of them.
static constexpr int nr_pages = 16384;
static constexpr int nr_chunks = 16384;
static constexpr size_t chunk_size = 512;

struct result {
    int pages_local = 0;
    int chunks_local = 0;
};

static bool is_local(void* p, unsigned node)
{
    return numa::node_of_phys(mmu::virt_to_phys(p)) == int(node);
}

// Allocate on the calling CPU, count what lies on `node`, then free it all.
static result measure(unsigned node)
{
    result r;
    std::vector<void*> pages(nr_pages);
    for (auto& p : pages) {
        p = memory::alloc_page();
        assert(p);
        r.pages_local += is_local(p, node);
    }
    std::vector<void*> chunks(nr_chunks);
    for (auto& c : chunks) {
        c = malloc(chunk_size);
        assert(c);
        r.chunks_local += is_local(c, node);
    }
    for (auto c : chunks) {
        free(c);
    }
    for (auto p : pages) {
        memory::free_page(p);
    }
    return r;
}

// A node-local page should come from the node's smallest free range, as
// alloc_page() would take it, not from a large range that alloc_huge_page()
// may need later.  Punch single-page holes into a huge page, so that the
// node has small free ranges, and check that alloc_page_on_node() fills
// those holes rather than carve a page from a larger range.
static bool fill_holes()
{
    constexpr size_t huge = mmu::huge_page_size;
    constexpr int nr_holes = 16;
    char* block = static_cast<char*>(memory::alloc_huge_page(huge));
    assert(block);
    int node = numa::node_of_phys(mmu::virt_to_phys(block));
    std::vector<char*> holes;
    for (int i = 0; i < nr_holes; i++) {
        char* hole = block + (2 * i + 1) * mmu::page_size;
        assert(numa::node_of_phys(mmu::virt_to_phys(hole)) == node);
        holes.push_back(hole);
        memory::free_huge_page(hole, mmu::page_size);
    }
    int filled = 0;
    std::vector<void*> pages;
    for (int i = 0; i < nr_holes; i++) {
        void* p = memory::alloc_page_on_node(node);
        assert(p);
        pages.push_back(p);
        for (auto hole : holes) {
            filled += p == hole;
        }
    }
    printf("node %d: %d of %d single-page holes filled\n", node, filled, nr_holes);
    // Give every page straight back to the free ranges, not to this CPU's
    // page pool, so that the huge page coalesces again.
    for (auto p : pages) {
        memory::free_huge_page(p, mmu::page_size);
    }
    for (int i = 0; i < nr_holes; i++) {
        memory::free_huge_page(block + 2 * i * mmu::page_size, mmu::page_size);
    }
    memory::free_huge_page(block + 2 * nr_holes * mmu::page_size,
                           huge - 2 * nr_holes * mmu::page_size);
    return filled * 2 > nr_holes;
}

// A node pool that refills or gives pages back meanwhile can take the holes
// first, or free smaller ranges in front of them, so try a few times.
// Carving from the larger ranges instead fills no hole at all.
static bool small_ranges_first()
{
    for (int trial = 0; trial < 5; trial++) {
        if (fill_holes()) {
            return true;
        }
    }
    return false;
}

// The "global l2" line of /sys/osv/memory/pools must count the per-node
// pools, which hold the L2 batches on a multi-node machine.
static bool global_l2_line_counts_node_pools()
{
    FILE* f = fopen("/sys/osv/memory/pools", "r");
    assert(f);
    char line[128];
    unsigned max = 0, lo = 0, hi = 0, nr = 0;
    bool found = false;
    while (fgets(line, sizeof(line), f)) {
        printf("pools: %s", line);
        found |= sscanf(line, "global l2 (in batches) %u %u %u %u",
                        &max, &lo, &hi, &nr) == 4;
    }
    fclose(f);
    return found && nr > 0;
}

int main()
{
    if (!numa::available() || numa::nr_nodes() < 2) {
        printf("SKIP: %u NUMA node(s)\n", numa::nr_nodes());
        return 0;
    }
    int failures = 0;
    if (!small_ranges_first()) {
        printf("node-local pages taken from a larger free range FAIL\n");
        failures++;
    }
    if (!global_l2_line_counts_node_pools()) {
        printf("global l2 shows no batches FAIL\n");
        failures++;
    }
    for (auto* c : sched::cpus) {
        if (!numa::cpu_node_known(c->id)) {
            continue;
        }
        unsigned node = numa::node_of_cpu(c->id);
        result r;
        auto* t = sched::thread::make([&] { r = measure(node); },
                                      sched::thread::attr().pin(c));
        t->start();
        t->join();
        delete t;
        bool ok = r.pages_local * 10 >= nr_pages * 9 &&
                  r.chunks_local * 10 >= nr_chunks * 9;
        printf("cpu %u node %u: pages %d/%d local, malloc %d/%d local%s\n",
               c->id, node, r.pages_local, nr_pages, r.chunks_local, nr_chunks,
               ok ? "" : " FAIL");
        failures += !ok;
    }
    if (failures) {
        printf("numa-l2: %d check(s) failed\n", failures);
        return 1;
    }
    printf("numa-l2 PASSED\n");
    return 0;
}
