/*
 * Copyright (C) 2026 Greg Burd
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 *
 * Regression test for execve() launching a program in a fresh ELF namespace
 * (see documentation/fork.md).  Covers the two independent facts that the
 * original execve() new-namespace path broke:
 *   1. a successful execve() actually LAUNCHES the target program, and
 *   2. after the exec'd program exits, control returns/reaps cleanly and OSv
 *      is able to shut down (the fork-child app_runtime leak used to hang it).
 * Requires CONF_fork (execve is a stub otherwise).
 */
#include <unistd.h>
#include <sys/wait.h>
#include <pthread.h>
#include <cstdio>
#include <cstdlib>
#include <cerrno>
#include <cstring>

static int failures = 0;
#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("FAIL: %s\n", msg); failures++; } \
    else { printf("PASS: %s\n", msg); } \
} while (0)

static void *run_briefly(void *)
{
    usleep(300 * 1000);
    return nullptr;
}

// The exec'd program for the exit cases: "exit" calls exit(5) in main();
// "_exit-threaded" first starts a detached thread that runs for 300 ms, then
// calls _exit(6).  (Nobody joins the thread, and OSv keeps a program loaded
// until each of its joinable threads is joined.)
static int exec_payload(const char *mode)
{
    if (!strcmp(mode, "exit")) {
        exit(5);
    }
    pthread_t t;
    if (pthread_create(&t, nullptr, run_briefly, nullptr) || pthread_detach(t)) {
        _exit(98);
    }
    _exit(6);
}

// fork(), exec this test as @mode, and return the child's wait status.
static int exec_self(const char *mode)
{
    pid_t pid = fork();
    if (pid == 0) {
        char *const argv[] = { (char*)"/tests/tst-execve.so", (char*)mode, nullptr };
        execve(argv[0], argv, nullptr);
        _exit(99);
    }
    int status = -1;
    if (waitpid(pid, &status, 0) != pid) {
        return -1;
    }
    return status;
}

int main(int argc, char **argv)
{
    if (argc > 1) {
        return exec_payload(argv[1]);
    }
    printf("=== tst-execve ===\n"); fflush(stdout);

    // fork()/execve() are opt-in (CONFIG_fork). When off, fork() returns
    // -1/ENOSYS; skip cleanly so the default test suite stays green.
    errno = 0;
    pid_t probe = fork();
    if (probe == -1 && errno == ENOSYS) {
        printf("SKIP: fork()/execve() not enabled (CONFIG_fork off)\n");
        printf("=== tst-execve done: 0 failures ===\n"); fflush(stdout);
        return 0;
    }
    if (probe == 0) {
        _exit(0);   // probe fork's child
    }
    if (probe > 0) {
        int st = 0; waitpid(probe, &st, 0);   // reap the probe child
    }
    // execve() a real payload from a fork child; a successful exec never
    // returns, so if it returns the exec FAILED (child exits 99).  The payload
    // (/tests/payload-exit7.so) prints a marker and exit(7)s.
    pid_t pid = fork();
    if (pid == 0) {
        char *const argv[] = { (char*)"/tests/payload-exit7.so", nullptr };
        char *const envp[] = { nullptr };
        execve(argv[0], argv, envp);
        _exit(99);   // execve returned => it failed to launch the program
    }
    int status = 0;
    pid_t w = waitpid(pid, &status, 0);
    CHECK(w == pid, "waitpid() reaps the exec'd child");
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 7,
          "execve launched the payload and its exit code (7) was reaped");

    // exit() in an exec'd program ends only that program, and its status
    // reaches the parent.  This test reaching its summary shows OSv did not
    // power off.
    status = exec_self("exit");
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 5,
          "exit(5) in an exec'd program is reaped with status 5");
    status = exec_self("_exit-threaded");
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 6,
          "_exit(6) in an exec'd program with another thread is reaped with status 6");

    // execve() of a missing path must fail cleanly with ENOENT (not crash).
    char *const bad[] = { (char*)"/tests/does-not-exist.so", nullptr };
    errno = 0;
    int rc = execve(bad[0], bad, nullptr);
    CHECK(rc == -1 && errno == ENOENT,
          "execve of a missing path returns -1/ENOENT");

    printf("=== tst-execve done: %d failures ===\n", failures); fflush(stdout);
    return failures == 0 ? 0 : 1;
}
