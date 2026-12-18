/*
 * Copyright (C) 2013-2014 Cloudius Systems, Ltd.
 * Copyright (C) 2018-2024 Waldemar Kozaczuk
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

// linux syscalls

#include <osv/debug.hh>
#include <osv/sched.hh>
#include <osv/numa.hh>
#include <osv/mutex.h>
#include <osv/waitqueue.hh>
#include <osv/stubbing.hh>
#include <osv/export.h>
#include <osv/trace.hh>
#include <osv/io_uring.h>
#include <memory>

#include <syscall.h>
#include <stdarg.h>
#include <errno.h>
#include <signal.h>
#include <time.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/utsname.h>
#include <sys/mman.h>
#include <stdlib.h>
#include <signal.h>
#include <sys/select.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/file.h>
#include <sys/unistd.h>
#include <sys/random.h>
#include <sys/vfs.h>
#include <sys/uio.h>
#include <sys/epoll.h>
#include <sys/sysinfo.h>
#include <sys/sendfile.h>
#include <sys/prctl.h>
#include <sys/timerfd.h>
#include <sys/resource.h>
#include <sys/shm.h>
#include <termios.h>
#include <poll.h>
#ifdef __x86_64__
#include "tls-switch.hh"
#endif

#include <unordered_map>

#include <musl/src/internal/ksigaction.h>

#include <osv/kernel_config_core_epoll.h>
#include <osv/kernel_config_networking_stack.h>
#include <osv/kernel_config_core_syscall.h>
#include <osv/kernel_config_fork.h>

#include <osv/syscalls_config.h>

extern "C" int eventfd2(unsigned int, int);
extern "C" int osv_sigtimedwait(const sigset_t *, siginfo_t *, const struct timespec *);
extern "C" int epoll_pwait2(int epfd, struct epoll_event *events, int maxevents,
            const struct timespec *timeout, const sigset_t *sigmask);
extern "C" int membarrier(int cmd, unsigned int flags, int cpu_id);
extern "C" int renameat2(int, const char *, int, const char *, unsigned int);
extern "C" ssize_t preadv2(int, const struct iovec *, int, off_t, int);
extern "C" ssize_t pwritev2(int, const struct iovec *, int, off_t, int);
extern "C" int close_range(unsigned int first, unsigned int last, unsigned int flags);

extern "C" OSV_LIBC_API long gettid()
{
    return sched::thread::current()->id();
}

// We don't expect applications to use the Linux futex() system call (it is
// normally only used to implement higher-level synchronization mechanisms),
// but unfortunately gcc's C++ runtime uses a subset of futex in the
// __cxa__guard_* functions, which safeguard the concurrent initialization
// of function-scope static objects. We only implement here this subset.
// The __cxa_guard_* functions only call futex in the rare case of contention,
// in fact so rarely that OSv existed for a year before anyone noticed futex
// was missing. So the performance of this implementation is not critical.
static std::unordered_map<void*, waitqueue> queues;
static mutex queues_mutex;

#define FUTEX_BITSET_MATCH_ANY  0xffffffff

int futex(int *uaddr, int op, int val, const struct timespec *timeout,
        int *uaddr2, uint32_t val3)
{
    switch (op & FUTEX_CMD_MASK) {
    case FUTEX_WAIT_BITSET:
        if (val3 != FUTEX_BITSET_MATCH_ANY) {
            abort("Unimplemented futex() operation %d\n", op);
        }

    case FUTEX_WAIT:
        WITH_LOCK(queues_mutex) {
            if (*uaddr == val) {
                waitqueue &q = queues[uaddr];
                if (timeout) {
                    sched::timer tmr(*sched::thread::current());
                    if ((op & FUTEX_CMD_MASK) == FUTEX_WAIT_BITSET) {
                        // If FUTEX_WAIT_BITSET we need to interpret timeout as an absolute
                        // time point. If futex operation FUTEX_CLOCK_REALTIME is set we will use
                        // real-time clock otherwise we will use monotonic clock
                        if (op & FUTEX_CLOCK_REALTIME) {
                            tmr.set(osv::clock::wall::time_point(std::chrono::seconds(timeout->tv_sec) +
                                                                 std::chrono::nanoseconds(timeout->tv_nsec)));
                        } else {
                            tmr.set(osv::clock::uptime::time_point(std::chrono::seconds(timeout->tv_sec) +
                                                                   std::chrono::nanoseconds(timeout->tv_nsec)));
                        }
                    } else {
                        tmr.set(std::chrono::seconds(timeout->tv_sec) +
                                std::chrono::nanoseconds(timeout->tv_nsec));
                    }
                    sched::thread::wait_for(queues_mutex, tmr, q);
                    // FIXME: testing if tmr was expired isn't quite right -
                    // we could have had both a wakeup and timer expiration
                    // racing. It would be more correct to check if we were
                    // waken by a FUTEX_WAKE. But how?
                    if (tmr.expired()) {
                        errno = ETIMEDOUT;
                        return -1;
                    }
                } else {
                    q.wait(queues_mutex);
                }
                return 0;
            } else {
                errno = EWOULDBLOCK;
                return -1;
            }
        }
    case FUTEX_WAKE:
        if(val < 0) {
            errno = EINVAL;
            return -1;
        }

        WITH_LOCK(queues_mutex) {
            auto i = queues.find(uaddr);
            if (i != queues.end()) {
                int waken = 0;
                while( (val > waken) && !(i->second.empty()) ) {
                    i->second.wake_one(queues_mutex);
                    waken++;
                }
                if(i->second.empty()) {
                    queues.erase(i);
                }
                return waken;
            }
        }
        return 0;
    default:
        abort("Unimplemented futex() operation %d\n", op);
    }
}

#if CONF_core_syscall
// We're not supposed to export the get_mempolicy() function, as this
// function is not part of glibc (which OSv emulates), but part of a
// separate library libnuma, which the user can simply load. libnuma's
// implementation of get_mempolicy() calls syscall(__NR_get_mempolicy,...),
// so this is what we need to expose, below.

#define MPOL_DEFAULT 0
#define MPOL_F_NODE         (1<<0)
#define MPOL_F_ADDR         (1<<1)
#define MPOL_F_MEMS_ALLOWED (1<<2)

#if CONF_syscall_get_mempolicy
static long get_mempolicy(int *policy, unsigned long *nmask,
        unsigned long maxnode, void *addr, int flags)
{
    // Native Linux uses ALIGN(maxnode - 1, 64), and libnuma passes size + 1.
    // Bound before arithmetic, rather than inheriting unsigned overflow quirks.
    if (nmask && (maxnode < numa::nr_nodes() || maxnode > 32769)) {
        errno = EINVAL;
        return -1;
    }
    if ((flags & ~(MPOL_F_NODE | MPOL_F_ADDR | MPOL_F_MEMS_ALLOWED)) ||
        ((flags & MPOL_F_MEMS_ALLOWED) && flags != MPOL_F_MEMS_ALLOWED)) {
        errno = EINVAL;
        return -1;
    }
    if (flags == MPOL_F_MEMS_ALLOWED) {
        // No cpusets or placement enforcement: this is a compatibility mask
        // of firmware-reported memory nodes, not certified allocator coverage.
        // Missing memory metadata must not report an empty permission set.
        if (numa::available() && numa::memory_ranges().empty()) {
            errno = EOPNOTSUPP;
            return -1;
        }
    } else if (flags & MPOL_F_ADDR) {
        // With one node, every page is on node 0 and no address has a policy
        // of its own, so the answer needs no lookup of addr.  With more, OSv
        // cannot find the node of an address, so refuse.
        if (numa::nr_nodes() > 1) {
            errno = EOPNOTSUPP;
            return -1;
        }
    } else if (addr || (flags & MPOL_F_NODE)) {
        // NODE without ADDR asks for the next interleave node, not CPU node.
        errno = EINVAL;
        return -1;
    }
    if (policy) {
        // With MPOL_F_NODE | MPOL_F_ADDR, this is the node of addr: node 0.
        int value = (flags & MPOL_F_NODE) ? 0 : MPOL_DEFAULT;
        memcpy(policy, &value, sizeof(value));
    }
    if (nmask) {
        size_t bytes = ((maxnode - 1 + 63) / 64) * sizeof(unsigned long);
        // Shared-address-space buffer convention, as with other OSv syscalls;
        // memcpy permits unaligned valid buffers, not hostile-pointer isolation.
        memset(nmask, 0, bytes);
        if (flags == MPOL_F_MEMS_ALLOWED) {
            auto set_node = [&](unsigned node) {
                size_t offset = (node / 64) * sizeof(unsigned long);
                if (offset < bytes) {
                    unsigned long word;
                    auto* dest = reinterpret_cast<char*>(nmask) + offset;
                    memcpy(&word, dest, sizeof(word));
                    word |= 1UL << (node % 64);
                    memcpy(dest, &word, sizeof(word));
                }
            };
            if (!numa::available()) {
                set_node(0);
            } else {
                for (const auto& range : numa::memory_ranges()) {
                    set_node(range.node);
                }
            }
        }
    }
    return 0;
}
#endif

#if CONF_syscall_set_mempolicy
#define MPOL_PREFERRED 1
#define MPOL_LOCAL 4

// Read the first maxnode-1 bits of a set_mempolicy() node mask, as Linux's
// get_nodes() does, and report whether any node is set (*any) and whether
// node 0 is (*node0).  Padding bits beyond maxnode-1 are ignored.
static void read_node_mask(const unsigned long *nmask, unsigned long maxnode,
        bool *any, bool *node0)
{
    *any = *node0 = false;
    unsigned long bits = maxnode - 1;
    for (unsigned long bit = 0; bit < bits; bit += 64) {
        unsigned long word;
        memcpy(&word, reinterpret_cast<const char*>(nmask) + bit / 8, sizeof(word));
        if (bits - bit < 64) {
            word &= (1UL << (bits - bit)) - 1;
        }
        *any |= word != 0;
        *node0 |= bit == 0 && (word & 1);
    }
}

static long set_mempolicy(int policy, unsigned long *nmask,
        unsigned long maxnode)
{
    // Linux's modes go up to WEIGHTED_INTERLEAVE (6).
    constexpr int balancing = 1 << 13, relative = 1 << 14, fixed = 1 << 15;
    int mode = policy & ~(balancing | relative | fixed);
    if (mode < 0 || mode > 6 ||
        ((policy & relative) && (policy & fixed)) ||
        ((policy & balancing) && mode != 2 && mode != 5)) {
        errno = EINVAL;
        return -1;
    }
    // OSv cannot place memory on a chosen node, so with more than one node
    // it accepts only the default policy.  With one node every page is on
    // node 0, so every policy over node 0 is honored, and OSv accepts the
    // requests Linux accepts there.  No policy is stored: get_mempolicy()
    // keeps reporting MPOL_DEFAULT.
    if (policy != MPOL_DEFAULT && numa::nr_nodes() > 1) {
        errno = EOPNOTSUPP;
        return -1;
    }
    bool any = false, node0 = false;
    if (nmask && (!maxnode || maxnode > 32769)) {
        errno = EINVAL;
        return -1;
    }
    if (nmask) {
        read_node_mask(nmask, maxnode, &any, &node0);
    }
    if (mode == MPOL_DEFAULT || mode == MPOL_LOCAL) {
        // These take no nodes; LOCAL also takes no node-mode flag.
        if (any || (mode == MPOL_LOCAL && (policy & (relative | fixed)))) {
            errno = EINVAL;
            return -1;
        }
        return 0;
    }
    if (!any) {
        // An empty PREFERRED mask asks for local allocation, as LOCAL, but
        // not with a node-mode flag.  Every other mode needs a node.
        if (mode != MPOL_PREFERRED || (policy & (relative | fixed))) {
            errno = EINVAL;
            return -1;
        }
        return 0;
    }
    // Linux uses the nodes of the mask that have memory, so the mask must
    // name node 0.  RELATIVE_NODES maps any mask onto the nodes there are,
    // so onto node 0.
    if (!node0 && !(policy & relative)) {
        errno = EINVAL;
        return -1;
    }
    return 0;
}
#endif

#if CONF_syscall_sys_sched_getaffinity
// As explained in the sched_getaffinity(2) manual page, the interface of the
// sched_getaffinity() function is slightly different than that of the actual
// system call we need to implement here.
#define __NR_sys_sched_getaffinity __NR_sched_getaffinity
static int sys_sched_getaffinity(
        pid_t pid, unsigned len, unsigned long *mask)
{
        int ret = sched_getaffinity(
                pid, len, reinterpret_cast<cpu_set_t *>(mask));
        if (ret == 0) {
            // The Linux system call doesn't zero the entire len bytes of the
            // given mask - it only sets up to the configured maximum number of
            // CPUs (e.g., 64) and returns the amount of bytes it set at mask.
            // We don't have this limitation (our sched_getaffinity() does zero
            // the whole len), but some user code (e.g., libnuma's
            // set_numa_max_cpu()) expect a reasonably low number to be
            // returned, even when len is unrealistically high, so let's
            // return a lower length too.
            ret = std::min(len, sched::max_cpus / 8);
        }
        return ret;
}
#endif

#if CONF_syscall_sys_sched_setaffinity
#define __NR_sys_sched_setaffinity __NR_sched_setaffinity
static int sys_sched_setaffinity(
        pid_t pid, unsigned len, unsigned long *mask)
{
    return sched_setaffinity(
            pid, len, reinterpret_cast<cpu_set_t *>(mask));
}
#endif

#define __NR_long_mmap __NR_mmap

#define __NR_long_mremap __NR_mremap

#define __NR_long_shmat __NR_shmat
// Only void* return value of mmap is type casted, as syscall returns long.
long long_mmap(void *addr, size_t length, int prot, int flags, int fd, off_t offset) {
    return (long) mmap(addr, length, prot, flags, fd, offset);
}

// mremap's 5th argument (new_address) is only consumed with MREMAP_FIXED, which
// is not supported yet; the 4-arg form covers every case we honor.
long long_mremap(void *old_addr, size_t old_size, size_t new_size, int flags) {
    return (long) mremap(old_addr, old_size, new_size, flags);
}

long long_shmat(int shmid, const void *shmaddr, int shmflg) {
    return (long) shmat(shmid, shmaddr, shmflg);
}
#endif

#define SYSCALL0(fn) case (__NR_##fn): do { long ret = fn(); trace_syscall_##fn(ret); return ret; } while (0)

#define SYSCALL1(fn, __t1)             \
        case (__NR_##fn): do {         \
        va_list args;                  \
        __t1 arg1;                     \
        va_start(args, number);        \
        arg1 = va_arg(args, __t1);     \
        va_end(args);                  \
        auto ret = fn(arg1);           \
        trace_syscall_##fn(ret, arg1); \
        return ret;                    \
        } while (0)

#define SYSCALL2(fn, __t1, __t2)            \
        case (__NR_##fn): do {              \
        va_list args;                       \
        __t1 arg1;                          \
        __t2 arg2;                          \
        va_start(args, number);             \
        arg1 = va_arg(args, __t1);          \
        arg2 = va_arg(args, __t2);          \
        va_end(args);                       \
        auto ret = fn(arg1, arg2);          \
        trace_syscall_##fn(ret, arg1, arg2);\
        return ret;                         \
        } while (0)

#define SYSCALL3(fn, __t1, __t2, __t3)             \
        case (__NR_##fn): do {                     \
        va_list args;                              \
        __t1 arg1;                                 \
        __t2 arg2;                                 \
        __t3 arg3;                                 \
        va_start(args, number);                    \
        arg1 = va_arg(args, __t1);                 \
        arg2 = va_arg(args, __t2);                 \
        arg3 = va_arg(args, __t3);                 \
        va_end(args);                              \
        auto ret = fn(arg1, arg2, arg3);           \
        trace_syscall_##fn(ret, arg1, arg2, arg3); \
        return ret;                                \
        } while (0)

#define SYSCALL4(fn, __t1, __t2, __t3, __t4)             \
        case (__NR_##fn): do {                           \
        va_list args;                                    \
        __t1 arg1;                                       \
        __t2 arg2;                                       \
        __t3 arg3;                                       \
        __t4 arg4;                                       \
        va_start(args, number);                          \
        arg1 = va_arg(args, __t1);                       \
        arg2 = va_arg(args, __t2);                       \
        arg3 = va_arg(args, __t3);                       \
        arg4 = va_arg(args, __t4);                       \
        va_end(args);                                    \
        auto ret = fn(arg1, arg2, arg3, arg4);           \
        trace_syscall_##fn(ret, arg1, arg2, arg3, arg4); \
        return ret;                                      \
        } while (0)

#define SYSCALL5(fn, __t1, __t2, __t3, __t4, __t5)             \
        case (__NR_##fn): do {                                 \
        va_list args;                                          \
        __t1 arg1;                                             \
        __t2 arg2;                                             \
        __t3 arg3;                                             \
        __t4 arg4;                                             \
        __t5 arg5;                                             \
        va_start(args, number);                                \
        arg1 = va_arg(args, __t1);                             \
        arg2 = va_arg(args, __t2);                             \
        arg3 = va_arg(args, __t3);                             \
        arg4 = va_arg(args, __t4);                             \
        arg5 = va_arg(args, __t5);                             \
        va_end(args);                                          \
        auto ret = fn(arg1, arg2, arg3, arg4, arg5);           \
        trace_syscall_##fn(ret, arg1, arg2, arg3, arg4, arg5); \
        return ret;                                            \
        } while (0)

#define SYSCALL6(fn, __t1, __t2, __t3, __t4, __t5, __t6)             \
        case (__NR_##fn): do {                                       \
        va_list args;                                                \
        __t1 arg1;                                                   \
        __t2 arg2;                                                   \
        __t3 arg3;                                                   \
        __t4 arg4;                                                   \
        __t5 arg5;                                                   \
        __t6 arg6;                                                   \
        va_start(args, number);                                      \
        arg1 = va_arg(args, __t1);                                   \
        arg2 = va_arg(args, __t2);                                   \
        arg3 = va_arg(args, __t3);                                   \
        arg4 = va_arg(args, __t4);                                   \
        arg5 = va_arg(args, __t5);                                   \
        arg6 = va_arg(args, __t6);                                   \
        va_end(args);                                                \
        auto ret = fn(arg1, arg2, arg3, arg4, arg5, arg6);           \
        trace_syscall_##fn(ret, arg1, arg2, arg3, arg4, arg5, arg6); \
        return ret;                                                  \
        } while (0)

#if CONF_core_syscall
int rt_sigaction(int sig, const struct k_sigaction * act, struct k_sigaction * oact, size_t sigsetsize)
{
    struct sigaction libc_act, libc_oact, *libc_act_p = nullptr;
    memset(&libc_act, 0, sizeof(libc_act));
    memset(&libc_oact, 0, sizeof(libc_act));

    if (act) {
        libc_act.sa_handler = act->handler;
        libc_act.sa_flags = act->flags & ~SA_RESTORER;
        libc_act.sa_restorer = nullptr;
        memcpy(&libc_act.sa_mask, &act->mask, sizeof(libc_act.sa_mask));
        libc_act_p = &libc_act;
    }

    int ret = sigaction(sig, libc_act_p, &libc_oact);

    if (oact) {
        oact->handler = libc_oact.sa_handler;
        oact->flags = libc_oact.sa_flags;
        oact->restorer = nullptr;
        memcpy(oact->mask, &libc_oact.sa_mask, sizeof(oact->mask));
    }

    return ret;
}

int rt_sigprocmask(int how, sigset_t * nset, sigset_t * oset, size_t sigsetsize)
{
    return sigprocmask(how, nset, oset);
}

int rt_sigtimedwait(const sigset_t *set, siginfo_t *info, const struct timespec *timeout, size_t sigsetsize)
{
    if (!timeout) {
        // No timeout: block indefinitely for a matching signal.
        return sigwaitinfo(set, info);
    }
    // A timeout of {0,0} is a non-blocking poll (return EAGAIN if nothing is
    // already pending); a positive timeout blocks up to that long.  Both are
    // handled by osv_sigtimedwait, which returns immediately when the deadline
    // is already in the past.
    return osv_sigtimedwait(set, info, timeout);
}

#if CONF_syscall_sys_exit
#define __NR_sys_exit __NR_exit
static int sys_exit(int ret)
{
    sched::thread::current()->exit();
    return 0;
}
#endif

#if CONF_syscall_sys_exit_group
#define __NR_sys_exit_group __NR_exit_group
static int sys_exit_group(int ret)
{
    exit(ret);
    return 0;
}
#endif

#if CONF_syscall_sys_getcwd
#define __NR_sys_getcwd __NR_getcwd
static long sys_getcwd(char *buf, unsigned long size)
{
    if (!buf) {
        errno = EINVAL;
        return -1;
    }
    auto ret = getcwd(buf, size);
    if (!ret) {
        return -1;
    }
    return strlen(ret) + 1;
}
#endif

#if CONF_syscall_sys_getcpu
#define __NR_sys_getcpu __NR_getcpu
static long sys_getcpu(unsigned int *cpu, unsigned int *node, void *tcache)
{
    unsigned id = sched::cpu::current()->id;
    if (cpu) {
        memcpy(cpu, &id, sizeof(id));
    }
    if (node) {
        unsigned n = numa::node_of_cpu(id);
        memcpy(node, &n, sizeof(n));
    }

    return 0;
}
#endif

#if CONF_syscall_sys_set_robust_list
#define __NR_sys_set_robust_list __NR_set_robust_list
static long sys_set_robust_list(struct robust_list_head *head, size_t len)
{
    sched::thread::current()->set_robust_list(head);
    return 0;
}
#endif

#if CONF_syscall_sys_set_tid_address
#define __NR_sys_set_tid_address __NR_set_tid_address
static long sys_set_tid_address(int *tidptr)
{
    sched::thread::current()->set_clear_id(tidptr);
    return sched::thread::current()->id();
}
#endif

// sys_clone3() calls sys_clone(), and arch/*/clone.cc compiles clone_thread()
// under the same condition.
#if CONF_syscall_sys_clone || CONF_syscall_sys_clone3
#define CLONE_THREAD           0x00010000
#define CLONE_CHILD_SETTID     0x01000000
#define CLONE_PARENT_SETTID    0x00100000
#define CLONE_CHILD_CLEARTID   0x00200000

