/*
 * Copyright (C) 2026 Greg Burd
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

#ifndef OSV_FORK_HH
#define OSV_FORK_HH

#include <sys/types.h>
#include <osv/app.hh>

namespace mmu { struct address_space; }
namespace sched { class thread; }

// fork() emulation on OSv.
//
// See documentation/fork.md for what works and what does not.
//
//  * fork() runs the child as an OSv thread in its own address space: the
//    parent's private writable mappings (globals, its own stack, mmap()ed
//    and malloc()ed memory) are copy-on-write in both, MAP_SHARED and SysV
//    shm stay shared, and the child inherits the parent's fds. Both return
//    from fork() with their own local variables and return address (the
//    classic "fork returns twice").
//  * fork()+execve() works: the child execve()s a new program (which OSv runs
//    as a fresh application/ELF-namespace) and the parent waitpid()s for it.
//  * waitpid()/wait4() reap the child's exit status; SIGCHLD is raised to the
//    parent on child exit.
//
// The kernel and its heap are shared by every address space, so a child is
// isolated from its parent's application memory, not from the kernel.
// malloc() in an application thread uses a copy-on-write arena instead.

namespace osv {
namespace fork {

// The fork process the current thread belongs to, with a reference held, or
// nullptr for the top-level application and the kernel.  execve() in a fork
// child passes it to sched::thread::set_fork_process(), so the exec'd program
// keeps the child's view of the file descriptors.
void *hold_current_process();
// Give the program process @proc (hold_current_process()) is about to exec its
// signal dispositions: the caller's, reset as POSIX execve() resets them.
// Called by execve() before it starts the program.
void exec_signal_actions(void *proc);
// Close the calling fork process's close-on-exec descriptors.  Called by
// execve() before it starts the program.
void exec_close_cloexec();
// The program the calling thread exec'd has ended: from now on kill() runs no
// handler of it, and on return none runs, so that the program can be
// unloaded.  NB: a signal handler that calls it waits for itself.
void exec_program_ended();

// Register a fork() child of @parent_pid with child pid @child_pid.  Called in
// the PARENT before the child thread is started, so the entry is present in the
// registry by the time the parent (or the child's exit path) looks it up; this
// ordering is what makes the wait*() lookup race-free.  Sets up the child's
// exit hook so the parent's waitpid() can reap it.
void register_child(pid_t child_pid, pid_t parent_pid);

// Map/unmap a fork child's pid <-> its address space.  Lets getpid() report a
// per-child pid and lets kill(pid, SIGURG) route the latch-wakeup handler into
// the target child's address space.
// @t is the child's thread, which a signal from another process interrupts
// (see hold_pid_thread()).  unregister_pid() waits until no kill() holds it.
void register_pid(pid_t pid, mmu::address_space *as, sched::thread *t);
void unregister_pid(pid_t pid, mmu::address_space *as);

// The pid of the process the current thread belongs to (a fork child's distinct
// pid, or OSV_PID for the top-level app / kernel).  getpid() routes here.
pid_t pid_for_current();

// The address space of fork child @pid with a use held (release it with
// mmu::as_release), or nullptr if @pid is not a fork child or its address
// space is retired.  *@registered is true if @pid is a fork child at all.
mmu::address_space *hold_as_for_pid(pid_t pid, bool *registered);

// The thread of fork child @pid, kept alive until release_pid_thread(@pid),
// or nullptr if @pid is not a registered fork child.
sched::thread *hold_pid_thread(pid_t pid);
void release_pid_thread(pid_t pid);

// Make child @child_pid waitable, with the status its exit() recorded or else
// @status (encoded WIFEXITED-style), wake any waiter, and raise SIGCHLD to the
// parent.  Called once the child's resources have been released.
void child_exited(pid_t child_pid, int status);

// waitpid(2)/wait4(2) backend: block (unless WNOHANG) for a child of the
// current thread to exit, reap it, and return its pid.  Returns -1/ECHILD if
// the caller has no matching children.
pid_t wait_child(pid_t pid, int *status, int options);

// If the current thread is a fork() child (or an exec'd child app), record its
// exit @status for the parent's waitpid() and return true so exit() ends only
// this thread instead of shutting down OSv.  The parent is notified (waitpid,
// SIGCHLD) once the child is torn down.
// Returns false for the top-level application (exit() shuts down as before).
bool exit_current_child(int status);

} // namespace fork
} // namespace osv

// The syscall/libc entry points.
extern "C" pid_t fork(void);
extern "C" pid_t vfork(void);

#ifdef __x86_64__
namespace osv {
// The context a fork child resumes with in fork()'s caller, as a return from
// fork() would leave it: the callee-saved registers the caller keeps its
// locals in across the call (rbx, rbp, r12-r15), the caller's stack pointer
// after the return, and the return address.  The child is a different thread
// that never runs fork()'s epilogue, so without these it would resume with the
// registers its own thread start left.  Captured at fork() entry, where the
// registers still hold the caller's values; restored by the child trampoline
// (arch/x64/fork.cc).
struct fork_resume_ctx {
    unsigned long rbx, rbp, r12, r13, r14, r15, rsp, rip;
};
} // namespace osv
#endif

#ifdef __aarch64__
namespace osv {
// aarch64 machine context a forked child must resume with so it continues in
// fork()'s caller EXACTLY as a normal `ret` from fork() would -- restoring all
// AAPCS64 callee-saved registers (x19-x28, the frame pointer x29) the caller
// relies on across the call, plus the stack pointer and the return address
// (x30).  Same rationale as x86 (see above): fork() does NOT return normally in
// the child (the child is a separate OSv thread resumed by a trampoline), so
// unless these are restored the caller resumes with fork()'s internal register
// values -> a deep call chain keeping live values in callee-saved regs across
// fork() computes garbage, and saved frame pointers / &locals on the stack must
// resolve to the SAME virtual addresses (which clone_address_space privatizes
// into the child as private copies).  Captured at fork() entry; restored by the
// child trampoline (arch/aarch64/fork.cc).
struct fork_resume_ctx {
    unsigned long x19, x20, x21, x22, x23, x24, x25, x26, x27, x28;
    unsigned long fp;   // x29
    unsigned long sp;   // caller's stack pointer (parent's exact SP)
    unsigned long pc;   // x30 / return address into fork()'s caller
};
} // namespace osv
#endif

#endif // OSV_FORK_HH
