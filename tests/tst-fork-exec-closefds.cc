/*
 * Copyright (C) 2026 Greg Burd
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

// A program started with fork() and execve() closes every descriptor it
// might have inherited, as Erlang's erl_child_setup and many daemons do
// (close(3) .. close(1023)).  On Linux that closes the exec'd program's own
// copies, and the parent's descriptors stay open.  OSv has one descriptor
// table, so the exec'd program must keep the fork child's view of it: the
// parent's listening socket and pipe must still work afterwards.
//
//   tst-fork-exec-closefds           the parent: open a listening socket and
//                                    a pipe, fork, execv(self, "closer"),
//                                    then use both
//   tst-fork-exec-closefds closer    the exec'd program: open its own pipe,
//                                    fork a child that closes 3 .. 1023, then
//                                    close 3 .. 1023 except its own pipe,
//                                    and exit 0 if its pipe still works
//
// The exec'd program's pipe is left open when it exits: it is released when
// the parent reaps it, so the parent sees no more open descriptors than
// before.
//
// A fork process that opens a pipe, forks, and closes one end hands that end
// to its child, as a shell does for a pipeline: the child must still be able
// to use it.  The exec'd program does this, and so does a plain fork child
// of the parent.  For the plain child the parent also forks two siblings,
// which are no part of that hand-over: once the fork child has closed an end
// that no child of its own holds, and once the last of its children has
// gone, the slot must be free, though a sibling is still alive.
//
// Requires CONF_fork; without it the test skips.

#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <thread>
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

// Close every descriptor from 3 up to 1023 except @keep0 and @keep1.
static void close_all(int keep0, int keep1)
{
    for (int fd = 3; fd < 1024; fd++) {
        if (fd != keep0 && fd != keep1) {
            close(fd);
        }
    }
}

// Whether a byte written to @p[1] can be read back from @p[0].
static bool pipe_works(const int p[2])
{
    char c = 0;
    return write(p[1], "x", 1) == 1 && read(p[0], &c, 1) == 1 && c == 'x';
}

static int open_fds()
{
    int n = 0;
    for (int fd = 0; fd < 1024; fd++) {
        if (fcntl(fd, F_GETFD) != -1) {
            n++;
        }
    }
    return n;
}

static char get(int fd)
{
    char c = 0;
    return read(fd, &c, 1) == 1 ? c : 0;
}

static void put(int fd, char c)
{
    (void)write(fd, &c, 1);
}

// Open a pipe, fork a child that keeps its write end, close the write end,
// and read what the child writes through it.  With @r and @g (a pipe to the
// parent and one from it), stop at each step for the parent's checks: the
// pipe's two descriptor numbers go to the parent first.  Returns 0, or what
// failed: 11 the setup, 12 the child's write, 13 the read.
static int handover(int r, int g)
{
    int q[2], s[2], k[2];
    if (pipe(q) != 0 || pipe(s) != 0 || pipe(k) != 0) {
        return 11;
    }
    pid_t pid = fork();
    if (pid == 0) {
        close(q[0]);
        get(s[0]);
        put(k[1], write(q[1], "z", 1) == 1 ? 'y' : 'n');
        get(s[0]);
        _exit(0);
    }
    if (pid < 0) {
        return 11;
    }
    if (r >= 0) {
        int n[2] = { q[0], q[1] };
        (void)write(r, n, sizeof(n));
        get(g);
    }
    close(q[1]);
    put(s[1], 'w');
    int ret = 0;
    if (get(k[0]) != 'y') {
        ret = 12;
    } else if (get(q[0]) != 'z') {
        ret = 13;
    }
    close(q[0]);
    if (r >= 0) {
        put(r, 'c');
        get(g);
    }
    put(s[1], 'x');
    int status = 0;
    waitpid(pid, &status, 0);
    if (r >= 0) {
        put(r, 'e');
        get(g);
    }
    return ret;
}

// A child of the parent that waits until the parent writes to @h.
static pid_t sibling(int h)
{
    pid_t pid = fork();
    if (pid == 0) {
        get(h);
        _exit(0);
    }
    return pid;
}

// The parent's side of handover() in a fork child.
static void plain_child()
{
    int r[2], g[2], h[2];
    check(pipe(r) == 0 && pipe(g) == 0 && pipe(h) == 0, "the parent opens three pipes");
    pid_t pid = fork();
    if (pid == 0) {
        _exit(handover(r[1], g[0]));
    }
    int n[2] = { -1, -1 };
    bool ok = read(r[0], n, sizeof(n)) == sizeof(n);
    pid_t s1 = sibling(h[0]);
    put(g[1], 'g');
    ok = get(r[0]) == 'c' && ok;
    check(ok && fcntl(n[0], F_GETFD) == -1,
          "a fork child's close frees a slot its sibling holds but its children do not");
    put(h[1], 'q');
    int status = 0;
    waitpid(s1, &status, 0);
    pid_t s2 = sibling(h[0]);
    put(g[1], 'g');
    ok = get(r[0]) == 'e' && ok;
    check(ok && fcntl(n[1], F_GETFD) == -1,
          "the slot a fork child handed to its child is free once that child is gone");
    put(h[1], 'q');
    waitpid(s2, &status, 0);
    put(g[1], 'g');
    check(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "a fork child's child uses the pipe end the fork child closed");
    printf("the fork child exited with %d\n", WEXITSTATUS(status));
    int fds[] = { r[0], r[1], g[0], g[1], h[0], h[1] };
    for (int fd : fds) {
        close(fd);
    }
}

// The exec'd program.  Its exit status says what failed: 1 its pipe, 2 its
// own fork child, 3 its pipe after the closes, 11 to 13 its handover().
static int closer()
{
    int p[2];
    if (pipe(p) != 0) {
        return 1;
    }
    pid_t pid = fork();
    if (pid == 0) {
        close_all(-1, -1);
        _exit(0);
    }
    int status = 0;
    if (pid < 0 || waitpid(pid, &status, 0) != pid || !WIFEXITED(status) ||
            WEXITSTATUS(status) != 0) {
        return 2;
    }
    int ret = handover(-1, -1);
    if (ret) {
        return ret;
    }
    close_all(p[0], p[1]);
    return pipe_works(p) ? 0 : 3;
}

static void connect_once(unsigned short port)
{
    int c = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in sa = {};
    sa.sin_family = AF_INET;
    sa.sin_port = htons(port);
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (c >= 0 && connect(c, (struct sockaddr *)&sa, sizeof(sa)) == 0) {
        (void)write(c, "y", 1);
    }
    close(c);
}

int main(int argc, char **argv)
{
    if (argc > 1 && strcmp(argv[1], "closer") == 0) {
        return closer();
    }
    errno = 0;
    pid_t probe = fork();
    if (probe == 0) {
        _exit(0);
    }
    if (probe < 0 && errno == ENOSYS) {
        printf("SKIP: fork() is not enabled\n");
        return 0;
    }
    int st = 0;
    waitpid(probe, &st, 0);

    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in sa = {};
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof(sa);
    int p[2];
    check(lfd >= 0 && bind(lfd, (struct sockaddr *)&sa, sizeof(sa)) == 0 &&
          getsockname(lfd, (struct sockaddr *)&sa, &len) == 0 && listen(lfd, 4) == 0 &&
          pipe(p) == 0, "the parent opens a listening socket and a pipe");
    int before = open_fds();

    pid_t pid = fork();
    if (pid == 0) {
        char *const args[] = { argv[0], (char *)"closer", nullptr };
        execv(argv[0], args);
        _exit(99);
    }
    int status = 0;
    check(pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status),
          "the parent reaps the exec'd program");
    printf("the exec'd program exited with %d\n", WEXITSTATUS(status));
    check(WEXITSTATUS(status) == 0,
          "the exec'd program and its own fork children keep their own descriptors");

    check(fcntl(lfd, F_GETFD) != -1 && fcntl(p[0], F_GETFD) != -1 &&
          fcntl(p[1], F_GETFD) != -1, "the parent's descriptors are still open");
    std::thread t(connect_once, ntohs(sa.sin_port));
    int afd = accept(lfd, nullptr, nullptr);
    char c = 0;
    check(afd >= 0 && read(afd, &c, 1) == 1 && c == 'y',
          "the parent accepts a connection on its listening socket");
    t.join();
    close(afd);
    check(pipe_works(p), "the parent's pipe still carries data");
    check(open_fds() == before, "the exec'd program left no descriptor open");

    close(lfd);
    close(p[0]);
    close(p[1]);
    plain_child();
    printf("SUMMARY: %d tests, %d failures\n", tests, fails);
    return fails ? 1 : 0;
}