extern sched::thread *clone_thread(unsigned long flags, void *child_stack, unsigned long newtls);
extern "C" pid_t fork(void); // thread-backed fork() emulation (libc/process/fork.cc)

#define __NR_sys_clone __NR_clone
#ifdef __x86_64__
int sys_clone(unsigned long flags, void *child_stack, int *ptid, int *ctid, unsigned long newtls)
#endif
#ifdef __aarch64__
int sys_clone(unsigned long flags, void *child_stack, int *ptid, unsigned long newtls, int *ctid)
#endif
{   //
    // Threads use sys_clone (CLONE_THREAD).  Without CLONE_THREAD this is a
    // fork()-style clone (a new "process"); on OSv we route that through the
    // thread-backed fork() emulation (see libc/process/fork.cc).
    if (!(flags & CLONE_THREAD)) {
#if CONF_fork
       // fork()/vfork() land here (glibc/musl implement them via clone with an
       // exit signal and no CLONE_THREAD).  Route to the thread-backed fork().
       // Namespace-unshare clones (CLONE_NEWNS 0x00020000 etc.) are not
       // supported on a single-address-space kernel.
       const unsigned long CLONE_NEW_MASK = 0x7c020000UL; // NEWNS/UTS/IPC/USER/PID/NET/CGROUP
       if (flags & CLONE_NEW_MASK) {
           errno = ENOSYS;
           return -1;
       }
       return fork();
#else
       // fork() support not compiled in (CONFIG_fork=n): preserve OSv's
       // historical behavior of only supporting thread clones.
       errno = ENOSYS;
       return -1;
#endif
    }
    //
    //Validate we have non-empty stack
    if (!child_stack) {
       errno = EINVAL;
       return -1;
    }
    //
    //Validate ptid and ctid which we would be setting down if requested by these flags
    if (((flags & CLONE_PARENT_SETTID) && !ptid) ||
        ((flags & CLONE_CHILD_SETTID) && !ctid) ||
        ((flags & CLONE_SETTLS) && !newtls)) {
       errno = EFAULT;
       return -1;
    }

    sched::thread *t = clone_thread(flags, child_stack, newtls);

    //
    //Store the child thread ID at the location pointed to by ptid
    if ((flags & CLONE_PARENT_SETTID)) {
       *ptid = t->id();
    }
    //
    //Store the child thread ID at the location pointed to by ctid
    if ((flags & CLONE_CHILD_SETTID)) {
       *ctid = t->id();
    }
    //
    //Clear (zero) the child thread ID at the location pointed to by child_tid
    //in child memory when the child exits, and do a wakeup on the futex at that address
    //See thread::complete()
    if ((flags & CLONE_CHILD_CLEARTID)) {
       t->set_clear_id(ctid);
    }
    t->start();

    //
    //The manual of sigprocmask has this to say about clone:
    //"Each of the threads in a process has its own signal mask.
    // A child created via fork(2) inherits a copy of its parent's
    // signal mask; the signal mask is preserved across execve(2)."
    //TODO: Does it mean new thread should inherit signal mask of the parent?
    return t->id();
}
#endif

