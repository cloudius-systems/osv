#!/usr/bin/env python3
# Copyright (C) 2026 Greg Burd
# BSD license as described in the top-level LICENSE file.
"""Host fault injection against actual libext lifecycle bodies, not a model.

Run: python3 tests/tst-ext4-workers.py
Only OSv allocation/mutex and lwext4 I/O boundaries are substituted. Real
pthreads execute the production worker pool. A read is held until the file's
teardown waits for it, and stopping the pool must wait for exactly the
workers that started, and for nothing else.
"""
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / 'modules/libext/ext_vnops.cc').read_text()


def section(start, end):
    return source[source.index(start):source.index(end, source.index(start))]


prefix = r'''
#include <pthread.h>
#include <atomic>
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>
#include <cstddef>
#include <algorithm>
using mutex_t = pthread_mutex_t;
static void mutex_init(mutex_t* m) { assert(!pthread_mutex_init(m, nullptr)); }
static void free_contiguous_aligned(void* p) { free(p); }
static void* alloc_contiguous_aligned(size_t n, size_t) { return malloc(n); }
static void mutex_lock(mutex_t* m) { assert(!pthread_mutex_lock(m)); }
static void mutex_unlock(mutex_t* m) { assert(!pthread_mutex_unlock(m)); }
struct ext4_fs { int sb; };
struct ext4_inode { uint64_t size; };
struct ext4_inode_ref { ext4_inode* inode; };
struct mount { void* m_data; };
struct vnode { mount* v_mount; uint32_t v_ino; void* v_data; };
struct auto_inode_ref {
    ext4_inode_ref _ref;
    int _r = 0;
    auto_inode_ref(ext4_fs*, uint32_t) {}
};
#define EOK 0
static std::atomic<unsigned> entered{0}, completed{0};
static std::atomic<bool> release_read{false};
static int ext_internal_read(ext4_fs*, ext4_inode_ref*, uint64_t,
                             void* buf, size_t size, size_t* got) {
    ++entered;
    while (!release_read.load()) std::this_thread::yield();
    memset(buf, 0x5a, size);
    *got = size;
    ++completed;
    return 0;
}
static bool inode_error;
static ext4_inode inode{1048576};
static int ext4_fs_get_inode_ref(ext4_fs*, uint32_t, ext4_inode_ref* ref) {
    if (entered != completed) {
        fprintf(stderr, "FAIL: inode accessed for truncation with live prefetch read\n");
        abort();
    }
    ref->inode = &inode;
    return inode_error ? EIO : 0;
}
static int ext4_fs_put_inode_ref(ext4_inode_ref*) { return 0; }
static uint64_t ext4_inode_get_size(int*, ext4_inode* i) { return i->size; }
static int ext4_fs_truncate_inode(ext4_inode_ref* ref, uint64_t size) {
    ref->inode->size = size;
    return 0;
}
static int ext_internal_write(ext4_fs*, ext4_inode_ref*, uint64_t,
                              void*, size_t, size_t*) { return EIO; }
#define CONFIG_MAX_TRUNCATE_SIZE 262144
#define ext_debug(...)
static unsigned fail_mask, attempts, started;
static std::atomic<unsigned> exited{0};
struct proc;
struct thread;
// kthread_add() stand-in: a detached pthread that runs the production worker,
// or a failure (EAGAIN) for the attempts the mask selects.
struct kt_arg { void (*fn)(void*); void* arg; };
static void* kt_main(void* p) {
    kt_arg a = *static_cast<kt_arg*>(p);
    delete static_cast<kt_arg*>(p);
    a.fn(a.arg);
    ++exited;
    return nullptr;
}
static int kthread_add(void (*fn)(void*), void* arg, proc*, thread** td,
                       int, int, const char*, ...) {
    if (fail_mask & (1u << attempts++)) {
        return EAGAIN;
    }
    pthread_t t;
    assert(!pthread_create(&t, nullptr, kt_main, new kt_arg{fn, arg}));
    assert(!pthread_detach(t));
    *td = nullptr;
    ++started;
    return 0;
}
static pthread_cond_t* release_cv;
static int wait_cond(pthread_cond_t* cv, pthread_mutex_t* m) {
    if (cv == release_cv) release_read = true;
    return pthread_cond_wait(cv, m);
}
#define pthread_cond_wait wait_cond
'''
body = section('static const size_t   RA_WINDOW', '\ntypedef\tstruct vnode')
body += section('static void ext_prefetch_worker(', '\n// Copy read_amt')
body += section('static int\next_trunc_inode(', '\nstatic int\next_dir_trunc')
suffix = r'''
int main(int argc, char** argv) {
    (void)mutex_lock;
    (void)mutex_unlock;
    assert(argc == 2 || argc == 3);
    fail_mask = strtoul(argv[1], nullptr, 0);
    unsigned expected = 0;
    for (unsigned i = 0; i < RA_WORKERS; ++i)
        expected += !(fail_mask & (1u << i));
    ext_ra_start();
    assert(attempts == RA_WORKERS); // continue attempting after a failure
    assert(ra_nworkers == expected);
    auto v = new ext_vdata;
    ext4_fs fs;
    v->fs = &fs;
    v->inode_no = 17;
    // Arm every slot through the production path.  With no worker, nothing is
    // armed (the reads go the direct path); otherwise every survivor must run
    // real work, including the last attempted slot.
    pthread_mutex_lock(&ra_pool_mtx);
    for (unsigned i = 0; i < RA_WINDOWS; ++i)
        ext_arm_slot(v, i, i * RA_WINDOW, RA_WINDOWS * RA_WINDOW);
    unsigned jobs = v->inflight;
    pthread_mutex_unlock(&ra_pool_mtx);
    assert(jobs == (expected ? RA_WINDOWS : 0));
    while (entered.load() != std::min(expected, jobs)) std::this_thread::yield();
    assert(!release_read); // a read completes only once teardown waits for it
    release_cv = &ra_done_cv;
    if (argc == 3) {
        // Truncation through the vnode drains the ring before it touches the
        // inode (the inode stub aborts if a read is still running).
        assert(expected);
        mount mp{&fs};
        vnode vp{&mp, 17, v};
        inode_error = atoi(argv[2]);
        bool updated = false;
        int r = ext_trunc_vnode(&vp, 0, &updated);
        assert(r == (inode_error ? EIO : 0));
        assert(completed == jobs && v->inflight == 0);
        for (unsigned i = 0; i < RA_WINDOWS; ++i)
            assert(v->win_state[i] == RA_EMPTY);
        assert(!v->ring_active);
        if (!inode_error) assert(inode.size == 0 && updated);
    }
    delete v; // actual production destructor: waits, then frees the buffers
    assert(completed == jobs);
    ext_ra_stop();
    // Every started worker has left the pool before ext_ra_stop() returns.
    assert(started == expected);
    while (exited.load() != expected) std::this_thread::yield();
    assert(ra_nworkers == 0 && !ra_shutdown && ra_jobq_n == 0);
    printf("PASS failure mask=%u: %u jobs drained, %u workers stopped\n",
           fail_mask, jobs, expected);
}
'''
with tempfile.TemporaryDirectory(prefix='tst-ext4-workers-') as tmp:
    cpp = Path(tmp) / 'workers.cc'
    exe = Path(tmp) / 'workers'
    cpp.write_text(prefix + body + suffix)
    subprocess.run([os.environ.get('CXX', 'g++'), '-std=c++11', '-Wall', '-Wextra',
                    '-Werror', '-pthread', '-fsanitize=address,undefined',
                    '-fno-omit-frame-pointer', str(cpp), '-o', str(exe)], check=True)
    failed = []
    for mask in range(16):
        p = subprocess.run([str(exe), str(mask)], timeout=15)
        if p.returncode:
            failed.append(mask)
    for error in range(2):
        # A full ring with one running read and the rest queued (a single
        # surviving worker) and with four running: both must drain.
        for mask in (0, 14):
            p = subprocess.run([str(exe), str(mask), str(error)], timeout=15)
            if p.returncode:
                failed.append(f'truncate mask={mask} error={error}')
    assert not failed, f'Worker lifecycle failed for cases {failed}'
