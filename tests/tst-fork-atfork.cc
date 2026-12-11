/*
 * Copyright (C) 2026 Greg Burd
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

// pthread_atfork() handlers around fork(), registered two ways:
//  - counting handlers registered through OSv's own pthread_atfork(), which
//    a program linked against OSv's libc (musl) calls.  This test is linked
//    against glibc, whose pthread_atfork() is a hidden copy in each object,
//    so it finds OSv's with dlsym();
//  - the pattern POSIX gives as the reason for pthread_atfork(): prepare
//    locks a mutex, and the parent and child handlers each unlock it,
//    registered through glibc's pthread_atfork(), which calls
//    __register_atfork().
//
// OSv's fork() runs the prepare handlers before it creates the child and the
// parent handlers after, in the parent.  It does not run the child handlers
// (see documentation/fork.md).  So the test checks that the prepare and parent
// handlers ran, that no child handler ran, in the child or in the parent, and
// that the mutex is unlocked and usable in the parent after fork().  Without
// CONF_fork, fork() fails with ENOSYS and no handler runs.

#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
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

static int count_prepare, count_parent, count_child;
static void counting_prepare() { count_prepare++; }
static void counting_parent() { count_parent++; }
static void counting_child() { count_child++; }

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static int lock_prepare, lock_parent, lock_child;

static void locking_prepare()
{
    pthread_mutex_lock(&lock);
    lock_prepare++;
}

static void locking_parent()
{
    lock_parent++;
    pthread_mutex_unlock(&lock);
}

static void locking_child()
{
    lock_child++;
    pthread_mutex_unlock(&lock);
}

// Forks; the child exits with 0 if no child handler ran in it.  Returns the
// child's exit status, 0x100 if it did not exit, or -1 if fork() failed.
static int fork_and_wait()
{
    pid_t pid = fork();
    if (pid == 0) {
        _exit(count_child == 0 && lock_child == 0 ? 0 : 1);
    }
    if (pid < 0) {
        return -1;
    }
    int status = 0;
    if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status)) {
        return 0x100;
    }
    return WEXITSTATUS(status);
}

typedef int (*atfork_fn)(void (*)(void), void (*)(void), void (*)(void));

int main()
{
    auto osv_atfork = reinterpret_cast<atfork_fn>(dlsym(RTLD_DEFAULT, "pthread_atfork"));
    check(osv_atfork && osv_atfork(counting_prepare, counting_parent, counting_child) == 0,
          "OSv's pthread_atfork() returns 0");
    errno = 0;
    int r = fork_and_wait();
    if (r == -1 && errno == ENOSYS) {
        check(count_prepare == 0 && count_parent == 0, "without fork(), no handler runs");
        printf("SUMMARY: %d tests, %d failures\n", tests, fails);
        return fails ? 1 : 0;
    }
    check(count_prepare == 1, "the prepare handler pthread_atfork() registered ran");
    check(count_parent == 1, "the parent handler pthread_atfork() registered ran");
    check(r == 0, "no child handler ran in the child");

    check(pthread_atfork(locking_prepare, locking_parent, locking_child) == 0,
          "pthread_atfork(lock, unlock, unlock) returns 0");
    r = fork_and_wait();
    check(lock_prepare == 1 && lock_parent == 1, "prepare locked and parent unlocked");
    check(r == 0, "no child handler ran in the child");
    check(count_child == 0 && lock_child == 0, "no child handler ran in the parent");
    check(pthread_mutex_trylock(&lock) == 0, "the mutex is unlocked after fork()");
    pthread_mutex_unlock(&lock);
    printf("SUMMARY: %d tests, %d failures\n", tests, fails);
    return fails ? 1 : 0;
}