struct clone_args {
     u64 flags;
     u64 pidfd;
     u64 child_tid;
     u64 parent_tid;
     u64 exit_signal;
     u64 stack;
     u64 stack_size;
     u64 tls;
};


#if CONF_syscall_sys_clone3
#define __NR_sys_clone3 435
static int sys_clone3(struct clone_args *args, size_t size)
{
    return sys_clone(
       args->flags,
       reinterpret_cast<void*>(args->stack) + args->stack_size,
       reinterpret_cast<int*>(args->parent_tid),
#ifdef __x86_64__
       reinterpret_cast<int*>(args->child_tid),
       args->tls);
#endif
#ifdef __aarch64__
       args->tls,
       reinterpret_cast<int*>(args->child_tid));
#endif
}
#endif

#define __NR_sys_ioctl __NR_ioctl
//
// We need to define explicit sys_ioctl that takes these 3 parameters to conform
// to Linux signature of this system call. The underlying ioctl function which we delegate to
// is variadic and takes slightly different paremeters and therefore cannot be used directly
// as other system call implementations can.
#define KERNEL_NCCS 19

// This structure is exactly what glibc expects to receive when calling ioctl()
// with TCGET and is defined in sysdeps/unix/sysv/linux/kernel_termios.h.
struct __kernel_termios {
    tcflag_t c_iflag;
    tcflag_t c_oflag;
    tcflag_t c_cflag;
    tcflag_t c_lflag;
    cc_t c_line;
    cc_t c_cc[KERNEL_NCCS];
};

