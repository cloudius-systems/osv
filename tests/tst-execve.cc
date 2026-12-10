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
#include <signal.h>
#include <sys/time.h>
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

static volatile sig_atomic_t got_sigchld;
static volatile sig_atomic_t handler_started;

static void on_sigchld(int)
{
    got_sigchld = 1;
}

static volatile sig_atomic_t got_alarm;

static void on_alarm(int)
{
    got_alarm = 1;
}

// Still running, in this program's code, after the program has returned.
static void slow_sigchld(int)
{
    handler_started = 1;
    usleep(300 * 1000);
    got_sigchld = 1;
}

// Wait up to 5 s for both SIGCHLD and waitpid(@pid, WNOHANG) reaping @pid with
// status @want.  The handler may run after the child becomes waitable.
static bool reaped_with_sigchld(pid_t pid, int want)
{
    int st = 0;
    pid_t r = 0;
    for (int i = 0; i < 500 && (r == 0 || !got_sigchld); i++) {
        if (r == 0) {
            r = waitpid(pid, &st, WNOHANG);
        }
        if (r == 0 || !got_sigchld) {
            usleep(10 * 1000);
        }
    }
    return got_sigchld && r == pid && WIFEXITED(st) && WEXITSTATUS(st) == want;
}

// 0 if SIGUSR1 has its default action and SIGUSR2 is ignored, as after an
// execve() from a process that caught SIGUSR1 and ignored SIGUSR2.
static int check_exec_dispositions()
{
    struct sigaction a1, a2;
    sigaction(SIGUSR1, nullptr, &a1);
    sigaction(SIGUSR2, nullptr, &a2);
    return a1.sa_handler == SIG_DFL && a2.sa_handler == SIG_IGN ? 0 : 1;
}

