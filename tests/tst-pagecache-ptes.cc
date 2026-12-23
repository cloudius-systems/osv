/*
 * Copyright (C) 2026 Greg Burd
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 *
 * Regression test: the page cache's record of the PTEs that map a cached
 * file page must match the page tables, and munmap() must never free a page
 * the page cache owns.
 *
 * Case A: a read fault on a MAP_PRIVATE mapping of a page that is in the
 * write cache maps the write-cache page and records the PTE.  A later write
 * fault gives the mapping a private copy.  If the record were kept, evicting
 * the write-cache page would clear the PTE of the private copy: its writes
 * would be lost, and the next read would come from the file.
 *
 * Cases B and C (legacy BSD ZFS only, where a read fault maps the ARC buffer
 * itself): munmap() reads a PTE and then calls pagecache::release(), which
 * clears it and looks the page up in the ARC read cache.  A ZFS drop of the
 * ARC buffer (here from ftruncate(); the ARC evicting it does the same)
 * clears the recorded PTEs and forgets the page without the vma lock, so it
 * can run inside that window.  If release() then reported the ARC page as a
 * private page, munmap() would free memory that belongs to the ARC.  Case B
 * makes the drop happen before release() clears the PTE, case C after.
 */

#include <sys/mman.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <osv/dentry.h>
#include <osv/elf.hh>
#include <osv/file.h>
#include <osv/mempool.hh>
#include <osv/mmu.hh>
#include <osv/pagecache.hh>
#include <osv/sched.hh>
#include <osv/trace-count.hh>
#include <osv/vnode.h>

// While a helper thread holds the vma lock for munmap(), this thread must not
// take a page fault: map the whole test object up front.
OSV_ELF_MLOCK_OBJECT();

static int failures;
static const size_t PG = 4096;

static void report(bool ok, const char *what)
{
    printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) {
        failures++;
    }
}

static int make_file(const char *path, char fill, int npages)
{
    int fd = open(path, O_CREAT | O_TRUNC | O_RDWR, 0644);
    if (fd < 0) {
        perror("open");
        exit(1);
    }
    char buf[PG];
    for (int i = 0; i < npages; i++) {
        memset(buf, fill, PG);
        if (write(fd, buf, PG) != (ssize_t)PG) {
            perror("write");
            exit(1);
        }
    }
    fsync(fd);
    return fd;
}

static char pread_byte(int fd, off_t off)
{
    char c = 0;
    if (pread(fd, &c, 1, off) != 1) {
        perror("pread");
    }
    return c;
}

// Evict every page now in the write cache: the cache keeps
// max(physical pages / 100, 100) pages and drops the oldest when it grows past
// that, so faulting more than that many new MAP_SHARED pages pushes out every
// older one.
static void evict_write_cache(const char *path)
{
    size_t npages = std::max(sysconf(_SC_PHYS_PAGES) / 100, 100L) + 400;
    int fd = open(path, O_CREAT | O_TRUNC | O_RDWR, 0644);
    if (fd < 0 || ftruncate(fd, npages * PG) != 0) {
        perror("filler");
        exit(1);
    }
    char *s = (char *)mmap(nullptr, npages * PG, PROT_READ | PROT_WRITE,
                           MAP_SHARED, fd, 0);
    if (s == MAP_FAILED) {
        perror("mmap filler");
        exit(1);
    }
    for (size_t i = 0; i < npages; i++) {
        s[i * PG] = 'f';
    }
    munmap(s, npages * PG);
    close(fd);
    unlink(path);
}