#if CONF_syscall_sys_ioctl
static int sys_ioctl(unsigned int fd, unsigned int command, unsigned long arg)
{
    if (command == TCGETS) {
       //The termios structure is slightly different from the version of it used
       //by the syscall so let us translate it manually
       termios _termios;
       auto ret = ioctl(fd, command, &_termios);
       if (!ret) {
           __kernel_termios *ktermios = reinterpret_cast<__kernel_termios*>(arg);
           ktermios->c_iflag = _termios.c_iflag;
           ktermios->c_oflag = _termios.c_oflag;
           ktermios->c_cflag = _termios.c_cflag;
           ktermios->c_lflag = _termios.c_lflag;
           ktermios->c_line = _termios.c_line;
           memcpy(&ktermios->c_cc[0], &_termios.c_cc[0], KERNEL_NCCS * sizeof (cc_t));
       }
       return ret;
    } else {
       return ioctl(fd, command, arg);
    }
}
#endif

#define __NR_sys_fcntl __NR_fcntl
// The fcntl system call passes its third argument in a full register, and
// for the lock commands it is a pointer. Read it as unsigned long and hand
// fcntl() the type the command defines, so its variadic read matches.
#if CONF_syscall_sys_fcntl
static int sys_fcntl(int fd, int cmd, unsigned long arg)
{
    switch (cmd) {
    case F_GETLK:
    case F_SETLK:
    case F_SETLKW:
        return fcntl(fd, cmd, reinterpret_cast<struct flock *>(arg));
    case F_DUPFD:
    case F_DUPFD_CLOEXEC:
    case F_SETFD:
    case F_SETFL:
    case F_SETOWN:
        return fcntl(fd, cmd, static_cast<int>(arg));
    default:
        return fcntl(fd, cmd);
    }
}
#endif

