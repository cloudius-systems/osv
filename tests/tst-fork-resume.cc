/*
 * Copyright (C) 2026 Greg Burd
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

// A fork child must resume in fork()'s caller with the caller's registers and
// stack pointer, as a return from fork() would leave them: the caller keeps
// its locals in callee-saved registers and in its stack frame across the
// call, and reads them back afterwards.  Each check forks, and the child
// _exit()s with one bit set for each value it read back wrong, which the
// parent reads with waitpid():
//  - five longs that the caller holds across fork() (in registers, if the
//    compiler puts them there; the asm keeps them live in some register) and
//    a char array in the caller's frame;
//  - a pointer to a local array that the caller holds in a register across
//    fork(): in the child it must point at the child's copy of the array, and
//    a write through it must not reach the parent's;
//  - fork() called from a helper that keeps a local in its frame across the
//    call: the child's write to it must not reach the parent's copy, and a
//    value the helper's caller holds in a register must survive.  In the
//    child, only the frame of fork()'s caller (the helper) is moved into the
//    copy; once the child returns from the helper it runs on its parent's
//    frames (documentation/fork.md, "Stack-internal pointers"), so the
//    helper returns what it found in registers, and the child _exit()s in the
//    helper's caller without reading or writing that caller's frame.

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static int tests, fails;

static void check(bool ok, const char *what)
{
    tests++;
    if (!ok) {
        fails++;
    }
    printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
}

// Returns the child's exit status, or 0x100 if it did not exit normally.
static int wait_status(pid_t pid)
{
    int status = 0;
    if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status)) {
        return 0x100;
    }
    return WEXITSTATUS(status);
}

__attribute__((noinline)) static int locals_across_fork()
{
    long a = 0x1111, b = 0x2222, c = 0x3333, d = 0x4444, e = 0x5555;
    char buf[32];
    strcpy(buf, "the caller's array");
    // Keep the five values in registers across the call.
    asm volatile("" : "+r"(a), "+r"(b), "+r"(c), "+r"(d), "+r"(e));
    pid_t pid = fork();
    asm volatile("" : "+r"(a), "+r"(b), "+r"(c), "+r"(d), "+r"(e));
    int wrong = (a != 0x1111) | (b != 0x2222) << 1 | (c != 0x3333) << 2 |
                (d != 0x4444) << 3 | (e != 0x5555) << 4 |
                (strcmp(buf, "the caller's array") != 0) << 5;
    if (pid == 0) {
        _exit(wrong);
    }
    if (pid < 0) {
        return -1;
    }
    return wrong | wait_status(pid);
}

__attribute__((noinline)) static int pointer_across_fork()
{
    char buf[32];
    strcpy(buf, "the parent's array");
    char *p = buf;
    asm volatile("" : "+r"(p));
    pid_t pid = fork();
    asm volatile("" : "+r"(p));
    if (pid == 0) {
        int wrong = (p != buf) | (strcmp(p, "the parent's array") != 0) << 1;
        p[4] = 'X';
        wrong |= (buf[4] != 'X') << 2;
        _exit(wrong);
    }
    if (pid < 0) {
        return -1;
    }
    // The child runs while this frame is still live, so a write through a
    // pointer into it would land here before the check below.
    int r = wait_status(pid);
    return r | (strcmp(buf, "the parent's array") != 0) << 3;
}

// fork() called from a function that is not its caller's tail: helper() keeps
// a local in its own frame across the call and uses it afterwards, so the
// compiler cannot make the call a jump.  The child writes the local; the
// parent's copy must not change.  The helper returns its pid together with
// the bits it found wrong, in registers (a small struct), so that the child
// can report them without reading its caller's frame: once the child returns
// from helper() it addresses that frame through the frame pointer restored
// from the copy, which still points at the parent's frame
// (documentation/fork.md, "Stack-internal pointers").
struct fork_result {
    long pid;
    long wrong;
};

__attribute__((noinline)) static fork_result helper()
{
    volatile long mine = 0x6666;
    long wrong = 0;
    pid_t pid = fork();
    if (mine != 0x6666) {
        wrong |= 1 << 2;
    }
    if (pid == 0) {
        mine = 0x7777;
    }
    if (pid > 0 && mine != 0x6666) {
        wrong |= 1 << 3;
    }
    return {pid, wrong};
}

__attribute__((noinline)) static int fork_in_helper()
{
    long kept = 0x7777;
    asm volatile("" : "+r"(kept));
    fork_result r = helper();
    asm volatile("" : "+r"(kept));
    int wrong = r.wrong | (kept != 0x7777) << 1;
    if (r.pid == 0) {
        _exit(wrong);
    }
    if (r.pid < 0) {
        return -1;
    }
    return wrong | wait_status(r.pid);
}

int main()
{
    errno = 0;
    int r = locals_across_fork();
    if (r == -1 && errno == ENOSYS) {
        printf("SKIP: fork() is not enabled\n");
        return 0;
    }
    printf("locals_across_fork: 0x%x\n", r);
    check(r == 0, "the child reads the caller's locals as they were");
    r = pointer_across_fork();
    printf("pointer_across_fork: 0x%x\n", r);
    check(r == 0, "a pointer to a local held in a register points at the child's copy");
    r = fork_in_helper();
    printf("fork_in_helper: 0x%x\n", r);
    check(r == 0, "fork() from a helper keeps the helper's frame private to each");
    printf("SUMMARY: %d tests, %d failures\n", tests, fails);
    return fails ? 1 : 0;
}
