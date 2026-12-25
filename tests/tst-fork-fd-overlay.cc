/*
 * Copyright (C) 2026 Greg Burd
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

// A fork child's dup2() and close() of a descriptor number change that
// number in the child only, as on Linux, though OSv has one descriptor table.
// This is what a program does to start a helper with its standard streams
// redirected (Erlang's port spawns, a shell): fork, dup2() pipes onto 0, 1
// and 2, then execve().
//
//   tst-fork-fd-overlay [case]       the checks below, or one case of them
//   tst-fork-fd-overlay echo <fd>    the exec'd program: writes 'o' to 1 and
//                                    'e' to 2, copies one byte from 0 to 1,
//                                    and writes 's' to <fd>
//   tst-fork-fd-overlay probe <fd>.. the exec'd program: exits with bit i set
//                                    if the i-th <fd> is open
//
// Requires CONF_fork; without it the test skips.

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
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
    fflush(stdout);
}

// A pipe whose read end does not block.
static void make_pipe(int p[2])
{
    if (pipe(p) != 0 || fcntl(p[0], F_SETFL, O_NONBLOCK) != 0) {
        perror("pipe");
        exit(1);
    }
}

// The byte waiting in the pipe read end @fd, or 0 if there is none.
static char take(int fd)
{
    char c = 0;
    return read(fd, &c, 1) == 1 ? c : 0;
}

// Whether a byte written to @fd lands in the pipe read end @rd.  The byte is
// written, so @fd must be a descriptor a stray byte does not disturb.
static bool goes_to(int fd, int rd)
{
    return write(fd, "m", 1) == 1 && take(rd) == 'm';
}

// Fork a child that runs @body and exits with its result; return that.
template <typename F>
static int in_child(F body)
{
    pid_t pid = fork();
    if (pid == 0) {
        _exit(body());
    }
    int status = 0;
    if (pid < 0 || waitpid(pid, &status, 0) != pid || !WIFEXITED(status)) {
        return -1;
    }
    return WEXITSTATUS(status);
}

// The exec'd program.
static int echo(int fd)
{
    char c = 0;
    if (write(1, "o", 1) != 1 || write(2, "e", 1) != 1) {
        return 1;
    }
    if (read(0, &c, 1) != 1 || write(1, &c, 1) != 1) {
        return 2;
    }
    return write(fd, "s", 1) == 1 ? 0 : 3;
}

// The exec'd program for the close-on-exec checks.
static int probe(int argc, char **argv)
{
    int open_mask = 0;
    for (int i = 2; i < argc && i < 9; i++) {
        if (fcntl(atoi(argv[i]), F_GETFD) != -1) {
            open_mask |= 1 << (i - 2);
        }
    }
    return open_mask;
}

// BEAM's case: a child's dup2() of a pipe onto 1 must not change the parent's
// 1.  The parent's 1 is the console, which a stray byte does not disturb.
static void dup2_stdout()
{
    int p[2];
    make_pipe(p);
    int r = in_child([&] {
        return dup2(p[1], 1) == 1 && write(1, "c", 1) == 1 ? 0 : 1;
    });
    check(r == 0 && take(p[0]) == 'c', "a child's dup2() onto 1 redirects its own 1");
    check(!goes_to(1, p[0]), "the parent's 1 is unchanged");
    close(p[0]);
    close(p[1]);
}

// Redirect 0, 1, 2 and an inherited socket in a child, then exec: the exec'd
// program sees the redirects, the parent does not.
static void dup2_exec(const char *self)
{
    int in[2], out[2], err[2], sp[2], sw[2];
    make_pipe(in);
    make_pipe(out);
    make_pipe(err);
    make_pipe(sw);
    check(socketpair(AF_UNIX, SOCK_STREAM, 0, sp) == 0, "the parent opens a socket pair");
    if (write(in[1], "i", 1) != 1) {
        check(false, "the parent fills the input pipe");
    }
    pid_t pid = fork();
    if (pid == 0) {
        if (dup2(in[0], 0) != 0 || dup2(out[1], 1) != 1 || dup2(err[1], 2) != 2 ||
                dup2(sw[1], sp[0]) != sp[0]) {
            _exit(90);
        }
        char fd[16];
        snprintf(fd, sizeof(fd), "%d", sp[0]);
        char *const args[] = { (char *)self, (char *)"echo", fd, nullptr };
        execv(self, args);
        _exit(91);
    }
    int status = 0;
    check(pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status) &&
          WEXITSTATUS(status) == 0, "the exec'd program uses its redirected descriptors");
    printf("the exec'd program exited with %d\n", WEXITSTATUS(status));
    check(take(out[0]) == 'o' && take(out[0]) == 'i', "its 0 and 1 are the parent's pipes");
    check(take(err[0]) == 'e' && take(sw[0]) == 's', "its 2 and the socket number are too");
    char c = 0;
    check(write(sp[1], "p", 1) == 1 && read(sp[0], &c, 1) == 1 && c == 'p',
          "the parent's socket is unchanged");
    check(!goes_to(1, out[0]) && !goes_to(2, err[0]), "the parent's 1 and 2 are unchanged");
    int fds[] = { in[0], in[1], out[0], out[1], err[0], err[1], sp[0], sp[1], sw[0], sw[1] };
    for (int fd : fds) {
        close(fd);
    }
}

// A child's redirect is what its own child inherits.
static void nested()
{
    int p[2];
    make_pipe(p);
    int r = in_child([&] {
        if (dup2(p[1], 1) != 1) {
            return 1;
        }
        return in_child([] { return write(1, "g", 1) == 1 ? 0 : 1; });
    });
    check(r == 0 && take(p[0]) == 'g', "a grandchild inherits its parent's redirect");
    close(p[0]);
    close(p[1]);
}

// A child closes an inherited number and opens a file, which takes that
// number, as on Linux; the parent keeps its file.
static void close_reopen()
{
    int p[2];
    make_pipe(p);
    int r = in_child([&] {
        if (close(p[1]) != 0) {
            return 1;
        }
        if (fcntl(p[1], F_GETFD) != -1) {
            return 2;
        }
        int fd = open("/", O_RDONLY);
        if (fd != p[1]) {
            return 3;
        }
        return write(p[1], "x", 1) == -1 && take(p[0]) == 0 ? 0 : 4;
    });
    printf("the child exited with %d\n", r);
    check(r == 0, "a child's closed number is closed, and its next open() reuses it");
    check(goes_to(p[1], p[0]), "the parent's pipe is unchanged");
    close(p[0]);
    close(p[1]);
}

// The parent's redirect after the fork does not reach the child.
static void parent_redirect()
{
    int p[2], go[2], done[2];
    make_pipe(p);
    make_pipe(go);
    make_pipe(done);
    pid_t pid = fork();
    if (pid == 0) {
        char c = 0;
        while (read(go[0], &c, 1) != 1) {
            usleep(1000);
        }
        (void)write(done[1], goes_to(1, p[0]) ? "n" : "y", 1);
        _exit(0);
    }
    int saved = dup(1);
    bool ok = saved >= 0 && dup2(p[1], 1) == 1;
    (void)write(go[1], "g", 1);
    char c = 0;
    while (read(done[0], &c, 1) != 1) {
        usleep(1000);
    }
    ok = dup2(saved, 1) == 1 && ok;
    int status = 0;
    waitpid(pid, &status, 0);
    check(ok && c == 'y', "the parent's dup2() onto 1 after the fork does not reach the child");
    close(saved);
    int fds[] = { p[0], p[1], go[0], go[1], done[0], done[1] };
    for (int fd : fds) {
        close(fd);
    }
}

// Close-on-exec belongs to the descriptor number: execve() closes the
// numbers that have it in the exec'd program, and the parent's stay open.
static void cloexec(const char *self)
{
    int a[2], b[2], c[2];
    check(pipe2(a, O_CLOEXEC) == 0 && pipe(b) == 0 && pipe(c) == 0, "the parent opens three pipes");
    pid_t pid = fork();
    if (pid == 0) {
        // a[0] keeps the flag from pipe2(); b[0] gets it from F_SETFD; c[1]
        // drops it; a[1] gets a copy without it, and b[1] one with it.
        if (fcntl(b[0], F_SETFD, FD_CLOEXEC) != 0 || fcntl(a[1], F_SETFD, 0) != 0 ||
                dup2(a[0], c[1]) != c[1] || dup3(b[0], b[1], O_CLOEXEC) != b[1]) {
            _exit(90);
        }
        char n[6][16];
        int fds[6] = { a[0], b[0], c[0], a[1], b[1], c[1] };
        for (int i = 0; i < 6; i++) {
            snprintf(n[i], sizeof(n[i]), "%d", fds[i]);
        }
        char *const args[] = { (char *)self, (char *)"probe", n[0], n[1], n[2], n[3], n[4],
                               n[5], nullptr };
        execv(self, args);
        _exit(91);
    }
    int status = 0;
    bool reaped = pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status);
    printf("the exec'd program's open mask is 0x%x (want 0x2c)\n", WEXITSTATUS(status));
    check(reaped && WEXITSTATUS(status) == 0x2c,
          "execve() closes the numbers with close-on-exec, and only those");
    check(fcntl(a[0], F_GETFD) == FD_CLOEXEC && fcntl(a[1], F_GETFD) == FD_CLOEXEC &&
          fcntl(b[0], F_GETFD) == 0 && fcntl(b[1], F_GETFD) == 0,
          "the child's changes of the flag do not reach the parent");
    check(goes_to(a[1], a[0]) && goes_to(b[1], b[0]) && goes_to(c[1], c[0]),
          "the parent's pipes are unchanged");
    int fds[] = { a[0], a[1], b[0], b[1], c[0], c[1] };
    for (int fd : fds) {
        close(fd);
    }
}

// Whether close(@fd) fails with EBADF.  NB: errno is read in a function of its
// own, which a fork child calls: the compiler may keep the address of errno
// across fork() within one function, and on OSv a fork child's thread has
// its own errno at another address.
__attribute__((noinline)) static bool close_fails_ebadf(int fd)
{
    return close(fd) == -1 && errno == EBADF;
}

// A child's close() of a number it never had (the parent opened it after the
// fork) fails with EBADF, and the parent's descriptor stays open.
static void never_had()
{
    int go[2], num[2];
    make_pipe(go);
    make_pipe(num);
    pid_t pid = fork();
    if (pid == 0) {
        int n = -1;
        while (read(num[0], &n, sizeof(n)) != sizeof(n)) {
            usleep(1000);
        }
        (void)write(go[1], close_fails_ebadf(n) ? "y" : "n", 1);
        _exit(0);
    }
    int p[2];
    make_pipe(p);
    (void)write(num[1], &p[0], sizeof(p[0]));
    char c = 0;
    while (read(go[0], &c, 1) != 1) {
        usleep(1000);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    check(c == 'y', "a child's close() of a number it never had fails with EBADF");
    check(goes_to(p[1], p[0]), "the parent's descriptor stays open");
    int fds[] = { p[0], p[1], go[0], go[1], num[0], num[1] };
    for (int fd : fds) {
        close(fd);
    }
}

// A file a child receives with SCM_RIGHTS takes the lowest number free in the
// child: not one it dup2()'d onto, and one it closed even though the parent
// still has it there.
static void received()
{
    int p[2], q[2], sp[2];
    make_pipe(p);
    make_pipe(q);
    check(socketpair(AF_UNIX, SOCK_STREAM, 0, sp) == 0, "the parent opens a socket pair");
    char buf[CMSG_SPACE(sizeof(int))] = {}, c = 'f';
    struct iovec iov = { &c, 1 };
    struct msghdr m = {};
    m.msg_iov = &iov;
    m.msg_iovlen = 1;
    m.msg_control = buf;
    m.msg_controllen = sizeof(buf);
    struct cmsghdr *h = CMSG_FIRSTHDR(&m);
    h->cmsg_level = SOL_SOCKET;
    h->cmsg_type = SCM_RIGHTS;
    h->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(h), &q[1], sizeof(int));
    check(sendmsg(sp[0], &m, 0) == 1, "the parent sends a pipe end");
    int r = in_child([&] {
        if (close(p[0]) != 0 || close(p[1]) != 0 || dup2(sp[1], p[0]) != p[0]) {
            return 1;
        }
        memset(buf, 0, sizeof(buf));
        m.msg_controllen = sizeof(buf);
        if (recvmsg(p[0], &m, 0) != 1 || !CMSG_FIRSTHDR(&m)) {
            return 2;
        }
        int fd;
        memcpy(&fd, CMSG_DATA(CMSG_FIRSTHDR(&m)), sizeof(int));
        printf("the child received number %d (want %d)\n", fd, p[1]);
        return fd == p[1] && write(fd, "r", 1) == 1 ? 0 : 3;
    });
    check(r == 0 && take(q[0]) == 'r', "a received file takes the child's lowest free number");
    check(goes_to(p[1], p[0]), "the parent's pipe is unchanged");
    int fds[] = { p[0], p[1], q[0], q[1], sp[0], sp[1] };
    for (int fd : fds) {
        close(fd);
    }
}

int main(int argc, char **argv)
{
    if (argc > 2 && strcmp(argv[1], "echo") == 0) {
        return echo(atoi(argv[2]));
    }
    if (argc > 1 && strcmp(argv[1], "probe") == 0) {
        return probe(argc, argv);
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

    // With a case name, only that case runs.
    const char *only = argc > 1 ? argv[1] : nullptr;
    auto run = [&](const char *name) { return !only || strcmp(only, name) == 0; };
    if (run("dup2")) {
        dup2_stdout();
    }
    if (run("exec")) {
        dup2_exec(argv[0]);
    }
    if (run("nested")) {
        nested();
    }
    if (run("reopen")) {
        close_reopen();
    }
    if (run("parent")) {
        parent_redirect();
    }
    if (run("cloexec")) {
        cloexec(argv[0]);
    }
    if (run("ebadf")) {
        never_had();
    }
    if (run("received")) {
        received();
    }
    printf("SUMMARY: %d tests, %d failures\n", tests, fails);
    return fails ? 1 : 0;
}
