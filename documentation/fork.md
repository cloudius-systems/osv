# fork() on OSv

OSv is a single-address-space unikernel: all threads of all applications share
one address space, with no MMU-enforced process isolation. This is deliberate,
it is where OSv's performance comes from. It also means Linux `fork()`, which
gives the child a **private copy-on-write duplicate of the parent's entire
address space**, cannot be implemented literally.

OSv instead provides a **thread-backed fork() emulation** that supports the
common, compatible subset of fork semantics. This document describes what works,
what does not, and why.

## Off by default: the `fork` configure flag

All of the fork() machinery - the fork()/vfork()/execve()/waitpid()
implementations and the private user-stack copy - is gated behind the
`CONFIG_fork` kconfig option (make variable `conf_fork`),
which defaults to **n**. When it is disabled (the default), NONE of this code
is compiled into the kernel: the fork object files are excluded from the build,
fork()/vfork() return ENOSYS as before, and OSv behaves exactly as it did with
no change to its single-address-space model or performance. Build with
`conf_fork=1` (or enable "Include fork() support" in `make menuconfig`) only for
workloads that need fork(). This keeps the default OSv unchanged while offering
fork() to those who require it.

## What works

- **`fork()` twin return.** `fork()` creates a new OSv thread (the "child") that
  resumes at the `fork()` call site. `fork()` returns the child's pid to the
  parent and `0` to the child, exactly like Linux. The child runs on a **private
  copy of the parent's user stack**, so parent and child have independent local
  variables and call chains after the return. It resumes with the caller's
  callee-saved registers and stack pointer, as a return from `fork()` would
  leave them, so the caller's locals in registers and in its frame read back
  the same in the child.

- **`fork()` + `execve()`.** The child calls `execve()`, which launches the
  requested program as a fresh OSv application (its own ELF namespace) and makes
  the child thread that program's driver; a successful `execve()` never returns,
  as on Linux. The parent is a separate thread and is unaffected.

- **`waitpid()` / `wait4()` / `wait()`.** The parent reaps a child's exit status
  (Linux-encoded, use `WIFEXITED`/`WEXITSTATUS`). `WNOHANG` is supported.
  `SIGCHLD` is raised to the parent when a child exits.

- **`vfork()`.** Maps to `fork()`. Because the child already shares the parent's
  address space, this actually matches vfork's contract ("the child borrows the
  parent's memory until it execs or exits") more faithfully than it matches
  fork's copy contract.

- **`_exit()` / `exit()` in a child** ends only that child "process" (thread /
  app) and records its status for the parent, rather than shutting down the
  whole unikernel (which is what a top-level `exit()` still does).

## What does NOT work (and why)

- **Shared TLS (thread-local storage) - only for apps that install their own
  TCB.** A forked child is a real OSv thread, so it gets its OWN fresh, private
  OSv TLS block (its own `errno` and libc `__thread` state) automatically. For a
  program that uses OSv's (musl-derived) libc the normal way, fork() TLS "just
  works" - the child does not share the parent's TLS. The exception is a program
  that installs its OWN thread pointer via `arch_prctl(ARCH_SET_FS)` (e.g. a
  glibc-ABI binary's `__libc_setup_tls`): OSv records that as `app_tcb`, and the
  fork child currently inherits the SAME `app_tcb` (shared), which collides. The
  fix for such binaries is to build them against OSv's own musl libc instead of
  glibc, so they take the clean per-thread-TLS path. (This was the wall stock
  glibc-built PostgreSQL hit; a musl build avoids it.)

- **Memory isolation.** The child shares the parent's heap and global variables
  (only the stack is copied). A child that **writes** to shared globals or
  heap-allocated data expecting a private copy will affect the parent. Code that
  only reads shared state and writes to its own fds or freshly-`malloc`'d memory
  before `exec`/`_exit` is fine; code that mutates shared state after fork is
  not. This cannot be fixed without adding process isolation to OSv.

- **`fork()` as a memory snapshot** (e.g. Redis `BGSAVE`, a GC that forks to walk
  a frozen heap). These rely on the child seeing a *frozen* copy of the parent's
  memory at fork time. On OSv the child sees live, shared memory. This is a
  silent behavioral difference (it cannot be detected at the syscall boundary)
  and is **unsupported**.

- **Stack-internal pointers.** Because the child's stack is a byte copy of the
  parent's biased to a new address, a pointer stored on the stack that points
  *into the same stack* still points at the parent's stack in the child. The
  caller's registers are fixed up (its stack pointer, and each callee-saved
  register that points into the copied stack, such as its frame pointer, are
  moved into the copy), but pointers stored in memory, such as the frame
  pointers saved further up the copy, are not. So the child is safe only in
  the function that called `fork()`: once it returns from that function (a
  wrapper that calls `fork()` and returns its result, such as PostgreSQL's
  `fork_process()`), it runs on the parent's frames. The fork+exec and
  fork+work-then-_exit patterns, where the caller of `fork()` execs or exits,
  do not hit this.

