# fork() on OSv

OSv is a single-address-space unikernel: all threads of all applications share
one address space, with no MMU-enforced process isolation. This is deliberate,
it is where OSv's performance comes from.

With `CONF_fork` enabled, OSv provides `fork()` as a new OSv thread (the
"child") that runs in its **own address space**: the parent's private writable
mappings (globals, its stack, `mmap()`ed and `malloc()`ed memory) become
copy-on-write in both, so writes stay private to whichever side made them,
while `MAP_SHARED` and SysV shared memory stay shared. The kernel half of the
page tables is shared by every address space, so OSv code and the kernel heap
look the same from all of them. This
document describes what works, what does not, and why.

## Off by default: the `fork` configure flag

All of the fork() machinery - the fork()/vfork()/execve()/waitpid()
implementations and the per-child address space - is gated behind the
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
  parent and `0` to the child, exactly like Linux. The child gets the parent's
  user stack at the **same virtual addresses** on private pages, so saved frame
  pointers, return addresses and pointers into the stack stay valid, and the
  child can unwind as deep as it likes.

- **Private memory.** The child's writes to its globals, its stack and memory
  it inherited from `mmap()` or `malloc()` are not seen by the parent, and the
  parent's later writes are not seen by the child. `malloc()` in an
  application thread serves memory from a copy-on-write arena in the
  application range rather than from the kernel heap.
  `MAP_SHARED` mappings and SysV shared memory are the same pages in both.

- **`fork()` + `execve()`.** The child calls `execve()`, which launches the
  requested program as a fresh OSv application (its own ELF namespace) and makes
  the child thread that program's driver; a successful `execve()` never returns,
  as on Linux. The thread returns to the main address space and the child's
  address space is freed. The parent is a separate thread and is unaffected.
  The exec'd program keeps the child's view of the file descriptors: closing
  one it inherited leaves the parent's open, and the descriptors it opens are
  closed when the parent reaps it.  `execve()` closes the descriptors marked
  close-on-exec (`O_CLOEXEC`, `FD_CLOEXEC`, `dup3()`, `F_DUPFD_CLOEXEC`,
  `pipe2()`), and the flag belongs to the descriptor number, as on Linux.

- **A descriptor table per process.** OSv has one descriptor table, and a
  child sees the parent's descriptors through it.  A child's `dup2()` or
  `dup3()` onto a number, and its `close()` of a number it inherited, change
  that number in the child (and the processes it forks later) only, so a child
  can redirect 0, 1 and 2 before an `execve()` without touching the parent's.
  A child's `close()` of a number it never had (one the parent opened after
  the fork) fails with `EBADF`, as on Linux.
  A child gets its own 0, 1 and 2 at `fork()`, so a later redirect in the
  parent does not reach it.  A number a child closed is free in the child: its
  next `open()` can take it.
  It also keeps the child's pid, has interval timers of its own, and gets its
  own signal dispositions, reset as POSIX `execve()` resets them: a caught
  signal goes back to `SIG_DFL`, an ignored one stays ignored.  `kill()` of
  the child runs the program's handler.
  A signal handler of an exec'd program runs on a thread of its own, beside the
  program's threads rather than interrupting one, and must not itself call
  `execve()`.  The program has not ended until each such handler has
  returned.

- **`waitpid()` / `wait4()` / `wait()`.** The parent reaps a child's exit status
  (Linux-encoded, use `WIFEXITED`/`WEXITSTATUS`). `WNOHANG` is supported.
  `SIGCHLD` is raised to the parent when a child exits.

- **`vfork()`.** Maps to `fork()`: the child gets a copy-on-write address space
  rather than borrowing the parent's, which a correct vfork() caller cannot tell
  apart.

- **`_exit()` / `exit()` in a child** ends only that child "process" (thread /
  app) and records its status for the parent, rather than shutting down the
  whole unikernel (which is what a top-level `exit()` still does).  In a
  program a child exec'd, `exit()` in the main thread records the status and
  ends that thread as a return from `main()` does: the program ends, and the
  parent's `waitpid()` returns, once its other threads have ended too (a
  joinable thread nobody joins keeps it waiting, as after a return from
  `main()`).  `exit()` in another thread of an exec'd program still shuts
  down OSv.  As everywhere in OSv, `exit()` neither runs the handlers
  `atexit()` registered nor flushes stdio streams: data a program leaves in a
  `FILE` buffer is lost.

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

