/*
 * Copyright (C) 2026 Nadav Har'El
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

// Checks that an empty path names no file: system calls given one fail with
// ENOENT, instead of acting on the current directory (or, for the *at()
// calls, on the directory dirfd refers to). The exception is AT_EMPTY_PATH,
// which makes fstatat() act on dirfd itself.
//
// This test works on both Linux and OSv.
// To compile on Linux, use: c++ tests/tst-empty-path.cc

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <unistd.h>

static int tests = 0, fails = 0;

static void report(bool ok, const char *what)
{
    tests++;
    if (!ok) {
        fails++;
    }
    printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
}

// Check that a call returned -1 with errno ENOENT.
#define expect_enoent(call) do { \
        errno = 0; \
        bool ok = (call) == -1 && errno == ENOENT; \
        report(ok, #call " fails with ENOENT"); \
    } while (0)

int main()
{
    // Work in a directory of our own: where "" means the current directory,
    // a call like chmod("") or unlink("") would act on it.
    const char *dir = "/tmp/tst-empty-path";
    mkdir(dir, 0755);
    if (chdir(dir) != 0) {
        perror("chdir");
        return 1;
    }
    struct stat cwd_st;
    report(stat(".", &cwd_st) == 0, "stat(\".\")");

    struct stat st;
    struct statfs stfs;
    char buf[100];
    expect_enoent(open("", O_RDONLY));
    expect_enoent(open("", O_RDONLY | O_DIRECTORY));
    expect_enoent(stat("", &st));
    expect_enoent(lstat("", &st));
    expect_enoent(statfs("", &stfs));
    expect_enoent(access("", F_OK));
    expect_enoent(chdir(""));
    expect_enoent(chmod("", 0700));
    expect_enoent(truncate("", 0));
    expect_enoent(mkdir("", 0755));
    expect_enoent(rmdir(""));
    expect_enoent(unlink(""));
    expect_enoent(readlink("", buf, sizeof(buf)));
    expect_enoent(rename("", "x"));
    expect_enoent(link("", "x"));
    expect_enoent(symlink("x", ""));
    expect_enoent(symlink("", "x"));
    errno = 0;
    DIR *d = opendir("");
    report(!d && errno == ENOENT, "opendir(\"\") fails with ENOENT");
    if (d) {
        closedir(d);
    }

    int dirfd = open(".", O_RDONLY | O_DIRECTORY);
    report(dirfd >= 0, "open(\".\", O_DIRECTORY)");
    expect_enoent(openat(dirfd, "", O_RDONLY));
    expect_enoent(fstatat(dirfd, "", &st, 0));
    expect_enoent(fstatat(AT_FDCWD, "", &st, 0));
    expect_enoent(faccessat(dirfd, "", F_OK, 0));
    expect_enoent(mkdirat(dirfd, "", 0755));
    expect_enoent(unlinkat(dirfd, "", 0));

    // Check that with AT_EMPTY_PATH, fstatat() of "" is a stat of dirfd -
    // or, with AT_FDCWD, of the current directory.
    report(fstatat(dirfd, "", &st, AT_EMPTY_PATH) == 0 &&
           st.st_ino == cwd_st.st_ino,
           "fstatat(dirfd, \"\", AT_EMPTY_PATH) is dirfd");
    report(fstatat(AT_FDCWD, "", &st, AT_EMPTY_PATH) == 0 &&
           st.st_ino == cwd_st.st_ino,
           "fstatat(AT_FDCWD, \"\", AT_EMPTY_PATH) is the cwd");

    // Check that with AT_EMPTY_PATH, faccessat() of "" checks dirfd itself
    // (which needn't be a directory) - or, with AT_FDCWD, the current
    // directory.
    report(faccessat(dirfd, "", F_OK, AT_EMPTY_PATH) == 0,
           "faccessat(dirfd, \"\", AT_EMPTY_PATH) checks dirfd");
    report(faccessat(AT_FDCWD, "", F_OK, AT_EMPTY_PATH) == 0,
           "faccessat(AT_FDCWD, \"\", AT_EMPTY_PATH) checks the cwd");
    int filefd = open("file", O_CREAT | O_RDWR, 0644);
    report(filefd >= 0 &&
           faccessat(filefd, "", R_OK | W_OK, AT_EMPTY_PATH) == 0,
           "faccessat(filefd, \"\", AT_EMPTY_PATH) checks filefd");
    if (filefd >= 0) {
        close(filefd);
    }
    unlink("file");
    close(dirfd);

    // Check that none of the calls above changed the directory.
    report(stat(".", &st) == 0 && st.st_mode == cwd_st.st_mode,
           "the current directory's mode is unchanged");

    chdir("/");
    rmdir(dir);
    printf("SUMMARY: %d tests, %d failures\n", tests, fails);
    return fails == 0 ? 0 : 1;
}
