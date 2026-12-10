/*
 * Copyright (C) 2026 Nadav Har'El
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

// Checks the file offset after write() on a file opened with O_APPEND: the
// data goes to the end of the file, and the offset must end up after it, as
// on Linux, not at the old offset plus the bytes written.
// Usage: tst-append-offset.so [DIR...]; the default is /tmp (a ramfs on a
// rofs image, otherwise on the root filesystem) and /, and a read-only
// directory is skipped.

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <string>

static int failures = 0;

static void report(bool ok, const std::string& dir, const char* what)
{
    printf("%s: %s: %s\n", ok ? "PASS" : "FAIL", dir.c_str(), what);
    failures += !ok;
}

static off_t offset(int fd)
{
    return lseek(fd, 0, SEEK_CUR);
}

static off_t size(const std::string& path)
{
    struct stat st;
    return stat(path.c_str(), &st) == 0 ? st.st_size : -1;
}

static void test(const std::string& dir)
{
    std::string path = (dir == "/" ? "" : dir) + "/tst-append-offset.tmp";
    int fd = open(path.c_str(), O_CREAT | O_TRUNC | O_WRONLY, 0644);
    if (fd < 0 && (errno == EROFS || errno == EACCES)) {
        printf("SKIP: %s: read-only\n", dir.c_str());
        return;
    }
    report(fd >= 0 && write(fd, "0123456789", 10) == 10 && close(fd) == 0,
           dir, "create a 10-byte file");

    // Check that an O_APPEND write leaves the offset at the new end of the
    // file, although the file was opened at offset 0.
    int a = open(path.c_str(), O_WRONLY | O_APPEND);
    report(a >= 0 && offset(a) == 0, dir, "O_APPEND open starts at offset 0");
    report(write(a, "abcde", 5) == 5 && offset(a) == 15 && size(path) == 15,
           dir, "O_APPEND write leaves the offset at the end (15)");
    report(write(a, "fg", 2) == 2 && offset(a) == 17 && size(path) == 17,
           dir, "a second O_APPEND write (17)");

    // Check that the offset follows the end of the file even when another
    // open of the file appended in between, and that a dup() of the
    // descriptor shares the offset.
    int b = open(path.c_str(), O_WRONLY | O_APPEND);
    report(b >= 0 && write(b, "XYZ", 3) == 3 && offset(b) == 20, dir,
           "an O_APPEND write through a second open (20)");
    report(write(a, "h", 1) == 1 && offset(a) == 21 && size(path) == 21,
           dir, "O_APPEND write after the second open appended (21)");
    close(b);
    int d = dup(a);
    report(d >= 0 && offset(d) == 21, dir, "a dup() shares the offset (21)");
    close(d);

    // Check that a seek does not change where an O_APPEND write goes, and
    // that the offset still ends up at the end of the file.
    report(lseek(a, 3, SEEK_SET) == 3 && write(a, "ij", 2) == 2
           && offset(a) == 23 && size(path) == 23,
           dir, "O_APPEND write after a seek to 3 (23)");

    // Check that a write of nothing does not move the offset, and that
    // pwrite(), which appends too, leaves the offset alone.
    report(lseek(a, 3, SEEK_SET) == 3 && write(a, "", 0) == 0
           && offset(a) == 3 && size(path) == 23,
           dir, "an empty O_APPEND write leaves the offset at 3");
    report(pwrite(a, "k", 1, 0) == 1 && offset(a) == 3 && size(path) == 24,
           dir, "pwrite() appends and leaves the offset at 3");
    close(a);

    // Check that a read() after an O_RDWR | O_APPEND write starts at the
    // end of the file, that the data is just before the offset the write
    // left, and the contents overall.
    int c = open(path.c_str(), O_RDWR | O_APPEND);
    char buf[32] = {};
    report(c >= 0 && write(c, "end", 3) == 3 && offset(c) == 27
           && read(c, buf, sizeof(buf)) == 0,
           dir, "read() after an O_APPEND write is at the end of the file");
    report(pread(c, buf, 3, offset(c) - 3) == 3 && memcmp(buf, "end", 3) == 0,
           dir, "read back an O_APPEND write before the offset it left");
    memset(buf, 0, sizeof(buf));
    report(pread(c, buf, sizeof(buf), 0) == 27
           && strcmp(buf, "0123456789abcdefgXYZhijkend") == 0,
           dir, "file contents");
    close(c);
    unlink(path.c_str());
}

int main(int argc, char** argv)
{
    if (argc > 1) {
        for (int i = 1; i < argc; i++) {
            test(argv[i]);
        }
    } else {
        test("/tmp");
        test("/");
    }
    printf("SUMMARY: %d failures\n", failures);
    return failures != 0;
}
