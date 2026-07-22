/*
 * Copyright (C) 2026 Greg Burd
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 *
 * A fork child's file I/O goes through the same filesystem driver state as
 * its parent's.  The driver (ext's lwext4, ZFS) is kernel code with global
 * state, a block cache and its locks, so a child must see and update the one
 * copy the parent and the kernel's own threads use, not a private copy of it.
 *
 * The child writes a file larger than the driver's block cache, reads it
 * back and exits; the parent then reads the child's file and writes its own,
 * which a second child reads.  Each side checks every byte.
 */

#include <unistd.h>
#include <fcntl.h>
#include <sys/wait.h>
#include <sys/types.h>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>

static int failures = 0;
#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("FAIL: %s\n", msg); failures++; } \
    else { printf("PASS: %s\n", msg); } \
} while (0)

static const size_t block = 4096;
static const unsigned nblocks = 256;   // 1 MiB, more than the block cache holds
static const char *file_a = "/tmp/tst-fork-fs-io-a";
static const char *file_b = "/tmp/tst-fork-fs-io-b";
static unsigned char buf[block], want[block];

// Fill one block of file @tag with a pattern that differs per block and file.
static void fill(unsigned char *buf, unsigned tag, unsigned b)
{
    for (size_t i = 0; i < block; i++) {
        buf[i] = (unsigned char)(tag * 31 + b * 7 + i);
    }
}

// Write @path block by block with the pattern of @tag; true on success.
static bool write_file(const char *path, unsigned tag)
{
    int fd = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0644);
    if (fd < 0) {
        return false;
    }
    bool ok = true;
    for (unsigned b = 0; b < nblocks && ok; b++) {
        fill(buf, tag, b);
        ok = write(fd, buf, block) == (ssize_t)block;
    }
    ok = fsync(fd) == 0 && ok;
    return close(fd) == 0 && ok;
}

// Read @path back and compare it with the pattern of @tag; true if it matches.
static bool check_file(const char *path, unsigned tag)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        return false;
    }
    bool ok = true;
    for (unsigned b = 0; b < nblocks && ok; b++) {
        fill(want, tag, b);
        ok = read(fd, buf, block) == (ssize_t)block && memcmp(buf, want, block) == 0;
    }
    close(fd);
    return ok;
}

static bool child_writes_a()
{
    return write_file(file_a, 1) && check_file(file_a, 1);
}

static bool child_reads_both()
{
    return check_file(file_b, 2) && check_file(file_a, 1);
}

// Fork a child that runs @fn and exits with its result; true if it exited 0.
static bool in_child(bool (*fn)())
{
    pid_t pid = fork();
    if (pid == 0) {
        _exit(fn() ? 0 : 1);
    }
    int status = 0;
    return pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status) &&
           WEXITSTATUS(status) == 0;
}

int main()
{
    printf("=== tst-fork-fs-io ===\n");
    errno = 0;
    pid_t probe = fork();
    if (probe == -1 && errno == ENOSYS) {
        printf("SKIP: fork() not enabled (CONF_fork off)\n");
        printf("=== tst-fork-fs-io done: 0 failures ===\n");
        return 0;
    }
    if (probe == 0) {
        _exit(0);
    }
    int st = 0;
    waitpid(probe, &st, 0);

    CHECK(in_child(child_writes_a), "child writes a file and reads it back");
    CHECK(check_file(file_a, 1), "parent reads the child's file");
    CHECK(write_file(file_b, 2), "parent writes a file after the child exited");
    CHECK(in_child(child_reads_both), "second child reads both files");
    CHECK(check_file(file_b, 2), "parent reads its own file again");
    unlink(file_a);
    unlink(file_b);
    printf("=== tst-fork-fs-io done: %d failures ===\n", failures);
    return failures == 0 ? 0 : 1;
}
