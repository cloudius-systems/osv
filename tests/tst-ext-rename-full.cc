/*
 * Copyright (C) 2026 Greg Burd
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

// rename() over an existing file must work when the file system is full,
// and must not lose the target when it fails. Linux's ext4 rewrites the
// target's directory entry in place, which needs no new block.
//
// The test makes the case where adding a name to a directory needs a new
// block: lwext4 indexes every directory (an htree), and splits a full index
// root before it looks for room in a leaf. So it fills a directory until
// its index root is full, fills the file system, and renames one file in
// that directory over another. Then it removes everything it made, so the
// tests that run after it on the same image have their space back. NB:
// where rename() aborts the guest instead, the file system stays full, and
// later tests on that image fail; this test removes what such a run left
// before it starts.
//
// This is an ext-specific test: build a test image with ext as the root
// file system (scripts/build image=tests fs=ext) and run it there.
//
// Passes on Linux too, on an ext4 file system made with OSv's options
// (scripts/ext-disk-utils.sh) and mounted at dir.
//
// Usage: tst-ext-rename-full [dir]   (default /tmp)

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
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

static bool write_file(const std::string &p, char c, size_t size)
{
    int fd = open(p.c_str(), O_CREAT | O_TRUNC | O_WRONLY, 0644);
    if (fd < 0) {
        return false;
    }
    std::vector<char> buf(size, c);
    bool ok = write(fd, buf.data(), size) == (ssize_t)size && fsync(fd) == 0;
    int err = errno;
    close(fd);
    errno = err;
    return ok;
}

// Returns the file's size, or -1 if it does not exist.
static long size_of(const std::string &p)
{
    struct stat st;
    return stat(p.c_str(), &st) == 0 ? (long)st.st_size : -1;
}

static long free_blocks(const std::string &dir)
{
    struct statvfs st;
    return statvfs(dir.c_str(), &st) == 0 ? (long)st.f_bfree : -1;
}

static bool starts_with(const std::string &p, char c)
{
    char b = 0;
    int fd = open(p.c_str(), O_RDONLY);
    bool ok = fd >= 0 && read(fd, &b, 1) == 1 && b == c;
    close(fd);
    return ok;
}

// Removes the files in dir, and then dir. Removing entries while reading
// a directory may skip some, so it reads the directory again until it is
// empty or a pass removes nothing.
static void remove_dir(const std::string &dir)
{
    for (int removed = 1; removed && rmdir(dir.c_str()) != 0 && errno == ENOTEMPTY;) {
        removed = 0;
        DIR *d = opendir(dir.c_str());
        while (struct dirent *e = d ? readdir(d) : nullptr) {
            if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) {
                removed += unlink((dir + "/" + e->d_name).c_str()) == 0;
            }
        }
        if (d) {
            closedir(d);
        }
    }
}

int main(int argc, char **argv)
{
    std::string base = std::string(argc > 1 ? argv[1] : "/tmp") + "/tst-ext-rename-full";
    std::string d = base + "/d", t = d + "/T", s = d + "/S";
    remove_dir(d);
    remove_dir(base);
    mkdir(base.c_str(), 0755);
    mkdir(d.c_str(), 0755);
    report(write_file(t, 't', 8 << 20) && write_file(s, 's', 4096), "create T (8 MB) and S (4 KB)");

    // Fill d until its index root is full: with 4 KB blocks and no
    // metadata checksums (OSv's images), the root block and the 508 leaves
    // it can point to. Long names fill a leaf with few entries.
    const long full_blocks = 1 + 508;
    std::string pad(240, 'p');
    std::vector<std::string> names;
    while (size_of(d) / 4096 < full_blocks && names.size() < 20000) {
        std::string n = d + "/n" + std::to_string(names.size()) + pad;
        int fd = open(n.c_str(), O_CREAT | O_WRONLY, 0644);
        if (fd < 0) {
            break;
        }
        close(fd);
        names.push_back(n);
    }
    printf("%zu names, d has %ld blocks\n", names.size(), size_of(d) / 4096);
    report(size_of(d) / 4096 >= full_blocks, "d's index root is full");

    // Fill the file system: one large file, then small files for any
    // blocks left over.
    std::vector<std::string> fillers;
    fillers.push_back(base + "/fill");
    int fd = open(fillers[0].c_str(), O_CREAT | O_WRONLY, 0644);
    std::vector<char> buf(1 << 20, 'f');
    for (size_t chunk : {buf.size(), (size_t)4096}) {
        while (fd >= 0 && write(fd, buf.data(), chunk) == (ssize_t)chunk) {
        }
    }
    if (fd >= 0) {
        fsync(fd);
        close(fd);
    }
    for (int i = 0; i < 1000 && free_blocks(base) > 0; i++) {
        fillers.push_back(base + "/fill" + std::to_string(i));
        if (!write_file(fillers.back(), 'f', 4096)) {
            break;
        }
    }
    // Linux keeps a few blocks back, so "full" means a new 4 KB file
    // cannot be written.
    std::string probe = base + "/probe";
    bool full = !write_file(probe, 'f', 4096) && errno == ENOSPC;
    unlink(probe.c_str());
    printf("%ld free blocks\n", free_blocks(base));
    report(full, "the file system is full");

    int r = rename(s.c_str(), t.c_str());
    int err = errno;
    printf("rename(S, T): %d (%s)\n", r, r ? strerror(err) : "ok");
    report(r == 0, "rename S over T succeeds on a full file system");
    report(size_of(t) == 4096 && starts_with(t, 's') && size_of(s) == -1,
           "T is the 4 KB file from S, and S is gone");
    if (r != 0) {
        report(size_of(t) == (8 << 20) && starts_with(t, 't'), "the failed rename left T as it was");
    }

    remove_dir(d);
    remove_dir(base);
    printf("SUMMARY: %d tests, %d failures\n", tests, fails);
    return fails != 0;
}