struct sys_sigset {
    const sigset_t *ss;     /* Pointer to signal set */
    size_t          ss_len; /* Size (in bytes) of object pointed to by 'ss' */
};

#if CONF_syscall_pselect6
static int pselect6(int nfds, fd_set *readfds, fd_set *writefds,
                   fd_set *exceptfds, struct timespec *timeout_ts,
                   sys_sigset* sigmask)
{
    // As explained in the pselect(2) manual page, the system call pselect accepts
    // pointer to a structure holding pointer to sigset_t and its size which is different
    // from the glibc version of pselect().
    // On top of this, the Linux pselect6() system call modifies its timeout argument
    // unlike the glibc pselect() function. Our implementation below is to great extent
    // similar to that of pselect() in core/select.cc
    sigset_t origmask;
    struct timeval timeout;

    if (timeout_ts) {
        timeout.tv_sec = timeout_ts->tv_sec;
        timeout.tv_usec = timeout_ts->tv_nsec / 1000;
    }

    if (sigmask) {
        sigprocmask(SIG_SETMASK, sigmask->ss, &origmask);
    }

    auto ret = select(nfds, readfds, writefds, exceptfds,
                                        timeout_ts == NULL? NULL : &timeout);
    if (sigmask) {
        sigprocmask(SIG_SETMASK, &origmask, NULL);
    }

    if (timeout_ts) {
        timeout_ts->tv_sec = timeout.tv_sec;
        timeout_ts->tv_nsec = timeout.tv_usec * 1000;
    }
    return ret;
}
#endif

