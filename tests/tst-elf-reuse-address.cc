/*
 * Copyright (C) 2026 Nadav Har'El
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

// Loads and unloads a library 20 times, and checks that no load is placed
// over a mapping that existed before. Each object used to be placed after
// the previous one, never reusing an unloaded object's addresses, and its
// segments replaced whatever was mapped there - other programs' objects,
// thread stacks. libelf_big_bss.so has 1 TB of .bss, so these 20 loads use
// as many addresses as millions of loads of an ordinary library.

#include <dlfcn.h>
#include <cstdio>
#include <cstdlib>
#include <utility>
#include <vector>

static std::vector<std::pair<unsigned long, unsigned long>> read_maps()
{
    std::vector<std::pair<unsigned long, unsigned long>> ret;
    FILE *f = fopen("/proc/self/maps", "r");
    if (!f) {
        perror("fopen /proc/self/maps");
        exit(1);
    }
    unsigned long start, end;
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        if (sscanf(line, "%lx-%lx", &start, &end) == 2) {
            ret.emplace_back(start, end);
        }
    }
    fclose(f);
    return ret;
}

int main()
{
    const unsigned long lib_size = 1UL << 40;
    auto maps = read_maps();
    for (int i = 0; i < 20; i++) {
        void *h = dlopen("/tests/libelf_big_bss.so", RTLD_NOW);
        if (!h) {
            printf("FAIL: dlopen: %s\n", dlerror());
            return 1;
        }
        Dl_info info;
        if (!dladdr(dlsym(h, "libelf_big_bss_marker"), &info)) {
            printf("FAIL: dladdr\n");
            return 1;
        }
        // Check that the library is not mapped over any earlier mapping.
        auto base = reinterpret_cast<unsigned long>(info.dli_fbase);
        for (auto& m : maps) {
            if (base < m.second && m.first < base + lib_size) {
                printf("FAIL: load %d at 0x%lx is over the mapping 0x%lx-0x%lx\n",
                       i, base, m.first, m.second);
                return 1;
            }
        }
        printf("load %d at 0x%lx\n", i, base);
        dlclose(h);
    }
    printf("PASS\n");
    return 0;
}
