/*
 * Copyright (C) 2026 Greg Burd
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 *
 * fork_thread(): create a child thread that resumes in fork()'s CALLER, on a
 * private copy of the parent's user stack, returning 0 from fork() in the child.
 * The x86-64 arch half of the fork() emulation (see documentation/fork.md).
 *
 * fork() (libc/process/fork.cc) captures, at its entry, the caller's context
 * (osv::fork_resume_ctx): the callee-saved registers rbx, rbp and r12-r15 the
 * caller keeps its locals in across the call, the caller's stack pointer as a
 * return from fork() would leave it, and the return address.  We copy the
 * parent stack region [rsp .. stack_base) into a fresh stack, bias rsp, and
 * each of those registers that points into that region, into the copy, and
 * start a child thread whose trampoline restores the context, sets rax=0, and
 * jumps to the return address: the child returns from fork() with value 0 on
 * its own private stack, in the caller, with the caller's registers.
 */

#include "arch.hh"
#include "tls-switch.hh"
#include <errno.h>
#include <string.h>
#include <cstdlib>
#include <osv/sched.hh>
#include <osv/fork.hh>

// Prepares the child thread for user code (defined in libc/pthread.cc).
extern "C" void __osv_fork_child_start();

sched::thread *fork_thread(void *caller_ret, void *caller_sp,
                           void *resume_ctx, void **out_stack_to_free)
{
    auto ctx = static_cast<osv::fork_resume_ctx*>(resume_ctx);
    auto parent = sched::thread::current();
    auto parent_pinned_cpu = parent->pinned() ? sched::cpu::current() : nullptr;

    // A fork child forking again runs on its own copy of its parent's stack.
    auto si = parent->get_running_stack_info();
    char *stack_base = static_cast<char*>(si.begin) + si.size;
    char *sp = static_cast<char*>(caller_sp);
    if (sp < static_cast<char*>(si.begin) || sp > stack_base) {
        return nullptr;   // caller SP not within the known user stack
    }
    size_t stack_size = si.size;

    char *child_stack_mem = static_cast<char*>(malloc(stack_size));
    if (!child_stack_mem) {
        return nullptr;
    }
    // Copy ONLY the live top of the stack, [caller_sp .. stack_base), into the
    // TOP of the child buffer.  App (pthread) stacks are demand-paged: only the
    // used top is mapped, so copying from si.begin would fault on the first
    // unmapped page.  Keeping the copy at the top of the child buffer preserves
    // the base-relative bias so a biased SP resolves correctly.
    char *child_base = child_stack_mem + stack_size;
    ptrdiff_t bias = child_base - stack_base;
    size_t live = static_cast<size_t>(stack_base - sp);
    memcpy(child_base - live, sp, live);

    // The child resumes with the caller's context, its stack pointer moved
    // into the copy.  So is every callee-saved register that points into the
    // copied region: the frame pointer, through which the caller addresses
    // its locals, and the address of any local the caller keeps in a register
    // across the call.  Left alone, the child would read the parent's frame,
    // which the parent goes on to reuse, and write into it.  A register that
    // holds an integer in that range would be moved too.  Pointers into the
    // copy that are stored in memory, such as the frame pointers saved further
    // up, still point at the parent's stack.
    (void)caller_ret;
    osv::fork_resume_ctx rc = *ctx;
    rc.rsp += bias;
    for (auto reg : {&rc.rbx, &rc.rbp, &rc.r12, &rc.r13, &rc.r14, &rc.r15}) {
        char *v = reinterpret_cast<char*>(*reg);
        if (v >= sp && v < stack_base) {
            *reg += bias;
        }
    }
    char *stack_to_free = child_stack_mem;

    // TLS handling.  The child is a real OSv sched::thread, so its constructor
    // already ran setup_tcb() and installed a FRESH, private OSv TLS block
    // (with its own errno and all libc __thread state).  Two cases:
    //
    //  (1) The app uses OSv's libc TLS (the normal dynamically-linked path,
    //      app_tcb == 0): the child's own fresh TCB is exactly right -- do NOT
    //      touch fsbase, let the child run on its private per-thread TLS.  This
    //      is the clean case and fork() "just works" for TLS.
    //  (2) The app installed its own TCB via arch_prctl(SET_FS) (app_tcb != 0,
    //      e.g. a glibc binary's __libc_setup_tls): the child would need a
    //      private COPY of that app TCB.  We do not duplicate it here yet;
    //      the child inherits the parent's app_tcb (shared), which is the
    //      documented multi-process-glibc limitation.  A musl app built against
    //      OSv's libc takes path (1) and avoids this entirely.
    u64 parent_app_tcb = parent->get_app_tcb();

    auto t = sched::thread::make([rc, parent_app_tcb] {
        // Only override the child's own (fresh) TLS if the parent had installed
        // an app TCB via arch_prctl; otherwise keep the child's private OSv TCB.
        if (parent_app_tcb) {
            arch::set_fsbase(parent_app_tcb);
        }
        __osv_fork_child_start();
        // Restore the caller's callee-saved registers and stack pointer and
        // resume in fork()'s caller with return value 0.  All loads are based
        // off rax, which holds the address of a local copy of the context and
        // is not one of the restored registers, and rsp is loaded last, so the
        // sequence never clobbers its own base.  The offsets match struct
        // fork_resume_ctx { rbx, rbp, r12, r13, r14, r15, rsp, rip }.
        osv::fork_resume_ctx c = rc;
        asm volatile
          ("movq %0, %%rax        \n\t"  // rax = &c
           "movq  0(%%rax), %%rbx \n\t"
           "movq  8(%%rax), %%rbp \n\t"
           "movq 16(%%rax), %%r12 \n\t"
           "movq 24(%%rax), %%r13 \n\t"
           "movq 32(%%rax), %%r14 \n\t"
           "movq 40(%%rax), %%r15 \n\t"
           "movq 56(%%rax), %%rcx \n\t"  // rcx = the return address
           "movq 48(%%rax), %%rsp \n\t"  // the caller's rsp, in the copy
           "xorq %%rax, %%rax     \n\t"  // fork() returns 0 in the child
           "jmpq *%%rcx           \n\t"  // resume in fork()'s caller
           : : "r"(&c) : "rax", "rcx", "memory");
    }, sched::thread::attr().
        stack(4096 * 4).
        // Detached: nobody join()s the fork child (the parent reaps it via the
        // pid registry / waitpid, not sched::thread::join).  A detached thread
        // is handed to the reaper on completion, which runs our set_cleanup()
        // (freeing the copied stack and disposing the thread object, releasing
        // its application_runtime reference).  Without this the thread object
        // (and its app_runtime shared_ptr) would leak and OSv would hang at
        // shutdown -- see the cleanup comment in libc/process/fork.cc.
        detached(),
        false,
        true);
    t->set_app_tcb(parent->get_app_tcb());
    t->set_running_stack_info({child_stack_mem, stack_size});
    if (parent_pinned_cpu) {
        t->pin(parent_pinned_cpu);
    }
    // The caller (fork.cc) owns the single cleanup; hand back the copied user
    // stack so it can be freed when the child is reaped.
    if (out_stack_to_free) {
        *out_stack_to_free = stack_to_free;
    }
    return t;
}