- **`pthread_atfork()` child handlers do not run.** `fork()` runs the prepare
  handlers before it creates the child and the parent handlers after, in the
  parent, but it does not run the child handlers. A child handler usually
  resets state that the child got as a copy, such as a lock that the prepare
  handler took; here the child would act on the parent's own data, on another
  thread, while the parent runs its parent handlers. (POSIX's own example,
  `pthread_atfork(lock, unlock, unlock)`, would unlock the parent's mutex
  twice, from two threads.)

- **One pid for every process.** `getpid()` returns the same pid in every
  process, so `wait()` and `waitpid(-1)` in a child can reap any fork child in
  the system, its own siblings included, and a child that has no children of
  its own waits for itself instead of failing with `ECHILD`.
  `kill(child_pid, sig)` fails with `ESRCH`, so a parent cannot signal or
  terminate a child.

- **`clone()` with namespace-unshare flags** (`CLONE_NEWNS`, `CLONE_NEWPID`,
  etc.) returns `ENOSYS` - there are no namespaces to unshare.

- **`fork()` issued as a raw `clone` syscall** (a statically linked program, or a
  dynamic loader that invokes the `clone` syscall directly rather than going
  through libc's `fork()`). The supported and tested path is the libc
  `fork()`/`vfork()` entry point: it captures the caller's return address and
  stack (`__builtin_return_address`/`__builtin_frame_address`) so the child
  resumes exactly at the application's `fork()` call site on its private stack.
  A `syscall(SYS_clone, ...)` with fork semantics (no `CLONE_THREAD`) is routed
  through `sys_clone()` to the same `fork()`, but the child then resumes inside
  the syscall trampoline rather than at the application's own `syscall`
  instruction, and the full user-register/`sp` state is not restored the way
  the thread `clone` path does it (`clone_thread()` carries extra assembly for
  exactly this). So a direct-`clone` fork is currently **untested and
  unsupported**; a program that expects it should be built against OSv's musl
  libc so its `fork()` takes the supported libc path. Supporting the raw-syscall
  fork properly (teaching the arch `clone`/`fork` trampoline to restore the
  caller's registers for the fork flavor) is a planned follow-up.

- **aarch64.** Not yet offered: `CONFIG_fork` depends on x86-64, so on aarch64
  `fork()` and `vfork()` return `ENOSYS` whatever `conf_fork` says. There is no
  aarch64 `fork_thread()` yet.

## Implementation

- `libc/process/fork.cc` - `fork()`/`vfork()`, the child registry, and the
  `waitpid()` backend + `SIGCHLD` notification.
- `arch/x64/fork.cc` - `fork_thread()`: allocates a fresh stack, copies the
  parent's current user stack into it, and returns a child thread that installs
  the copied stack, restores the caller's registers that `fork()` captured, and
  returns `0` from `fork()`.
- `libc/process/execve.cc` - `execve()` via `osv::application::run()`.
- `libc/process/waitpid.cc` - `wait`/`waitpid`/`wait4`.
- `runtime.cc` - `exit()` ends a child rather than shutting down OSv.
- `linux.cc` - `sys_clone()` routes the non-`CLONE_THREAD` (fork) case here.

## Guidance

For spawning helper programs, OSv has neither `posix_spawn()` nor a working
`system()`: `system()` and `popen()` are stubs that warn and fail. A program
that needs to run a helper can start it from C++ with `osv::run()` or
`osv::application::run()` (`<osv/run.hh>`, `<osv/app.hh>`), which run it in
the same address space and skip the stack copy entirely, or, when built with
`conf_fork=1`, with `fork()`+`execve()`. A `popen()`/`system()` built on
`fork()` would not behave as on Linux either: OSv's standard streams are
shared, so a child's `dup2()` onto fd 1 would also change the parent's fd 1.
Use `fork()` for compatibility with existing Linux programs that expect it,
within the limitations above.
