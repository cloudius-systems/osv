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
// before.  Requires CONF_fork; without it the test skips.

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

// The exec'd program.  Its exit status says what failed: 1 its pipe, 2 its
// own fork child, 3 its pipe after the closes.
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
          "the exec'd program and its own fork child keep their own descriptors");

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
    printf("SUMMARY: %d tests, %d failures\n", tests, fails);
    return fails ? 1 : 0;
}