// The exec'd program for the signal cases.  "slowhandler" returns while
// its SIGCHLD handler still runs.  "dispositions" checks what
// execve() left of the caller's dispositions; "reexec" catches SIGUSR1 and
// execs "dispositions" again.  "handler" installs a SIGCHLD
// handler and returns: it must not run in the parent once this program is
// gone.  "sigchld" also forks a child that exits 3 and needs its SIGCHLD and
// its status; "restore" then puts SIG_DFL back.  "waitany" installs no
// handler and runs while the top level has another child: waitpid(-1) reaps
// its own child, then fails with ECHILD.  Returns 0 when its checks pass.
static int exec_signal_payload(const char *mode)
{
    if (!strcmp(mode, "dispositions")) {
        return check_exec_dispositions();
    }
    if (!strcmp(mode, "reexec")) {
        // A second execve() in the same process resets what this program set.
        struct sigaction sa = {};
        sa.sa_handler = on_sigchld;
        sigaction(SIGUSR1, &sa, nullptr);
        char *const argv[] = { (char*)"/tests/tst-execve.so", (char*)"dispositions", nullptr };
        execve(argv[0], argv, nullptr);
        return 99;
    }
    if (!strcmp(mode, "slowhandler")) {
        // Return while the SIGCHLD handler sleeps: the program must not be
        // unloaded under it.
        struct sigaction sa = {};
        sa.sa_handler = slow_sigchld;
        sigaction(SIGCHLD, &sa, nullptr);
        pid_t c = fork();
        if (c == 0) {
            _exit(3);
        }
        for (int i = 0; i < 500 && !handler_started; i++) {
            usleep(10 * 1000);
        }
        int st = 0;
        return handler_started && waitpid(c, &st, 0) == c ? 0 : 1;
    }
    if (!strcmp(mode, "itimer")) {
        // The program does not see the top level's interval timer (the fork
        // child it runs in had none), and the one it arms signals its handler.
        struct itimerval cur, it = {};
        if (getitimer(ITIMER_REAL, &cur) != 0 || cur.it_value.tv_sec || cur.it_value.tv_usec) {
            return 1;
        }
        struct sigaction sa = {};
        sa.sa_handler = on_alarm;
        sigaction(SIGALRM, &sa, nullptr);
        it.it_value.tv_usec = 100 * 1000;
        setitimer(ITIMER_REAL, &it, nullptr);
        for (int i = 0; i < 200 && !got_alarm; i++) {
            usleep(10 * 1000);
        }
        return got_alarm ? 0 : 1;
    }
    if (!strcmp(mode, "waitany")) {
        pid_t c = fork();
        if (c == 0) {
            _exit(3);
        }
        int st = 0;
        bool own = waitpid(-1, &st, 0) == c && WEXITSTATUS(st) == 3;
        return own && waitpid(-1, &st, WNOHANG) == -1 && errno == ECHILD ? 0 : 1;
    }
    struct sigaction sa = {};
    sa.sa_handler = on_sigchld;
    sigaction(SIGCHLD, &sa, nullptr);
    if (!strcmp(mode, "handler")) {
        return 0;
    }
    pid_t c = fork();
    if (c == 0) {
        _exit(3);
    }
    bool ok = reaped_with_sigchld(c, 3);
    if (!strcmp(mode, "restore")) {
        sa.sa_handler = SIG_DFL;
        sigaction(SIGCHLD, &sa, nullptr);
    }
    return ok ? 0 : 1;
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
    if (argc > 1 && strcmp(argv[1], "exit") && strcmp(argv[1], "_exit-threaded")) {
        return exec_signal_payload(argv[1]);
    }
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

    // An exec'd program is a process of its own: waitpid(-1) there sees only
    // its children, and it has its own signal dispositions, so its SIGCHLD
    // handler runs for its own children and is gone with it.  This test
    // reaching its summary shows the parent survived each one's SIGCHLD.
    pid_t sibling = fork();
    if (sibling == 0) {
        char *const argv[] = { (char*)"/tests/payload-exit7.so", nullptr };
        execve(argv[0], argv, nullptr);
        _exit(99);
    }
    status = exec_self("waitany");
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "waitpid(-1) in an exec'd program reaps only its own children");
    CHECK(waitpid(sibling, &status, 0) == sibling && WIFEXITED(status) &&
          WEXITSTATUS(status) == 7,
          "the top level still reaps its own exec'd child");
    status = exec_self("restore");
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "an exec'd program that restores SIG_DFL reaps its own child");
    status = exec_self("sigchld");
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "an exec'd program gets SIGCHLD and reaps its own child");
    status = exec_self("handler");
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "an exec'd program's SIGCHLD handler does not outlive it");
    status = exec_self("slowhandler");
    // Long enough for the handler to finish: had its program been unloaded
    // under it, it would return into unmapped code here.
    usleep(600 * 1000);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "an exec'd program stays loaded until its running handler returns");
    // execve() resets a caught signal to SIG_DFL and keeps an ignored one, at
    // the first exec of a fork child and at a later one in the same process.
    struct sigaction catch1 = {}, ignore2 = {}, old1, old2;
    catch1.sa_handler = on_sigchld;
    ignore2.sa_handler = SIG_IGN;
    sigaction(SIGUSR1, &catch1, &old1);
    sigaction(SIGUSR2, &ignore2, &old2);
    status = exec_self("dispositions");
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "execve() resets a caught signal and keeps an ignored one");
    status = exec_self("reexec");
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "a second execve() resets what the first program caught");
    sigaction(SIGUSR1, &old1, nullptr);
    sigaction(SIGUSR2, &old2, nullptr);

    // An exec'd program has interval timers of its own: it neither sees nor
    // replaces the top level's.
    struct sigaction alrm = {}, old_alrm;
    alrm.sa_handler = on_alarm;
    sigaction(SIGALRM, &alrm, &old_alrm);
    struct itimerval mine = {}, left = {}, off = {};
    mine.it_value.tv_sec = 30;
    setitimer(ITIMER_REAL, &mine, nullptr);
    status = exec_self("itimer");
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "an exec'd program has its own interval timer");
    // A replaced timer reads under 1 s: the program armed 100 ms.
    getitimer(ITIMER_REAL, &left);
    CHECK(left.it_value.tv_sec > 0 && !got_alarm,
          "the exec'd program's timer leaves the top level's alone");
    setitimer(ITIMER_REAL, &off, nullptr);
    sigaction(SIGALRM, &old_alrm, nullptr);

    // execve() of a missing path must fail cleanly with ENOENT (not crash).
    char *const bad[] = { (char*)"/tests/does-not-exist.so", nullptr };
    errno = 0;
    int rc = execve(bad[0], bad, nullptr);
    CHECK(rc == -1 && errno == ENOENT,
          "execve of a missing path returns -1/ENOENT");

    printf("=== tst-execve done: %d failures ===\n", failures); fflush(stdout);
    return failures == 0 ? 0 : 1;
}
