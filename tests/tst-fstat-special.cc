/*
 * Copyright (C) 2026 Nadav Har'El
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

// fstat() on file descriptors that are not files: pipes, socketpairs,
// eventfd, epoll, signalfd and inotify. Linux answers it for all of them, and
// so must OSv. This test also passes on Linux.

#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/eventfd.h>
#include <sys/epoll.h>
#include <sys/signalfd.h>
#include <sys/inotify.h>
#include <signal.h>
#include <unistd.h>
#include <errno.h>
#include <string.h>
#include <stdio.h>

static int tests = 0, fails = 0;

static void report(bool ok, const char* msg)
{
    ++tests;
    fails += !ok;
    printf("%s: %s\n", ok ? "PASS" : "FAIL", msg);
}

static bool do_fstat(int fd, struct stat* st, const char* what)
{
    memset(st, 0xff, sizeof(*st));
    if (fd < 0 || fstat(fd, st) != 0) {
        printf("FAIL: fstat(%s): %s\n", what, strerror(errno));
        ++tests;
        ++fails;
        return false;
    }
    return true;
}

// An anonymous file (eventfd, epoll, signalfd, inotify): no file type, mode
// 0600, one link.
static void check_anonymous(int fd, const char* what)
{
    struct stat st;
    if (do_fstat(fd, &st, what)) {
        char msg[100];
        snprintf(msg, sizeof(msg), "%s is a file of no type with mode 0600 and one link", what);
        report(st.st_mode == (S_IRUSR | S_IWUSR) && st.st_nlink == 1, msg);
    }
    close(fd);
}

int main()
{
    struct stat r, w, r2;

    int p[2], p2[2];
    if (pipe(p) == 0 && pipe(p2) == 0 &&
        do_fstat(p[0], &r, "pipe read end") && do_fstat(p[1], &w, "pipe write end") &&
        do_fstat(p2[0], &r2, "second pipe")) {
        // Check that both ends of a pipe are a FIFO owned by the caller.
        report(S_ISFIFO(r.st_mode) && S_ISFIFO(w.st_mode), "both ends of a pipe are a FIFO");
        report((r.st_mode & 07777) == 0600 && r.st_nlink == 1, "a pipe has mode 0600 and one link");
        report(r.st_uid == getuid() && r.st_gid == getgid(), "a pipe is owned by the caller");
        // Check that both ends report the same inode, and another pipe a
        // different one.
        report(r.st_ino == w.st_ino && r.st_dev == w.st_dev, "both ends of a pipe are one inode");
        report(r.st_ino != r2.st_ino || r.st_dev != r2.st_dev, "two pipes are different inodes");
        close(p[0]); close(p[1]); close(p2[0]); close(p2[1]);
    }

    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0 &&
        do_fstat(sv[0], &r, "socketpair end 0") && do_fstat(sv[1], &w, "socketpair end 1")) {
        // Check that each end of a socketpair is a socket of its own.
        report(S_ISSOCK(r.st_mode) && S_ISSOCK(w.st_mode), "both ends of a socketpair are sockets");
        report((r.st_mode & 07777) == 0777 && r.st_nlink == 1, "a socket has mode 0777 and one link");
        report(r.st_uid == getuid() && r.st_gid == getgid(), "a socket is owned by the caller");
        report(r.st_ino != w.st_ino || r.st_dev != w.st_dev, "the two ends of a socketpair are different inodes");
        close(sv[0]); close(sv[1]);
    }

    check_anonymous(eventfd(0, 0), "eventfd");
    check_anonymous(epoll_create1(0), "epoll");
    sigset_t mask;
    sigemptyset(&mask);
    check_anonymous(signalfd(-1, &mask, 0), "signalfd");
    check_anonymous(inotify_init(), "inotify");

    printf("SUMMARY: %d tests, %d failures\n", tests, fails);
    return fails == 0 ? 0 : 1;
}
