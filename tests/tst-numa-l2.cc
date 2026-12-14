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

int main()
{
    if (!numa::available() || numa::nr_nodes() < 2) {
        printf("SKIP: %u NUMA node(s)\n", numa::nr_nodes());
        return 0;
    }
    int failures = 0;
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
        printf("numa-l2: %d CPU(s) below 90%% local\n", failures);
        return 1;
    }
    printf("numa-l2 PASSED\n");
    return 0;
}