#if CONF_syscall_tgkill
static int tgkill(int tgid, int tid, int sig)
{
    // On Linux tid<=0 and tgid<=0 are malformed arguments -> EINVAL (ESRCH is
    // reserved for well-formed IDs that simply do not exist).
    if (tid <= 0 || tgid <= 0) {
        errno = EINVAL;
        return -1;
    }
    // OSv is a single process, so the only valid thread-group id is our own.
    if (tgid != getpid()) {
        errno = ESRCH;
        return -1;
    }
    // The self case is the common one (raise()/abort()); deliver directly.
    if (tid == gettid()) {
        return kill(getpid(), sig);
    }
    // Targeting another thread: verify the thread exists, then deliver via the
    // process-wide signal path.  OSv delivers signals process-wide rather than
    // to one specific thread, so the signal is handled by the process (a waiter
    // or a fresh handler thread) rather than strictly by `tid`; this is the
    // same approximation kill() already makes, and is far better than the
    // previous ENOSYS for a valid live tid.
    //
    // Use with_thread_by_id() rather than find_by_id(): it holds the thread
    // map lock for the duration, so the thread cannot be freed out from under
    // the existence check (find_by_id returns a pointer with no such guarantee).
    bool exists = false;
    sched::with_thread_by_id((unsigned)tid, [&exists] (sched::thread *t) {
        exists = (t != nullptr);
    });
    if (exists) {
        return kill(getpid(), sig);
    }
    errno = ESRCH;
    return -1;
}
#endif

