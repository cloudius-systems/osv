/*
 * Copyright (C) 2026 Greg Burd
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

// A malloc() made while a page fault is being handled must not wait for
// vma_list_mutex.  vm_fault() holds that lock for read while a file mapping
// reads its page, and the file system may allocate memory to do so: a ZFS
// ARC buffer, or a page-cache hash table that grows.  So the allocation must
// not take the lock for write, whether the faulting thread makes it or a
// thread the fault waits for does.  The test maps a file whose read() makes
// such an allocation, and touches the mapping:
//
// - "huge": the faulting thread itself allocates 4 MiB, a block of 2 MiB or
//   more that need not be physically contiguous;
// - "fragmented": the free memory is first fragmented so that no free range
//   has 64 pages or more, and read() then waits for a helper thread that
//   allocates 128 KiB (33 pages with malloc()'s header page).
//
// After each, the test allocates, writes, checks and frees many blocks of
// the same size (in the fragmented memory for the second case), which must
// neither lose memory nor keep taking new addresses.
//
// A deadlock leaves the faulting thread waiting forever, so a watchdog
// reports the case that did not finish and aborts.  With an argument, only
// that case runs.

#include <osv/mempool.hh>
#include <osv/contiguous_alloc.hh>
#include <osv/fcntl.h>
#include <osv/file.h>
#include <osv/kernel_config_memory_debug.h>
#include <osv/mmu.hh>
#include <osv/uio.h>
#include <fs/fs.hh>

#include <sys/mman.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

static int failures;

static void check(bool ok, const char *what)
{
    printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    fflush(stdout);
    if (!ok) {
        failures++;
    }
}

// The case running now, for the watchdog's report.
static std::atomic<const char *> running{nullptr};

// A file of npages pages whose read() calls alloc() once per call, then
// fills the buffer with a byte derived from the page offset.  mmap() of it
// gets a default_file_mmap() vma, so a fault on the mapping calls read()
// with vma_list_mutex held for read.
struct alloc_in_read_file : public special_file {
    alloc_in_read_file(size_t npages, std::function<void ()> alloc)
        : special_file(FREAD, DTYPE_UNSPEC), npages(npages), alloc(alloc) { }
    size_t npages;
    std::function<void ()> alloc;
    std::atomic<unsigned> reads{0};

    virtual int read(struct uio *uio, int flags) override {
        alloc();
        reads++;
        while (uio->uio_resid > 0) {
            char c = 'a' + (uio->uio_offset / mmu::page_size) % 26;
            iovec *iov = uio->uio_iov;
            size_t n = std::min(iov->iov_len, size_t(uio->uio_resid));
            memset(iov->iov_base, c, n);
            uio->uio_offset += n;
            uio->uio_resid -= n;
            uio->uio_iov++;
            uio->uio_iovcnt--;
        }
        return 0;
    }
    virtual int stat(struct stat *st) override {
        special_file::stat(st);
        st->st_mode = S_IFREG | 0400;
        st->st_size = npages * mmu::page_size;
        return 0;
    }
    virtual std::unique_ptr<mmu::file_vma> mmap(addr_range range, unsigned flags,
                                                unsigned perm, off_t offset) override {
        return mmu::default_file_mmap(this, range, flags, perm, offset);
    }
    virtual int close() override { return 0; }
};

// Map the file and read one byte of each page, which faults each page in.
// Return the number of pages that read back wrong.
static size_t touch_pages(alloc_in_read_file *f)
{
    size_t len = f->npages * mmu::page_size;
    auto m = static_cast<volatile char *>(mmu::map_file(nullptr, len, 0, mmu::perm_read,
                                                        fileref(f), 0));
    size_t bad = 0;
    for (size_t i = 0; i < f->npages; i++) {
        if (m[i * mmu::page_size] != char('a' + i % 26)) {
            bad++;
        }
    }
    mmu::munmap(const_cast<char *>(m), len);
    return bad;
}

// Allocate, write, check and free a block of the given size, rounds times.
// The blocks must not lose memory and must reuse a few addresses rather
// than take new ones.
static void churn(const char *name, size_t size, int rounds)
{
    size_t before = memory::stats::free();
    size_t bad = 0, failed = 0;
    std::vector<char *> addrs;
    addrs.reserve(rounds);
    for (int i = 0; i < rounds; i++) {
        auto p = static_cast<char *>(malloc(size));
        if (!p) {
            failed++;
            continue;
        }
        if (std::find(addrs.begin(), addrs.end(), p) == addrs.end()) {
            addrs.push_back(p);
        }
        memset(p, i, size);
        for (size_t off = 0; off < size; off += 512) {
            bad += p[off] != char(i);
        }
        free(p);
    }
    size_t after = memory::stats::free();
    printf("%s: churn free %zu -> %zu KB, %zu addresses\n",
           name, before >> 10, after >> 10, addrs.size());
    fflush(stdout);
    // The per-CPU page pools can keep a few MiB of the freed pages.  The
    // debug allocator never reuses an address, by design.
    bool reused = CONF_memory_debug || addrs.size() <= 16;
    char what[100];
    snprintf(what, sizeof what, "%s: %d rounds of malloc(%zu KiB), write, check, free",
             name, rounds, size >> 10);
    check(bad == 0 && failed == 0 && after + (16 << 20) >= before && reused, what);
}

static void test_huge()
{
    running = "huge";
    const size_t block = 4 << 20;
    std::atomic<unsigned> failed_allocs{0};
    fileref ref = make_file<alloc_in_read_file>(4, [&] {
        // Write each page, so the block is really there.
        auto p = static_cast<volatile char *>(malloc(block));
        if (!p) {
            failed_allocs++;
            return;
        }
        for (size_t off = 0; off < block; off += mmu::page_size) {
            p[off] = 1;
        }
        free(const_cast<char *>(p));
    });
    auto f = static_cast<alloc_in_read_file *>(ref.get());
    size_t bad = touch_pages(f);
    check(f->reads == 4 && failed_allocs == 0 && bad == 0,
          "huge: 4 MiB malloc() inside a page fault");
    churn("huge", block, 200);
}

// Fragment the free page ranges: take physically contiguous ranges of
// chunk pages until none is left, and free all but the first and last page
// of each.  Afterwards no free range has chunk pages or more.  Return the
// pages kept, which unfragment() gives back.
static std::vector<char *> fragment(size_t chunk)
{
    std::vector<char *> kept;
    // Reserve the vector first, so that it does not grow (and allocate a
    // large block) while memory is fragmented.
    kept.reserve(memory::stats::free() / (chunk * mmu::page_size) + 1);
    while (kept.size() < kept.capacity()) {
        auto p = static_cast<char *>(memory::alloc_phys_contiguous_aligned(
                (chunk - 1) * mmu::page_size, mmu::page_size, false));
        if (!p) {
            break;
        }
        memory::free_huge_page(p, (chunk - 2) * mmu::page_size);
        kept.push_back(p);
    }
    return kept;
}

static void unfragment(std::vector<char *>& kept, size_t chunk)
{
    for (auto p : kept) {
        memory::free_huge_page(p + (chunk - 2) * mmu::page_size, mmu::page_size);
        memory::free_huge_page(p - mmu::page_size, mmu::page_size);
    }
}

static void test_fragmented()
{
    running = "fragmented";
    const size_t block = 128 * 1024;
    const size_t chunk = 64;

    // A helper thread allocates for the fault, as a ZFS I/O completion
    // thread does when it fills a buffer that a fault waits for.  It is
    // started before the memory is fragmented, so that its stack is not
    // the allocation that fails.
    std::mutex mtx;
    std::condition_variable cv;
    bool want = false, got = false, stop = false;
    unsigned failed_allocs = 0;
    std::thread helper([&] {
        std::unique_lock<std::mutex> lk(mtx);
        while (true) {
            cv.wait(lk, [&] { return want || stop; });
            if (stop) {
                return;
            }
            want = false;
            lk.unlock();
            auto p = static_cast<char *>(malloc(block));
            if (p) {
                memset(p, 0x5a, block);
                free(p);
            }
            lk.lock();
            failed_allocs += !p;
            got = true;
            cv.notify_all();
        }
    });
    fileref ref = make_file<alloc_in_read_file>(32, [&] {
        std::unique_lock<std::mutex> lk(mtx);
        want = true;
        got = false;
        cv.notify_all();
        cv.wait(lk, [&] { return got; });
    });
    auto f = static_cast<alloc_in_read_file *>(ref.get());

    std::vector<char *> kept = fragment(chunk);
    printf("fragmented: kept %zu chunks of %zu pages, %zu MB free\n",
           kept.size(), chunk, memory::stats::free() >> 20);
    fflush(stdout);
    size_t bad = touch_pages(f);
    check(f->reads == 32 && failed_allocs == 0 && bad == 0,
          "fragmented: 128 KiB malloc() for a page fault, in another thread");
    // Blocks of this size cannot be contiguous in this memory, so the
    // churn runs their free path too.
    churn("fragmented", block, 2000);
    unfragment(kept, chunk);

    {
        std::lock_guard<std::mutex> lk(mtx);
        stop = true;
        cv.notify_all();
    }
    helper.join();
}

int main(int argc, char **argv)
{
    std::atomic<bool> done{false};
    std::thread watchdog([&] {
        for (int i = 0; i < 300 && !done; i++) {
            usleep(100000);
        }
        if (!done) {
            printf("FAIL: case %s still running after 30 seconds: deadlock\n",
                   running.load());
            fflush(stdout);
            abort();
        }
    });

    const char *only = argc > 1 ? argv[1] : nullptr;
    if (!only || !strcmp(only, "huge")) {
        test_huge();
    }
    if (!only || !strcmp(only, "fragmented")) {
        test_fragmented();
    }
    done = true;
    watchdog.join();
    printf("SUMMARY: %d failures\n", failures);
    return failures ? 1 : 0;
}
