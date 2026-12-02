/*
 * Copyright (C) 2026 Greg Burd
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

// Checks that a blocking read of /dev/random returns on a machine with no
// hardware random number source (no virtio-rng, RDRAND or RNDR), where the
// kernel can seed the pool only from interrupts.
//
// scripts/test.py runs this test with run.py --no-rng.  With a hardware
// source the pool is seeded from it at boot, so the read proves nothing and
// the test skips.  The read happens in a thread, so a pool that never seeds
// fails the test instead of hanging it.

#include <fcntl.h>
#include <unistd.h>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <thread>

#include <dev/random/randomdev.h>
#include <dev/random/random_adaptors.h>
#include <dev/random/live_entropy_sources.h>

using namespace std::chrono;

// Static, because a reader still blocked when main() gives up outlives it.
static std::atomic<ssize_t> got{-2};

int main()
{
    if (!live_entropy_sources_empty()) {
        printf("SKIP: a hardware random number source is present\n");
        return 0;
    }

    bool seeded_at_start = random_adaptor->seeded;
    auto start = steady_clock::now();
    std::thread reader([] {
        unsigned char buf[16];
        int fd = open("/dev/random", O_RDONLY);
        if (fd < 0) {
            got = -1;
            return;
        }
        got = read(fd, buf, sizeof(buf));
        close(fd);
    });
    for (int i = 0; i < 300 && got == -2; i++) {
        std::this_thread::sleep_for(milliseconds(100));
    }
    ssize_t n = got;
    if (n == 16) {
        long ms = duration_cast<milliseconds>(steady_clock::now() - start).count();
        printf("PASS: /dev/random returned 16 bytes after %ld ms (%s at start)\n",
            ms, seeded_at_start ? "seeded" : "unseeded");
        reader.join();
        return 0;
    }
    if (n == -2) {
        printf("FAIL: /dev/random still blocked after 30 s\n");
    } else {
        printf("FAIL: /dev/random open or read failed (%zd)\n", n);
    }
    // The reader may never return; leave without joining it.
    fflush(stdout);
    _exit(1);
}
