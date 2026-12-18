/*
 * Copyright (C) 2026 Greg Burd
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

// ext4 (libext/lwext4) read/write throughput benchmark.
//
// Measures sequential write, sequential read and 4 KiB random read throughput
// of a file in a given directory, in MB/s.  It does not depend on the file
// system: point dir at an ext4 mount for the ext4 numbers, or at another
// mount for a comparison.
//
// Usage: misc-ext4-bench.so [dir [total [bs [mode]]]]
//   dir defaults to /tmp, total to 64 MiB and bs to 128 KiB.  Mode "all" (the
//   default) writes the file, reads it back with an integrity check, reads 4K
//   blocks at random offsets, and removes the file.  "write" only writes the
//   file (with fsync) and keeps it; "read" reads an existing file: a timed
//   sequential pass, the random 4K reads, then an untimed sequential pass at
//   the same block size that checks every byte.  Run "write" and "read" in two
//   boots for a cold read: a fresh guest has nothing cached, and with
//   --block-device-cache none the host page cache holds nothing either.
//
// On an fs=ext image the file goes on the ext4 root:
//   scripts/run.py --block-device-cache none
//     -e '/tests/misc-ext4-bench.so /tmp 0x200000000 131072 write'
//   scripts/run.py --block-device-cache none
//     -e '/tests/misc-ext4-bench.so /tmp 0x200000000 65536 read'

#include <fcntl.h>
#include <unistd.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <errno.h>
#include <sys/stat.h>
#include <chrono>
#include <vector>
#include <random>
#include <algorithm>
#include <cstdint>
#include <string>

using clk = std::chrono::steady_clock;

static double secs(clk::time_point a, clk::time_point b)
{
    return std::chrono::duration<double>(b - a).count();
}

// Encode the absolute 8-byte word index in little-endian order. Unlike a
// byte-periodic pattern, every 256KiB window contains different data.
static char pattern_byte(uint64_t offset)
{
    return char(((offset / 8) >> (8 * (offset % 8))) & 0xff);
}

// Fill buf[0..n) with the pattern for file offset `off`, a word at a time
// where the offset is word aligned: a per-byte loop would cap the benchmark
// at the CPU's speed rather than the file system's.
static void pattern_fill(char *buf, uint64_t off, size_t n)
{
    size_t i = 0;
    for (; i < n && (off + i) % 8; i++)
        buf[i] = pattern_byte(off + i);
    for (; i + 8 <= n; i += 8) {
        uint64_t w = (off + i) / 8;
        char b[8];
        for (int k = 0; k < 8; k++)
            b[k] = char((w >> (8 * k)) & 0xff);
        memcpy(buf + i, b, 8);
    }
    for (; i < n; i++)
        buf[i] = pattern_byte(off + i);
}

// Return the index of the first byte of buf[0..n) that does not match the
// pattern for file offset `off`, or n if all match.
static size_t pattern_check(const char *buf, uint64_t off, size_t n)
{
    std::vector<char> want(std::min(n, (size_t)65536));
    for (size_t i = 0; i < n; i += want.size()) {
        size_t m = std::min(want.size(), n - i);
        pattern_fill(want.data(), off + i, m);
        if (memcmp(buf + i, want.data(), m)) {
            for (size_t k = 0; k < m; k++)
                if (buf[i + k] != want[k])
                    return i + k;
        }
    }
    return n;
}

// Write `total` bytes to `path` in `bs`-sized chunks; return MB/s.
static double bench_write(const char *path, size_t total, size_t bs, bool do_fsync)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) { perror("open(write)"); return -1; }
    std::vector<char> buf(bs);

    auto t0 = clk::now();
    size_t written = 0;
    while (written < total) {
        // Absolute-offset pattern so a sequential read can verify integrity
        // regardless of chunk size / read-ahead window boundaries.
        size_t chunk = std::min(bs, total - written);
        pattern_fill(buf.data(), written, chunk);
        ssize_t n = write(fd, buf.data(), chunk);
        if (n != (ssize_t)chunk) { perror("write"); close(fd); return -1; }
        written += n;
    }
    if (do_fsync && fsync(fd) != 0) { perror("fsync"); close(fd); return -1; }
    auto t1 = clk::now();
    close(fd);
    return (total / (1024.0 * 1024.0)) / secs(t0, t1);
}

// Sequential read of `total` bytes in `bs` chunks; return MB/s. If verify is
// set, checks each byte against its absolute-offset word index.
static double bench_read_seq(const char *path, size_t total, size_t bs, bool verify = false)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) { perror("open(read)"); return -1; }
    std::vector<char> buf(bs);
    auto t0 = clk::now();
    size_t rd = 0;
    while (rd < total) {
        ssize_t n = read(fd, buf.data(), std::min(bs, total - rd));
        if (n <= 0) {
            fprintf(stderr, "read: error or premature EOF after %zu bytes\n", rd);
            close(fd);
            return -1;
        }
        if (verify) {
            size_t i = pattern_check(buf.data(), rd, n);
            if (i < (size_t)n) {
                fprintf(stderr, "verify: byte %zu is %d, want %d\n", rd + i,
                        (unsigned char)buf[i], (unsigned char)pattern_byte(rd + i));
                close(fd);
                return -2;
            }
        }
        rd += n;
    }
    auto t1 = clk::now();
    close(fd);
    return (rd / (1024.0 * 1024.0)) / secs(t0, t1);
}

// Random read: `count` reads of `bs` at random block offsets; return MB/s.
static double bench_read_rand(const char *path, size_t file_size, size_t bs, int count)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) { perror("open(rand)"); return -1; }
    std::vector<char> buf(bs);
    std::mt19937_64 rng(12345);
    size_t nblocks = file_size / bs;
    std::uniform_int_distribution<size_t> dist(0, nblocks ? nblocks - 1 : 0);

    auto t0 = clk::now();
    size_t rd = 0;
    for (int i = 0; i < count; i++) {
        off_t off = (off_t)dist(rng) * bs;
        ssize_t n = pread(fd, buf.data(), bs, off);
        if (n != (ssize_t)bs) { fprintf(stderr, "short random read\n"); close(fd); return -1; }
        rd += n;
    }
    auto t1 = clk::now();
    close(fd);
    return (rd / (1024.0 * 1024.0)) / secs(t0, t1);
}

int main(int argc, char **argv)
{
    const char *dir = (argc > 1) ? argv[1] : "/tmp";
    size_t total = (argc > 2) ? strtoull(argv[2], nullptr, 0) : (64UL << 20); // 64 MiB
    size_t bs = (argc > 3) ? strtoull(argv[3], nullptr, 0) : (128UL << 10);   // 128 KiB
    std::string mode = (argc > 4) ? argv[4] : "all";

    if (!bs || total < 4096) { fprintf(stderr, "invalid sizes\n"); return 1; }
    if (mode != "all" && mode != "write" && mode != "read") {
        fprintf(stderr, "invalid mode %s: want all, write or read\n", mode.c_str());
        return 1;
    }

    char path[512];
    snprintf(path, sizeof(path), "%s/bench.dat", dir);

    fprintf(stderr, "ext4-bench: dir=%s total=%zuMiB bs=%zuKiB mode=%s\n",
            dir, total >> 20, bs >> 10, mode.c_str());

    if (mode == "write") {
        double w = bench_write(path, total, bs, /*fsync=*/true);
        fprintf(stderr, "RESULT seq_write_fsync %.1f MB/s\n", w);
        fprintf(stderr, "ext4-bench done\n");
        return w > 0 ? 0 : 1;
    }

    if (mode == "read") {
        struct stat st;
        if (stat(path, &st) != 0 || (size_t)st.st_size < total) {
            fprintf(stderr, "read: %s is missing or shorter than %zu bytes\n", path, total);
            return 1;
        }
        double rs = bench_read_seq(path, total, bs);
        double rr = bench_read_rand(path, total, 4096, 4096);
        double rv = bench_read_seq(path, total, bs, /*verify=*/true);
        fprintf(stderr, "RESULT seq_read        %.1f MB/s\n", rs);
        fprintf(stderr, "RESULT rand_read_4k    %.1f MB/s\n", rr);
        fprintf(stderr, "RESULT seq_read_verify %s\n", rv > 0 ? "ok" : "mismatch");
        fprintf(stderr, "ext4-bench done\n");
        return (rs > 0 && rr > 0 && rv > 0) ? 0 : 1;
    }

    double w   = bench_write(path, total, bs, /*fsync=*/true);
    double rs  = bench_read_seq(path, total, bs, /*verify=*/true); // warm + integrity check
    double rr  = bench_read_rand(path, total, 4096, 4096); // 4K random, 4096 ops

    fprintf(stderr, "RESULT seq_write_fsync %.1f MB/s\n", w);
    fprintf(stderr, "RESULT seq_read        %.1f MB/s\n", rs);
    fprintf(stderr, "RESULT rand_read_4k    %.1f MB/s\n", rr);

    unlink(path);
    fprintf(stderr, "ext4-bench done\n");
    return (w > 0 && rs > 0 && rr > 0) ? 0 : 1;
}