static void case_a()
{
    const char *path = "/tmp/pagecache-ptes-a";
    int fd = make_file(path, 'a', 4);

    // Put page 0 in the write cache with a MAP_SHARED write fault.
    char *s = (char *)mmap(nullptr, PG, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (s == MAP_FAILED) {
        perror("mmap shared");
        exit(1);
    }
    s[0] = 'S';
    munmap(s, PG);

    // Read fault (maps the write-cache page), then write fault (private copy).
    char *p = (char *)mmap(nullptr, 4 * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    if (p == MAP_FAILED) {
        perror("mmap private");
        exit(1);
    }
    volatile char sink = p[0];
    (void)sink;
    p[0] = 'W';
    p[1] = 'X';

    evict_write_cache("/tmp/pagecache-ptes-filler");
    report(p[0] == 'W' && p[1] == 'X',
           "A: private copy of a write-cache page survives its eviction");
    report(pread_byte(fd, 0) == 'S', "A: the file keeps the MAP_SHARED store");
    munmap(p, 4 * PG);
    close(fd);
    unlink(path);
}

// Legacy BSD ZFS marks its device ids (fs/vfs/vfs_id.h's ZFS_ID); the page
// cache maps ARC buffers only for such files.
static bool on_bsd_zfs(int fd)
{
    struct stat st;
    fstat(fd, &st);
    return (st.st_dev & (0xffULL << 56)) == (6ULL << 56);
}

static bool pte_present(void *va)
{
    struct visitor : mmu::virt_pte_visitor {
        bool present = false;
        void pte(mmu::pt_element<0> pte) override { present = !pte.empty(); }
        void pte(mmu::pt_element<1> pte) override { present = !pte.empty(); }
    } v;
    mmu::virt_visit_pte_rcu(reinterpret_cast<uintptr_t>(va), v);
    return v.present;
}

// The window the drop lands in: before release() clears the PTE (B, release()
// waits for the vnode lock in fp->stat()), or after it (C, release() waits for
// the write-cache lock, held by a writeback blocked on another file's vnode).
enum class window { before_clear, after_clear };

static void race_munmap_with_drop(window w)
{
    const char *path = "/tmp/pagecache-ptes-zfs";
    const char *path2 = "/tmp/pagecache-ptes-zfs2";
    bool before = w == window::before_clear;
    const char *name = before ? "B" : "C";
    int fd = make_file(path, 'z', 32);
    sync();
    char *p = (char *)mmap(nullptr, PG, PROT_READ, MAP_PRIVATE, fd, 0);
    if (p == MAP_FAILED) {
        perror("mmap private");
        exit(1);
    }
    volatile char sink = p[0];  // maps the ARC buffer, records the PTE
    (void)sink;
    void *arc_page = mmu::phys_to_virt(mmu::virt_to_phys(p));
    if (*(volatile char *)arc_page != 'z') {
        printf("SKIP: %s: the read fault did not map the file's data\n", name);
        munmap(p, PG);
        close(fd);
        unlink(path);
        return;
    }

    struct file *fp;
    fget(fd, &fp);
    struct vnode *vp = fp->f_dentry->d_vnode;

    // For C, a writeback that holds write_lock and waits for vp2.
    int fd2 = -1;
    struct vnode *vp2 = nullptr;
    struct file *fp2 = nullptr;
    char *s2 = nullptr;
    sched::thread *wb = nullptr;
    std::atomic<bool> wb_done{false};
    if (!before) {
        fd2 = make_file(path2, 'y', 1);
        s2 = (char *)mmap(nullptr, PG, PROT_READ | PROT_WRITE, MAP_SHARED, fd2, 0);
        s2[0] = 'D';  // a dirty write-cache page of file 2
        fget(fd2, &fp2);
        vp2 = fp2->f_dentry->d_vnode;
        vn_lock(vp2);
        wb = sched::thread::make([&] {
            pagecache::writeback_all();
            wb_done = true;
        });
        wb->start();
        usleep(200000);
        report(!wb_done.load(), "C: a writeback holds the write-cache lock");
    }

    // Count ARC buffer drops that unmap page-cache pages.
    tracepoint_counter drops(*[] {
        for (auto &tp : tracepoint_base::tp_list) {
            if (!strcmp(tp.name, "unmap_arc_buf")) {
                return &tp;
            }
        }
        abort();
    }());

    // The munmap() thread, pinned so that a page it frees is the next page its
    // CPU's pool hands out.  It first returns a page of its own to that pool,
    // so the pool cannot run dry and refill from the range the ARC buffer just
    // went back to.
    std::atomic<bool> unmapped{false};
    void *next_page = nullptr;
    auto cpu = sched::cpus[0];
    if (before) {
        vn_lock(vp);
    }
    auto t = sched::thread::make([&] {
        memory::free_page(memory::alloc_page());
        munmap(p, PG);
        unmapped = true;
        next_page = memory::alloc_page();
    }, sched::thread::attr().pin(cpu));
    t->start();

    if (before) {
        // Give munmap() time to read the PTE and block on the vnode lock.
        usleep(200000);
        report(pte_present(p) && !unmapped.load(), "B: munmap() waits in release()");
    } else {
        // Wait until munmap() has cleared the PTE and waits for write_lock.
        for (int i = 0; i < 2000 && pte_present(p); i++) {
            usleep(1000);
        }
        report(!pte_present(p) && !unmapped.load(), "C: munmap() waits in release()");
    }

    // Drop the ARC buffer: truncation evicts the file's dbufs.
    ftruncate(fd, 0);
    bool dropped = drops.read() > 0;

    if (before) {
        vn_unlock(vp);
    } else {
        vn_unlock(vp2);
        wb->join();
        delete wb;
    }
    t->join();
    delete t;

    if (!dropped) {
        printf("SKIP: %s: ftruncate() did not drop the ARC buffer\n", name);
    } else {
        report(next_page != arc_page,
               before ? "B: munmap() does not free an ARC page dropped before release()"
                      : "C: munmap() does not free an ARC page dropped inside release()");
    }
    if (next_page != arc_page) {
        memory::free_page(next_page);
    }
    // Otherwise the ARC still owns the page that munmap() freed; leak it
    // rather than free it twice.
    fdrop(fp);
    close(fd);
    unlink(path);
    if (fp2) {
        munmap(s2, PG);
        fdrop(fp2);
        close(fd2);
        unlink(path2);
    }
}

int main()
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    printf("=== tst-pagecache-ptes ===\n");
    case_a();

    int fd = make_file("/tmp/pagecache-ptes-probe", 'p', 1);
    bool bsd_zfs = on_bsd_zfs(fd);
    close(fd);
    unlink("/tmp/pagecache-ptes-probe");
    if (bsd_zfs) {
        race_munmap_with_drop(window::before_clear);
        race_munmap_with_drop(window::after_clear);
    } else {
        printf("SKIP: B, C: /tmp is not on BSD ZFS\n");
    }
    printf("SUMMARY: %d failures\n", failures);
    return failures ? 1 : 0;
}