- **Other threads' stacks.** The stacks of the parent's other threads (and any
  `mmap(MAP_STACK)` region) are shared with the child, not copied: OSv runs
  kernel code on thread stacks with interrupts off, where a copy-on-write fault
  is not allowed. The child is single-threaded and normally never touches them,
  but a pointer it inherits into another thread's stack sees that thread's live
  data.

- **Isolation from the kernel.** Copy-on-write separates application memory
  only. The kernel, its heap and its data structures are shared by every
  address space, as for any OSv thread: a child is not protected from the
  kernel, or the kernel from it, the way a Linux process is.

- **`pthread_atfork()` child handlers do not run.** `fork()` runs the prepare
  handlers before it creates the child and the parent handlers after, in the
  parent, but it does not run the child handlers. In a copy-on-write child a
  mutex that a prepare handler locked is copied locked, and its owner is the
  parent's forking thread, which the child is not: the child handler's unlock
  would fail OSv's owner check (POSIX's own example,
  `pthread_atfork(lock, unlock, unlock)`, aborts), and without the child
  handler a child that later takes that mutex blocks forever. The one library
  in an OSv image known to register handlers is OpenZFS's libuutil (its
  `uu_lockup`, `uu_release` and `uu_release_child`), which the `zpool` and
  `zfs` commands load. Its handlers are registered only while those commands
  run: when they exit, their objects unload and the handlers are dropped with
  them, so none are registered when PostgreSQL, started after them, forks.

- **Signals and child pids.** Each child has its own pid: `getpid()` returns
  it, `wait()` and `waitpid(-1)` reap only the caller's own children, and
  `kill(child_pid, sig)` runs the handler the child installed, in the child's
  address space. But a signal whose action is the default and would end a
  Linux process (`SIGTERM`, `SIGKILL` and the like) powers off OSv, not only
  the child, so a parent cannot terminate a child with `kill()`.  A default
  action that would end a program a child exec'd has no effect at all.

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

- **aarch64.** Offered as on x86-64: each child has its own address space,
  and the context switch loads the target thread's TTBR0 page-table root.

## Implementation

- `libc/process/fork.cc` - `fork()`/`vfork()`, the child registry, and the
  `waitpid()` backend + `SIGCHLD` notification.
- `core/mmu.cc` - `mmu::address_space` and `clone_address_space()`: copies the
  parent's vmas into the child's address space, write-protects private
  writable pages in both for copy-on-write, and maps the forking thread's
  stack at the same addresses on private pages.
- `arch/x64/fork.cc` - `fork_thread()`: creates the child thread in the new
  address space and has it restore the caller's registers that `fork()`
  captured and return `0` from `fork()`.
- `arch/x64/arch-switch.hh` - the context switch loads the target thread's
  page-table root when its address space differs from the current one.
- `libc/process/execve.cc` - `execve()` via `osv::application::run()`.
- `libc/process/waitpid.cc` - `wait`/`waitpid`/`wait4`.
- `runtime.cc` - `exit()` ends a child rather than shutting down OSv.
- `linux.cc` - `sys_clone()` routes the non-`CLONE_THREAD` (fork) case here.

## Guidance

OSv does not support `system()`, `popen()` or `posix_spawn()`: `system()`
and `popen()` are stubs that warn and fail, and there is no shell to run a
command line.  A program that needs to run a helper can start it from C++
with `osv::run()` or `osv::application::run()` (`<osv/run.hh>`,
`<osv/app.hh>`), which run it in the same address space and skip the stack
copy entirely, or, when built with `conf_fork=1`, with `fork()`, `dup2()` of
the pipes it wants onto 0, 1 and 2, and `execve()`.
Use `fork()` for compatibility with existing Linux programs that expect it,
within the limitations above.
