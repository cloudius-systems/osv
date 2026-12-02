/*
 * Copyright (C) 2013 Cloudius Systems, Ltd.
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

// To compile this test on Linux, use:
// g++ -g -pthread -std=c++11 -Wno-pointer-arith tests/tst-mmap.cc

#include "tst-mmap.hh"

#ifdef __OSV__
#include <osv/sched.hh>
#endif

#include <sys/mman.h>
#include <setjmp.h>
#include <string.h>

#include <iostream>
#include <string>
#include <cassert>
#include <cstdlib>
#include <cstdio>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

static sigjmp_buf fault_env;
static int fault_code;
static void *fault_addr;
static int fault_errno;
static void fault_info_handler(int sig, siginfo_t *si, void *unused)
{
    fault_code = si->si_code;
    fault_addr = si->si_addr;
    fault_errno = si->si_errno;
    // Skip the faulting access.
    siglongjmp(fault_env, 1);
}

// Make the access that access() does, and return whether it faulted.
template <typename Access>
static bool faults(Access access)
{
    fault_code = 0;
    fault_addr = nullptr;
    fault_errno = -1;
    if (sigsetjmp(fault_env, 1)) {
        return true;
    }
    access();
    return false;
}

// Check that a SIGSEGV handler gets the address that faulted, not just its
// page, and an si_code that tells a missing mapping (SEGV_MAPERR) from an
// access the mapping doesn't allow (SEGV_ACCERR).
static void test_sigsegv_siginfo()
{
    struct sigaction sa = {}, old;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    sa.sa_sigaction = fault_info_handler;
    assert(sigaction(SIGSEGV, &sa, &old) == 0);

    char *p = (char*) mmap(NULL, 4096, PROT_READ, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
    assert(p != MAP_FAILED);
    // A write to a read-only page that was never touched.
    assert(faults([p] { *(volatile char*)(p + 123) = 1; }));
    assert(fault_code == SEGV_ACCERR);
    assert(fault_addr == p + 123);
    assert(fault_errno == 0);
    // A write to a read-only page that is present.
    (void) *(volatile char*)p;
    assert(faults([p] { *(volatile char*)(p + 456) = 1; }));
    assert(fault_code == SEGV_ACCERR);
    assert(fault_addr == p + 456);
    assert(fault_errno == 0);
    // A read of an address that isn't mapped.
    assert(munmap(p, 4096) == 0);
    assert(faults([p] { (void) *(volatile char*)(p + 789); }));
    assert(fault_code == SEGV_MAPERR);
    assert(fault_addr == p + 789);
    assert(fault_errno == 0);
    // A read through a null pointer: nothing is mapped in the first page.
    assert(faults([] { (void) *(volatile char*)8; }));
    assert(fault_code == SEGV_MAPERR);
    assert(fault_addr == (void*)8);
    assert(fault_errno == 0);

    assert(sigaction(SIGSEGV, &old, NULL) == 0);
}

// Check that a SIGBUS handler for an access beyond the end of a mapped file
// gets si_code BUS_ADRERR and the address that faulted, not just its page.
static void test_sigbus_siginfo()
{
    struct sigaction sa = {}, old;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    sa.sa_sigaction = fault_info_handler;
    assert(sigaction(SIGBUS, &sa, &old) == 0);

    const char *path = "/tmp/tst-mmap-sigbus";
    int fd = open(path, O_CREAT | O_RDWR | O_TRUNC, 0644);
    assert(fd >= 0);
    assert(ftruncate(fd, 100) == 0);
    char *p = (char*) mmap(NULL, 8192, PROT_READ, MAP_SHARED, fd, 0);
    assert(p != MAP_FAILED);
    assert(faults([p] { (void) *(volatile char*)(p + 4096 + 10); }));
    assert(fault_code == BUS_ADRERR);
    assert(fault_addr == p + 4096 + 10);
    assert(fault_errno == 0);
    assert(munmap(p, 8192) == 0);
    close(fd);
    unlink(path);

    assert(sigaction(SIGBUS, &old, NULL) == 0);
}

int main(int argc, char **argv)
{
    std::cerr << "Running mmap tests\n";
    test_sigsegv_siginfo();
    test_sigbus_siginfo();
    // Test that munmap actually recycles the physical memory allocated by mmap
    for (int i = 0; i < 1000; i++) {
        constexpr size_t size = 1<<20;
        void *buf = mmap(NULL, size, PROT_READ|PROT_WRITE, MAP_ANONYMOUS|MAP_PRIVATE, -1, 0);
        assert(buf != MAP_FAILED);
        munmap(buf, size);
    }
    // Do the same for allocations large enough to use huge-pages
    for (int i = 0; i < 100; i++) {
        constexpr size_t size = 30 * 1<<20;
        void *buf = mmap(NULL, size, PROT_READ|PROT_WRITE, MAP_ANONYMOUS|MAP_PRIVATE, -1, 0);
        assert(buf != MAP_FAILED);
        munmap(buf, size);
    }
    // Test that we can override mmaps, without munmap, without leaking
    // physical memory. Mix in small page and huge page allocations for
    // more fun.
    int hugepagesize = 1<<21;
    void *buf = mmap(NULL, hugepagesize*10, PROT_READ|PROT_WRITE, MAP_ANONYMOUS|MAP_PRIVATE, -1, 0);
    assert(buf != MAP_FAILED);
    for (int i=0; i<100; i++) {
        mmap(buf, hugepagesize-4096, PROT_READ, MAP_ANONYMOUS|MAP_FIXED, -1, 0);
        assert(buf != MAP_FAILED);
        mmap(buf, hugepagesize*9+4096, PROT_READ, MAP_ANONYMOUS|MAP_FIXED, -1, 0);
        assert(buf != MAP_FAILED);
    }
    munmap(buf, hugepagesize*10);

    // Test for missing MAP_PRIVATE or MAP_SHARED flag
    buf = mmap(NULL, 4096, PROT_READ|PROT_WRITE, MAP_ANONYMOUS, -1, 0);
    assert(buf == MAP_FAILED);

    // test mprotect making a read-only page.
    buf = mmap(NULL, 4096, PROT_READ|PROT_WRITE, MAP_ANONYMOUS|MAP_PRIVATE, -1, 0);
    assert(buf != MAP_FAILED);
    mprotect(buf, 4096, PROT_READ);
    assert(!try_write(buf));
    munmap(buf, 4096);

    // test mprotect again, with part of huge page, and see that it only
    // modifies the desired part and not anything else
    buf = mmap(NULL, 3*hugepagesize, PROT_READ|PROT_WRITE, MAP_ANONYMOUS|MAP_PRIVATE, -1, 0);
    assert(buf != MAP_FAILED);
    void *hp = (void*) (((uintptr_t)buf&~(hugepagesize-1))+hugepagesize);
    mprotect(hp+4096, 4096, PROT_READ);
    assert(try_write(hp));
    assert(!try_write(hp+4096));
    assert(try_write(hp+8192));
    munmap(buf, 3*hugepagesize);

    // test that mprotect with PROT_NONE disables even read
    buf = mmap(NULL, 4096, PROT_READ|PROT_WRITE, MAP_ANONYMOUS|MAP_PRIVATE, -1, 0);
    assert(buf != MAP_FAILED);
    mprotect(buf, 4096, PROT_NONE);
    assert(!try_read(buf));
    munmap(buf, 4096);

    // Tests similar to the above, but giving reduced permissions on
    // mmap() itself instead of calling mprotect
    buf = mmap(NULL, 4096, PROT_READ, MAP_ANONYMOUS|MAP_PRIVATE, -1, 0);
    assert(buf != MAP_FAILED);
    assert(!try_write(buf));
    munmap(buf, 4096);

    buf = mmap(NULL, 4096, PROT_NONE, MAP_ANONYMOUS|MAP_PRIVATE, -1, 0);
    assert(buf != MAP_FAILED);
    assert(!try_read(buf));
    munmap(buf, 4096);

    buf = mmap(NULL, 4096, PROT_WRITE, MAP_ANONYMOUS|MAP_PRIVATE, -1, 0);
    assert(buf != MAP_FAILED);
    assert(try_write(buf));
    munmap(buf, 4096);


    // Try successfully writing to an address, and immediately trying to
    // forbid it. If we don't TLB flush correctly, it might erroneously
    // succeed!
    buf = mmap(NULL, 4096, PROT_READ|PROT_WRITE, MAP_ANONYMOUS|MAP_PRIVATE, -1, 0);
    assert(buf != MAP_FAILED);
    *(char*)buf = 0; // write will succeed
    mprotect(buf, 4096, PROT_READ);
    assert(!try_write(buf));
    munmap(buf, 4096);

#ifdef __OSV__
    // Try the same, but in two separate processors: Processor 0 successfully
    // writes to an address, processor 1 protects it, and then processor 0
    // tries to write again (and should fail). For this test to succeed, we
    // must correctly flush the TLB of all processors, not just the one
    // running mprotect.
    assert(sched::cpus.size() >= 2); // this test can't work without 2 cpus...
    std::atomic_int state(0);
    buf = mmap(NULL, 4096, PROT_READ|PROT_WRITE, MAP_ANONYMOUS|MAP_PRIVATE, -1, 0);
    assert(buf != MAP_FAILED);
    sched::thread *t2 = nullptr;
    sched::thread *t1 = sched::thread::make([&]{
        *(char*)buf = 0; // write will succeed
        // wait for the t2 object to exist (not necessarily run)
        sched::thread::wait_until([&] { return t2 != nullptr; });
        // tell t2 to mprotect the buffer
        state.store(1);
        t2->wake();
        // wait for t2 to mprotect
        sched::thread::wait_until([&] { return state.load() == 2; });
        // and see that it properly TLB flushed also t1's CPU
        assert(!try_write(buf));

    }, sched::thread::attr().pin(sched::cpus[0]));
    t2 = sched::thread::make([&]{
        // wait for t1 to asks us to mprotect
        sched::thread::wait_until([&] { return state.load() == 1; });
        mprotect(buf, 4096, PROT_READ);
        state.store(2);
        t1->wake();
    }, sched::thread::attr().pin(sched::cpus[1]));
    t1->start();
    t2->start();
    delete t1; // also join()s the thread
    delete t2;
    munmap(buf, 4096);
#endif

    // Test that mprotect() only hides memory, doesn't free it
    buf = mmap(NULL, 4096, PROT_READ|PROT_WRITE, MAP_ANONYMOUS|MAP_PRIVATE, -1, 0);
    assert(buf != MAP_FAILED);
    *(char*)buf = 123;
    mprotect(buf, 4096, PROT_NONE); // hide the memory - but don't unmap
    mprotect(buf, 4096, PROT_READ); // get it back
    assert(*(char*)buf == 123);
    munmap(buf, 4096);

//        // Test that mprotect() on malloc() memory is currently not supported
//        buf = malloc(8192);
//        buf = align_up(buf, 4096);
//        assert(mprotect(buf, 4096, PROT_READ)==-1);
//        assert(errno==ENOTSUP);
//        free(buf);

    // Test that msync() can tell if a range of memory is mapped.
    // libunwind's functions which we use for backtrace() require this.
    buf = mmap(NULL, 4096*10, PROT_READ|PROT_WRITE, MAP_ANONYMOUS|MAP_PRIVATE, -1, 0);
    assert(buf != MAP_FAILED);
    assert(msync(buf, 4096*10, MS_ASYNC) == 0);
    assert(msync(buf, 4096*9, MS_ASYNC) == 0);
    assert(msync(buf+4096, 4096*9, MS_ASYNC) == 0);
    munmap(buf+4096, 4096*3);
    munmap(buf+4096*7, 4096*2);
    assert(msync(buf, 4096*10, MS_ASYNC) == -1);
    assert(msync(buf, 4096, MS_ASYNC) == 0);
    assert(msync(buf+4096, 4096, MS_ASYNC) == -1);
    assert(msync(buf+4096*4, 3*4096, MS_ASYNC) == 0);
    assert(msync(buf+4096*5, 1*4096, MS_ASYNC) == 0);
    assert(msync(buf+4096, 4096, MS_ASYNC) == -1);
    assert(msync(buf, 3*4096, MS_ASYNC) == -1);
    assert(msync(buf+3*4096, 3*4096, MS_ASYNC) == -1);
    munmap(buf, 4096*10);

    // Test that msync() of a MAP_SHARED mapping of a shared-memory object
    // succeeds. Such a file isn't in a filesystem, so it has nothing to
    // flush, but msync() used to fail on it with EINVAL.
    int shm_fd = shm_open("/tst-mmap-msync", O_CREAT | O_RDWR, 0600);
    assert(shm_fd >= 0);
    assert(ftruncate(shm_fd, 4096*4) == 0);
    buf = mmap(NULL, 4096*4, PROT_READ|PROT_WRITE, MAP_SHARED, shm_fd, 0);
    assert(buf != MAP_FAILED);
    memset(buf, 'x', 4096*4);
    assert(msync(buf, 4096*4, MS_SYNC) == 0);
    assert(msync(buf, 4096*4, MS_ASYNC) == 0);

    // Test that a shared-memory object can also be mapped with PROT_EXEC,
    // and that /proc/self/maps lists its mappings. Having no dentry, the
    // file used to crash both: the PROT_EXEC check looked up the mount of
    // its dentry, and /proc/self/maps printed the dentry's path.
    void *xbuf = mmap(NULL, 4096, PROT_READ|PROT_EXEC, MAP_SHARED, shm_fd, 0);
    assert(xbuf != MAP_FAILED);
    int maps_fd = open("/proc/self/maps", O_RDONLY);
    assert(maps_fd >= 0);
    std::string maps;
    char maps_buf[4096];
    ssize_t maps_n;
    while ((maps_n = read(maps_fd, maps_buf, sizeof(maps_buf))) > 0) {
        maps.append(maps_buf, maps_n);
    }
    assert(maps_n == 0);
    close(maps_fd);
    char xbuf_range[64];
    snprintf(xbuf_range, sizeof(xbuf_range), "%lx-%lx r-x",
             (unsigned long)xbuf, (unsigned long)xbuf + 4096);
    assert(maps.find(xbuf_range) != std::string::npos);
    // Check that every line of /proc/self/maps describes a non-empty range.
    // OSv used to list the two empty vmas that mark the edges of its vma
    // list, as "0-0 ---p" and "400000000000-400000000000 ---p".
    for (size_t pos = 0; pos < maps.size(); pos = maps.find('\n', pos) + 1) {
        unsigned long start, end;
        assert(sscanf(maps.c_str() + pos, "%lx-%lx ", &start, &end) == 2);
        assert(start < end);
    }

    // Test that fstat() of a shared-memory object describes a regular file,
    // and that /proc/self/maps shows its shared mappings with "s" (not "p")
    // and with the device and inode that fstat() returns. stat() used to
    // fill only st_size, leaving the rest of the struct as it was.
    struct stat shm_st;
    memset(&shm_st, 0xff, sizeof(shm_st));
    assert(fstat(shm_fd, &shm_st) == 0);
    assert(S_ISREG(shm_st.st_mode));
    assert(shm_st.st_size == 4096*4);
    char line[128];
    snprintf(line, sizeof(line), "%lx-%lx r-xs 00000000 %02x:%02x %lu ",
             (unsigned long)xbuf, (unsigned long)xbuf + 4096,
             major(shm_st.st_dev), minor(shm_st.st_dev), (unsigned long)shm_st.st_ino);
    assert(maps.find(line) != std::string::npos);
    snprintf(line, sizeof(line), "%lx-%lx rw-s 00000000 %02x:%02x %lu ",
             (unsigned long)buf, (unsigned long)buf + 4096*4,
             major(shm_st.st_dev), minor(shm_st.st_dev), (unsigned long)shm_st.st_ino);
    assert(maps.find(line) != std::string::npos);
    assert(munmap(xbuf, 4096) == 0);

    // Test that two shared-memory objects have different inode numbers.
    int shm_fd2 = shm_open("/tst-mmap-msync2", O_CREAT | O_RDWR, 0600);
    assert(shm_fd2 >= 0);
    struct stat shm_st2;
    assert(fstat(shm_fd2, &shm_st2) == 0);
    assert(shm_st2.st_dev != shm_st.st_dev || shm_st2.st_ino != shm_st.st_ino);
    close(shm_fd2);
    shm_unlink("/tst-mmap-msync2");

    assert(munmap(buf, 4096*4) == 0);
    close(shm_fd);
    shm_unlink("/tst-mmap-msync");

    // Similarly test mincore().
    unsigned char vec[20];
    buf = mmap(NULL, 4096*10, PROT_READ|PROT_WRITE, MAP_ANONYMOUS|MAP_PRIVATE, -1, 0);
    assert(buf != MAP_FAILED);
    assert(mincore(buf, 4096*10, vec) == 0);
    unsigned char non_resident[10];
    memset(non_resident, 0x00, 10);
    assert(memcmp(vec, non_resident, 10) == 0);
    unsigned char partially_resident[10] = { 0x01, 0x00, 0x01, 0x00 };
    *(char*)buf = 123;
    *(char*)(buf + 4096*2) = 123;
    assert(mincore(buf, 4096*10, vec) == 0);
    assert(memcmp(vec, partially_resident, 10) == 0);
    assert(mincore(buf, 4096*9, vec) == 0);
    assert(mincore(buf+4096, 4096*9, vec) == 0);
    munmap(buf+4096, 4096*3);
    munmap(buf+4096*7, 4096*2);
    assert(mincore(buf, 4096*10, vec) == -1);
    assert(mincore(buf, 4096, vec) == 0);
    assert(mincore(buf+4096, 4096, vec) == -1);
    assert(mincore(buf+4096*4, 3*4096, vec) == 0);
    assert(mincore(buf+4096*5, 1*4096, vec) == 0);
    assert(mincore(buf+4096, 4096, vec) == -1);
    assert(mincore(buf, 3*4096, vec) == -1);
    assert(mincore(buf+3*4096, 3*4096, vec) == -1);
    munmap(buf, 4096*10);

    // MAP_POPULATE and mincore()
    buf = mmap(NULL, 4096*10, PROT_READ|PROT_WRITE, MAP_POPULATE|MAP_ANONYMOUS|MAP_PRIVATE, -1, 0);
    assert(buf != MAP_FAILED);
    assert(mincore(buf, 4096*10, vec) == 0);
    unsigned char resident[10];
    memset(resident, 0x01, 10);
    assert(memcmp(vec, resident, 10) == 0);
    munmap(buf, 4096*10);

    // While msync() only works on mmapped memory, mincore() should also
    // succeed on non-mmapped memory, such as stack variables and malloc().
    char x;
    assert(mincore(align_page_down(&x), 1, vec) == 0);
    assert(mincore(align_page_down(&x)+1, 1, vec) == -1);
    void *y = malloc(1);
    assert(mincore(align_page_down(y), 1, vec) == 0);
    assert(mincore(align_page_down(y)+1, 1, vec) == -1);
    free(y);

    // If we are able to map a smaller-than-a-page region (that will be
    // obviously aligned internally), we should be able to unmap using the same
    // size.
    void *small = mmap(NULL, 64, PROT_READ, MAP_ANON | MAP_PRIVATE, -1, 0);
    assert(small != nullptr);
    assert(munmap(small, 64) == 0);

    // TODO: verify that mmapping more than available physical memory doesn't
    // panic just return -1 and ENOMEM.
    // TODO: verify that huge-page-sized allocations get a huge-page aligned address
    // (if addr=0). Not critical, though, just makes sense.
    // TODO: verify that various calls to mmap() and munmap() (length=0, unaligned
    // address, etc.) fail with EINVAL.
    // TODO: test that mprotect() over malloc()ed memory (not just mmap()) works.
    std::cerr << "mmap tests succeeded\n";
    return 0;
}
