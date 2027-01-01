/*
 * Copyright (C) 2026 Greg Burd
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

// Read files sequentially from a ZFS root in several threads, one file per
// thread, 128 KiB at a time:
//   create <files> <MiB>            write the files, incompressible data
//   read <files> <MiB>              read each file in its own thread
//   delete <files>                  remove those that exist
// Run "create" and "read" in different boots, so that the cache starts cold.
// In a guest much smaller than the files, "read" shows whether the ARC gives
// memory back as fast as prefetching fills it.  Every block is checked.
// scripts/tests/test_zfs_cold_read.py runs it.

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <thread>
#include <vector>

static constexpr size_t block_size = 128 << 10;
static constexpr size_t words = block_size / sizeof(uint64_t);

static std::string path(int file)
{
    return "/tmp/misc-zfs-cold-read." + std::to_string(file);
}

// What the first and the last word of a block hold: its place.
static uint64_t tag(int file, size_t block)
{
    return ((uint64_t)(file + 1) << 40) | (block + 1);
}

// Fill a block with xorshift output, which no compressor shrinks, between two
// copies of its tag.
static void fill(uint64_t *buf, int file, size_t block)
{
    uint64_t x = 88172645463325252ULL ^ tag(file, block);
    for (size_t i = 0; i < words; i++) {
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        buf[i] = x;
    }
    buf[0] = buf[words - 1] = tag(file, block);
}

static bool create_file(int file, size_t blocks)
{
    int fd = open(path(file).c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        perror("open for write");
        return false;
    }
    std::unique_ptr<uint64_t[]> buf(new uint64_t[words]);
    bool ok = true;
    for (size_t b = 0; ok && b < blocks; b++) {
        fill(buf.get(), file, b);
        if (write(fd, buf.get(), block_size) != (ssize_t)block_size) {
            perror("write");
            ok = false;
        }
    }
    if (ok && fsync(fd) != 0) {
        perror("fsync");
        ok = false;
    }
    close(fd);
    return ok;
}

// Checking only the ends of a block keeps the reader faster than the disk.
static bool read_file(int file, size_t blocks)
{
    int fd = open(path(file).c_str(), O_RDONLY);
    if (fd < 0) {
        perror("open");
        return false;
    }
    std::unique_ptr<uint64_t[]> buf(new uint64_t[words]);
    bool ok = true;
    for (size_t b = 0; ok && b < blocks; b++) {
        ssize_t n = pread(fd, buf.get(), block_size, (off_t)(b * block_size));
        if (n != (ssize_t)block_size) {
            perror("pread");
            ok = false;
        } else if (buf[0] != tag(file, b) || buf[words - 1] != tag(file, b)) {
            printf("cold-read: wrong data in file %d block %zu\n", file, b);
            ok = false;
        }
    }
    close(fd);
    return ok;
}

static int usage()
{
    fprintf(stderr, "usage: misc-zfs-cold-read.so create <files> <MiB> | "
                    "read <files> <MiB> | delete <files>\n");
    return 2;
}

int main(int argc, char **argv)
{
    std::string mode = argc > 2 ? argv[1] : "";
    int files = argc > 2 ? atoi(argv[2]) : 0;
    size_t mib = argc > 3 ? atoi(argv[3]) : 0;
    if (files < 1) {
        return usage();
    }
    if (mode == "delete") {
        for (int i = 0; i < files; i++) {
            if (unlink(path(i).c_str()) != 0 && errno != ENOENT) {
                perror("unlink");
                return 1;
            }
        }
        printf("cold-read: deleted\n");
        return 0;
    }
    if (mib < 1 || (mode != "create" && mode != "read")) {
        return usage();
    }
    size_t blocks = (mib << 20) / block_size;
    if (mode == "create") {
        for (int i = 0; i < files; i++) {
            if (!create_file(i, blocks)) {
                return 1;
            }
        }
        printf("cold-read: created %d files of %zu MiB\n", files, mib);
        return 0;
    }

    std::atomic<int> failed(0);
    auto start = std::chrono::steady_clock::now();
    std::vector<std::thread> threads;
    for (int i = 0; i < files; i++) {
        threads.emplace_back([&, i] {
            if (!read_file(i, blocks)) {
                failed++;
            }
        });
    }
    for (auto &t : threads) {
        t.join();
    }
    double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    printf("cold-read: files=%d mib=%zu secs=%.3f mbps=%.1f failed=%d\n", files, mib,
           secs, files * (double)(mib << 20) / 1e6 / secs, failed.load());
    return failed ? 1 : 0;
}