#define __NR_sys_getdents64 __NR_getdents64
extern "C" ssize_t sys_getdents64(int fd, void *dirp, size_t count);

// io_uring syscalls
extern "C" long sys_io_uring_setup(unsigned entries, struct io_uring_params *params);
extern "C" int sys_io_uring_enter(int fd, unsigned to_submit, unsigned min_complete,
                                   unsigned flags, const void *sig, size_t sigsz);
extern "C" int sys_io_uring_register(int fd, unsigned opcode, void *arg, unsigned nr_args);

extern long arch_prctl(int code, unsigned long addr);

#if CONF_syscall_sys_brk
#define __NR_sys_brk __NR_brk
void *get_program_break();
static long sys_brk(void *addr)
{
    // The brk syscall is almost the same as the brk() function
    // except it needs to return new program break on success
    // and old one on failure
    void *old_break = get_program_break();
    if (!brk(addr)) {
        return reinterpret_cast<long>(get_program_break());
    } else {
        return reinterpret_cast<long>(old_break);
    }
}
#endif

#define __NR_utimensat4 __NR_utimensat
extern int utimensat4(int dirfd, const char *pathname, const struct timespec times[2], int flags);
#endif

TRACEPOINT(trace_syscall_futex, "%d <= %p %d %d %p %p %d", int, int *, int, int, const struct timespec *, int *, uint32_t);
#if CONF_core_syscall
#include <osv/syscall_tracepoints.cc>
#endif

