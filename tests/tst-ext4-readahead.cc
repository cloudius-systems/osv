/*
 * Copyright (C) 2026 Greg Burd
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

// What libext's read-ahead keeps allocated for files that are not read as a
// long stream.  Each case opens many files on ext4, reads a little of each,
// and keeps them open; free memory before and after the reads tells how much
// read-ahead memory each file holds.  Runs in a directory on ext4, /tmp by
// default, which is on the root file system of an fs=ext image.
//
//   scripts/build image=tests fs=ext
//   scripts/test.py --name tst-ext4-readahead.so

#include <cassert>
#include <cstdio>
#include <fcntl.h>
#include <string>
#include <sys/statfs.h>
#include <unistd.h>
#include <vector>

static int fails;

static long free_kib()
{
    return sysconf(_SC_AVPHYS_PAGES) * (sysconf(_SC_PAGESIZE) / 1024);
}

// Create nfiles files of fsize bytes under dir and open them for reading.
static std::vector<int> make_files(const std::string& dir, unsigned nfiles, size_t fsize)
{
    std::vector<char> data(fsize, 'x');
    std::vector<int> fds;
    for (unsigned i = 0; i < nfiles; i++) {
        std::string path = dir + "/tst-ext4-readahead-" + std::to_string(i);
        int fd = open(path.c_str(), O_CREAT | O_TRUNC | O_RDWR, 0600);
        assert(fd >= 0);
        assert(write(fd, data.data(), fsize) == ssize_t(fsize));
        assert(close(fd) == 0);
        fd = open(path.c_str(), O_RDONLY);
        assert(fd >= 0);
        fds.push_back(fd);
    }
    return fds;
}

static void remove_files(const std::string& dir, std::vector<int>& fds)
{
    for (unsigned i = 0; i < fds.size(); i++) {
        assert(close(fds[i]) == 0);
        std::string path = dir + "/tst-ext4-readahead-" + std::to_string(i);
        assert(unlink(path.c_str()) == 0);
    }
    fds.clear();
}

// Read 4 KiB at each of the offsets in `at` from every file, and report
// whether the memory the files then hold is at most max_kib per file.
static void check_held(const char* what, std::vector<int>& fds,
                       std::vector<off_t> at, long max_kib)
{
    char buf[4096];
    long before = free_kib();
    for (int fd : fds) {
        for (off_t off : at) {
            assert(pread(fd, buf, sizeof(buf), off) == ssize_t(sizeof(buf)));
        }
    }
    long per_file = (before - free_kib()) / long(fds.size());
    bool ok = per_file <= max_kib;
    fails += !ok;
    printf("%s: %s: %ld KiB held per open file (at most %ld)\n",
           ok ? "PASS" : "FAIL", what, per_file, max_kib);
}

int main(int argc, char** argv)
{
    std::string dir = argc > 1 ? argv[1] : "/tmp";
    struct statfs fs;
    if (statfs(dir.c_str(), &fs) != 0 || fs.f_type != 0xef53) {
        fprintf(stderr, "FAIL: %s is not on ext4\n", dir.c_str());
        return 1;
    }

    // A single read at the start of a file is not a sequential run, so it
    // arms no read-ahead.
    auto fds = make_files(dir, 64, 1 << 20);
    check_held("one read at offset 0", fds, {0}, 32);
    remove_files(dir, fds);

    // A file shorter than a window gets a buffer of the file's size.
    fds = make_files(dir, 64, 20 * 1024);
    check_held("two reads of a 20 KiB file", fds, {0, 4096}, 64);
    remove_files(dir, fds);

    // A read that does not continue the previous one drops the ring and
    // frees its buffers.
    fds = make_files(dir, 32, 1 << 20);
    check_held("three reads, then one elsewhere", fds, {0, 4096, 8192, 600 * 1024}, 32);
    remove_files(dir, fds);

    printf("%s\n", fails ? "FAIL" : "PASS ext4 read-ahead memory");
    return fails ? 1 : 0;
}
