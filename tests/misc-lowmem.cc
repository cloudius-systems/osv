/*
 * Copyright (C) 2026 Yutaka Matsubara
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

// Run out of memory while a cache could still give enough of it back, and
// check that the reclaimer gets that memory instead of aborting with "Out of
// memory".  An abort ends the guest, so scripts/tests/test_lowmem.py runs each
// mode in its own boot.  Modes:
//   late-waiter  a thread starts to wait for memory during a soft reclaim
//                pass; the cache only gives memory back in a hard pass.
//   fragmented   a hard pass frees 8 MiB, but in 8 KiB pieces, while a
//                thread waits for free memory to be back at the minimum.
//   create       write the file that "prefetched" reads (ZFS root only).
//   prefetched   the memory to give back is in ZFS buffers that were
//                prefetched less than a second ago.
//   delete       remove the file.

#include <fcntl.h>
#include <link.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <string>
#include <thread>

#include <osv/mempool.hh>
#include <osv/sched.hh>

using namespace std::chrono_literals;

// Resolve all symbols when the program is loaded.  This is
// OSV_ELF_MLOCK_OBJECT(); osv/elf.hh cannot be included together with link.h.
asm(".pushsection .note.osv-mlock, \"a\"; .long 0, 0, 0; .popsection");

static constexpr size_t KB = 1 << 10, MB = 1 << 20;
// min_emergency_pool_size in core/mempool.cc: below this much free memory,
// allocations wait for the reclaimer.
static constexpr size_t minimum = 4 * MB;

// The reclaimer thread runs code of this program (test_cache below).  Write to
// each page, so that the program runs from private copies: a page of the file
// could be dropped from the page cache, and reading it again needs memory.
static int copy_program(struct dl_phdr_info *info, size_t, void *)
{
    static constexpr uintptr_t page = 4 * KB;
    auto self = reinterpret_cast<uintptr_t>(&copy_program);
    bool found = false;
    for (int i = 0; i < info->dlpi_phnum; i++) {
        auto &ph = info->dlpi_phdr[i];
        auto start = info->dlpi_addr + ph.p_vaddr;
        found |= ph.p_type == PT_LOAD && self >= start && self < start + ph.p_memsz;
    }
    if (!found) {
        return 0;
    }
    for (int i = 0; i < info->dlpi_phnum; i++) {
        auto &ph = info->dlpi_phdr[i];
        if (ph.p_type != PT_LOAD) {
            continue;
        }
        auto start = (info->dlpi_addr + ph.p_vaddr) & ~(page - 1);
        auto end = info->dlpi_addr + ph.p_vaddr + ph.p_memsz;
        if (mprotect(reinterpret_cast<void *>(start), end - start,
                     PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
            perror("mprotect");
            exit(1);
        }
        for (auto a = start; a < end; a += page) {
            auto p = reinterpret_cast<volatile char *>(a);
            *p = *p;
        }
        __builtin___clear_cache(reinterpret_cast<char *>(start),
                                reinterpret_cast<char *>(end));
    }
    return 1;
}

// Blocks of this size come straight from the free page ranges, not from a
// pool or a per-CPU page cache.
struct block {
    block *next;
};

static block *new_block(size_t size)
{
    auto b = static_cast<block *>(malloc(size));
    if (!b) {
        printf("lowmem: malloc failed\n");
        exit(1);
    }
    return b;
}

static void push(block *&list, block *b)
{
    b->next = list;
    list = b;
}

static void free_list(block *&list)
{
    while (list) {
        auto b = list;
        list = b->next;
        free(b);
    }
}

static block *used;

// Allocate until less than `level` bytes are free.
static void use_memory_until(size_t level)
{
    while (memory::stats::free() >= level) {
        push(used, new_block(60 * KB));
    }
}

// Take a large piece, so that the shortfall is larger than any free range.
static void *drop_below_minimum()
{
    use_memory_until(minimum + 256 * KB);
    return memory::alloc_phys_contiguous_aligned(2816 * KB, 4 * KB);
}

class test_cache : public memory::shrinker {
public:
    explicit test_cache(bool late_waiter)
        : shrinker("test"), _late_waiter(late_waiter),
          _user(sched::thread::current()) {}

    // Runs on the reclaimer thread, which has a one-page stack.
    size_t request_memory(size_t n, bool hard) override {
        if (hard) {
            auto before = memory::stats::free();
            free_list(held);
            hard_passes++;
            return memory::stats::free() - before;
        }
        // Let the soft pass last until the test thread waits for memory.
        if (_late_waiter) {
            running = true;
            for (int i = 0; i < 5000 && armed && !(dropped &&
                    _user->get_status() == sched::thread::status::waiting); i++) {
                in_soft_pass = true;
                sched::thread::sleep(1ms);
            }
            running = false;
        }
        return 0;
    }

    // After this, the reclaimer thread does not look at the test thread.
    void disarm() {
        armed = false;
        while (running) {
            sched::thread::sleep(1ms);
        }
    }

    block *held = nullptr;
    std::atomic<bool> armed{false}, in_soft_pass{false}, dropped{false};
    std::atomic<bool> running{false};
    std::atomic<int> hard_passes{0};
private:
    bool _late_waiter;
    sched::thread *_user;
};

static int test_reclaim(bool late_waiter)
{
    // The guest runs only this program, so the shrinker is never removed.
    auto cache = new test_cache(late_waiter);
    block *keep = nullptr;
    if (late_waiter) {
        for (int i = 0; i < 16; i++) {
            push(cache->held, new_block(MB - 4 * KB));
        }
    } else {
        // Two pages each; the neighbours of a held block stay in use.
        for (size_t size = 0; size < 8 * MB; size += 8 * KB) {
            push(cache->held, new_block(8000));
            push(keep, new_block(8000));
        }
    }
    cache->armed = true;
    if (late_waiter) {
        // The reclaimer starts when less than a tenth of the memory is free.
        use_memory_until(memory::stats::total() / 10 - 256 * KB);
        for (int i = 0; i < 5000 && !cache->in_soft_pass; i++) {
            sched::thread::sleep(1ms);
        }
        if (!cache->in_soft_pass) {
            printf("lowmem: no soft pass, nothing was tested\n");
            return 1;
        }
    }
    auto large = drop_below_minimum();
    if (!late_waiter) {
        // Let the soft pass that this started finish.
        sched::thread::sleep(200ms);
    }
    printf("lowmem: %zu KB free, the next allocation waits\n",
           memory::stats::free() / KB);
    cache->dropped = true;
    push(used, new_block(60 * KB));

    cache->disarm();
    int passes = cache->hard_passes;
    memory::free_phys_contiguous_aligned(large);
    free_list(used);
    free_list(keep);
    if (!passes) {
        printf("lowmem: no hard pass, nothing was tested\n");
        return 1;
    }
    printf("lowmem: PASS\n");
    return 0;
}

static const char *path = "/tmp/misc-lowmem.dat";
static constexpr size_t file_size = 48 * MB;
static char buf[128 * KB];

static int create_file()
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        perror("open for write");
        return 1;
    }
    // xorshift output, which no compressor shrinks.
    uint64_t x = 88172645463325252ULL;
    for (size_t off = 0; off < file_size; off += sizeof(buf)) {
        for (size_t i = 0; i < sizeof(buf) / sizeof(x); i++) {
            x ^= x << 13;
            x ^= x >> 7;
            x ^= x << 17;
            reinterpret_cast<uint64_t *>(buf)[i] = x;
        }
        if (write(fd, buf, sizeof(buf)) != (ssize_t)sizeof(buf)) {
            perror("write");
            return 1;
        }
    }
    if (fsync(fd) != 0) {
        perror("fsync");
        return 1;
    }
    close(fd);
    printf("lowmem: created\n");
    return 0;
}

static int test_prefetched()
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        perror("open");
        return 1;
    }
    // Sequential reads make ZFS read ahead, further each time.
    auto before = memory::stats::free();
    auto start = std::chrono::steady_clock::now();
    size_t read_size = 0;
    while (read_size < 2 * MB) {
        if (pread(fd, buf, sizeof(buf), read_size) != (ssize_t)sizeof(buf)) {
            perror("pread");
            return 1;
        }
        read_size += sizeof(buf);
    }
    // Wait until the prefetched blocks have arrived.
    size_t last, now = memory::stats::free();
    do {
        last = now;
        sched::thread::sleep(20ms);
        now = memory::stats::free();
    } while (now < last);
    size_t prefetched = before - now - read_size;
    if (before < now + read_size + 12 * MB) {
        printf("lowmem: only %zu KB prefetched, nothing was tested\n",
               before > now + read_size ? prefetched / KB : 0);
        return 1;
    }

    auto large = drop_below_minimum();
    auto dropped = std::chrono::steady_clock::now();
    printf("lowmem: %zu KB prefetched, %zu KB free, the next allocation waits\n",
           prefetched / KB, memory::stats::free() / KB);
    push(used, new_block(60 * KB));
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        dropped - start).count();
    memory::free_phys_contiguous_aligned(large);
    free_list(used);
    close(fd);
    // The protection of prefetched buffers ends after a second.
    if (ms > 800) {
        printf("lowmem: took %lld ms, nothing was tested\n", (long long)ms);
        return 1;
    }
    printf("lowmem: PASS\n");
    return 0;
}

int main(int argc, char **argv)
{
    setbuf(stdout, nullptr);
    if (dl_iterate_phdr(copy_program, nullptr) != 1) {
        printf("lowmem: program not found\n");
        return 1;
    }
    std::string mode = argc == 2 ? argv[1] : "";
    if (mode == "late-waiter") {
        return test_reclaim(true);
    } else if (mode == "fragmented") {
        return test_reclaim(false);
    } else if (mode == "create") {
        return create_file();
    } else if (mode == "prefetched") {
        return test_prefetched();
    } else if (mode == "delete") {
        if (unlink(path) != 0) {
            perror("unlink");
            return 1;
        }
        printf("lowmem: deleted\n");
        return 0;
    }
    printf("usage: misc-lowmem.so late-waiter|fragmented|create|prefetched|delete\n");
    return 1;
}