OSV_LIBC_API long syscall(long number, ...)
{
    // Save FPU state and restore it at the end of this function
    sched::fpu_lock fpu;
    SCOPE_LOCK(fpu);

    switch (number) {
    SYSCALL6(futex, int *, int, int, const struct timespec *, int *, uint32_t);
#if CONF_core_syscall
#include <osv/syscalls.cc>
#endif
    }

    debug_always("syscall(): unimplemented system call %d\n", number);
    errno = ENOSYS;
    return -1;
}
long __syscall(long number, ...)  __attribute__((alias("syscall")));

#ifdef __x86_64__
// In x86-64, a SYSCALL instruction has exactly 6 parameters, because this is the number of registers
// alloted for passing them (additional parameters *cannot* be passed on the stack). So we can get
// 7 arguments to this function (syscall number plus its 6 parameters). Because in the x86-64 ABI the
// seventh argument is on the stack, we must pass the arguments explicitly to the syscall() function
// and can't just call it without any arguments and hope everything will be passed on
extern "C" long syscall_wrapper(long number, long p1, long p2, long p3, long p4, long p5, long p6)
#endif
#ifdef __aarch64__
// In aarch64, the first 8 parameters to a procedure call are passed in the x0-x7 registers and
// the parameters of syscall call (SVC intruction) in are passed in x0-x5 registers and syscall number
// in x8 register before. To avoid shuffling the arguments around we make syscall_wrapper()
// accept the syscall parameters as is but accept the syscall number as the last 7th argument which
// the code in entry.S arranges.
extern "C" long syscall_wrapper(long p1, long p2, long p3, long p4, long p5, long p6, long number)
#endif
{
#ifdef __x86_64__
    // Switch TLS register if necessary
    arch::tls_switch tls_switch;
#endif

    int errno_backup = errno;
    // syscall and function return value are in rax
    auto ret = syscall(number, p1, p2, p3, p4, p5, p6);
    int result = -errno;
    errno = errno_backup;
    if (ret < 0 && ret >= -4096) {
        return result;
    }
    return ret;
}

extern "C" int is_selinux_enabled()
{
    return 0;
}
