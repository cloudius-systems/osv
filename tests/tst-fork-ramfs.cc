/*
 * Copyright (C) 2026 Greg Burd
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

// A fork child changes a ramfs directory, and then the parent reads the
// change.  A ramfs node is shared by every process, as the file is, and so is
// everything it points to; anything the child allocates for it must be
// readable from every address space, not only the child's own copy-on-write
// heap.  Two such allocations:
//  - a rename to a longer name gives the node a new name buffer.  The
//    parent then looks up names in the directory: the new name, and a
//    missing name of the same length.  A lookup that is not in the name
//    cache compares the name with each entry's name of the same length.
//    PostgreSQL does this when a backend renames a temporary WAL file
//    (xlogtemp.N) to its segment name and another process opens a segment;
//  - a symbolic link the child creates keeps its target in the node.  The
//    parent then reads the link.
//
// Requires CONF_fork; without it fork() fails with ENOSYS and the test skips.

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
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

int main()
{
    const char *mnt = "/tmp/tst-fork-ramfs";
    mkdir(mnt, 0755);
    if (mount("", mnt, "ramfs", 0, nullptr) != 0) {
        printf("FAIL: mount a ramfs on %s: %s\n", mnt, strerror(errno));
        return 1;
    }
    const char *from = "/tmp/tst-fork-ramfs/xlogtemp.1";
    const char *to = "/tmp/tst-fork-ramfs/000000010000000000000001";
    int fd = open(from, O_CREAT | O_WRONLY, 0600);
    check(fd >= 0 && write(fd, "x", 1) == 1 && close(fd) == 0, "create the file");

    const char *link = "/tmp/tst-fork-ramfs/link";
    const char *target = "a target the child stores in the link";
    errno = 0;
    pid_t pid = fork();
    if (pid == 0) {
        _exit(rename(from, to) == 0 && symlink(target, link) == 0 ? 0 : 1);
    }
    if (pid < 0 && errno == ENOSYS) {
        printf("SKIP: fork() is not enabled\n");
        unlink(from);
        umount(mnt);
        rmdir(mnt);
        return 0;
    }
    int status = 0;
    check(pid > 0 && waitpid(pid, &status, 0) == pid &&
          WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "the child renames the file to a longer name and creates a link");
    struct stat st;
    check(stat(to, &st) == 0 && st.st_size == 1, "the parent finds the file by its new name");
    const char *other = "/tmp/tst-fork-ramfs/000000010000000000000002";
    check(stat(other, &st) != 0 && errno == ENOENT,
          "the parent does not find a missing name of the same length");
    check(stat(from, &st) != 0 && errno == ENOENT, "the old name is gone in the parent");
    char buf[64] = {};
    ssize_t n = readlink(link, buf, sizeof(buf) - 1);
    check(n == (ssize_t)strlen(target) && strcmp(buf, target) == 0,
          "the parent reads the link the child created");
    check(unlink(to) == 0 && unlink(link) == 0, "the parent removes the file and the link");
    umount(mnt);
    rmdir(mnt);
    printf("SUMMARY: %d tests, %d failures\n", tests, fails);
    return fails ? 1 : 0;
}
