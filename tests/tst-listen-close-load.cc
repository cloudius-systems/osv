/*
 * Copyright (C) 2026 Greg Burd
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

// Closing listening sockets from several threads at once while connections
// arrive on them.  Each round makes a loopback listener, starts a few
// non-blocking connects to it, and closes the listener, sometimes after the
// handshakes completed, sometimes while they are still arriving, sometimes
// after some clients reset their connection, and sometimes while another
// thread calls accept() on it.
//
// OSv's socket lock is the inpcb lock.  soclose() of a listener takes the
// accept lock and then the listener's lock, while tcp_input(), holding the
// listener's lock, could pass a segment that arrived during the close to
// sonewconn(), which takes the accept lock: the two threads deadlocked and
// all TCP stopped.  A watchdog turns that hang into a failure: when no round
// completes for a few seconds, or the test runs well past its duration, it
// reports the deadlock and aborts, which also stops the guest.
//
// This test also passes on Linux.
//
// Usage: tst-listen-close-load.so [seconds] [threads]

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

using clk = std::chrono::steady_clock;

static std::atomic<long> rounds{0}, problems{0};

// Make a non-blocking loopback listener on an ephemeral port.  It is
// non-blocking from its creation because the accept() thread of a round can
// race the close, and its descriptor number may by then name another
// thread's new listener, on which a blocking accept() would wait forever.
static int make_listener(sockaddr_in& a)
{
    int ls = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    a = {};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t al = sizeof a;
    if (ls < 0 || bind(ls, (sockaddr *)&a, sizeof a) || listen(ls, 128) ||
        getsockname(ls, (sockaddr *)&a, &al)) {
        printf("FAIL: listener setup: %s\n", strerror(errno));
        problems++;
        if (ls >= 0) {
            close(ls);
        }
        return -1;
    }
    return ls;
}

// One round: a listener, 1 to 40 connects, then the close.  The bits of
// seed choose the variant.
static void one_round(unsigned seed)
{
    sockaddr_in a;
    int ls = make_listener(a);
    if (ls < 0) {
        return;
    }
    int n = 1 + seed % 40;
    std::vector<int> clients;
    for (int i = 0; i < n; i++) {
        int s = socket(AF_INET, SOCK_STREAM, 0);
        if (s < 0) {
            printf("FAIL: socket: %s\n", strerror(errno));
            problems++;
            break;
        }
        fcntl(s, F_SETFL, O_NONBLOCK);
        connect(s, (sockaddr *)&a, sizeof a);
        clients.push_back(s);
    }

    // Some clients reset their connection while it waits in the queue.
    if (seed & 1) {
        for (size_t i = 0; i < clients.size(); i += 3) {
            pollfd p = {clients[i], POLLOUT, 0};
            poll(&p, 1, 100);
            linger l = {1, 0};
            setsockopt(clients[i], SOL_SOCKET, SO_LINGER, &l, sizeof l);
            close(clients[i]);
            clients[i] = -1;
        }
    }

    // Sometimes an accept() races the close of the listener.
    std::thread acceptor;
    if (seed & 2) {
        acceptor = std::thread([ls] {
            for (int k = 0; k < 5; k++) {
                int s = accept(ls, nullptr, nullptr);
                if (s >= 0) {
                    close(s);
                }
            }
        });
    }

    // Sometimes wait for the handshakes, sometimes close the listener at
    // once, while the connects are still arriving.
    if (seed & 4) {
        for (int s : clients) {
            if (s >= 0) {
                pollfd p = {s, POLLOUT, 0};
                poll(&p, 1, 200);
            }
        }
    }
    if (close(ls) != 0) {
        printf("FAIL: close() of the listener: %s\n", strerror(errno));
        problems++;
    }
    if (acceptor.joinable()) {
        acceptor.join();
    }
    for (int s : clients) {
        if (s >= 0) {
            close(s);
        }
    }
    rounds++;
}

int main(int argc, char **argv)
{
    int seconds = argc > 1 ? atoi(argv[1]) : 5;
    int nthreads = argc > 2 ? atoi(argv[2]) : 4;
    auto start = clk::now();
    auto end = start + std::chrono::seconds(seconds);

    // The watchdog: a round takes well under a second, so no completed
    // round for 5 seconds, or a run 10 seconds longer than asked, means the
    // threads are stuck.
    std::atomic<bool> done{false};
    std::thread watchdog([&] {
        long last = -1;
        auto last_change = clk::now();
        while (!done) {
            usleep(100000);
            long r = rounds.load();
            auto now = clk::now();
            if (r != last) {
                last = r;
                last_change = now;
            }
            if (!done && (now - last_change > std::chrono::seconds(5) ||
                          now > end + std::chrono::seconds(10))) {
                double at = std::chrono::duration<double>(last_change - start).count();
                printf("FAIL: no listener close completed for 5 seconds "
                       "after %ld rounds (last at %.1f s): deadlock\n", r, at);
                fflush(stdout);
                abort();
            }
        }
    });

    std::vector<std::thread> threads;
    for (int t = 0; t < nthreads; t++) {
        threads.emplace_back([t, end] {
            unsigned seed = 12345 + t * 7919;
            while (clk::now() < end) {
                seed = seed * 1103515245 + 12345;
                one_round(seed >> 8);
            }
        });
    }
    for (auto& t : threads) {
        t.join();
    }
    done = true;
    watchdog.join();

    // Check that the stack still works: a new listener accepts a connection.
    sockaddr_in a;
    int ls = make_listener(a);
    int c = socket(AF_INET, SOCK_STREAM, 0);
    bool ok = ls >= 0 && c >= 0 && !connect(c, (sockaddr *)&a, sizeof a);
    pollfd p = {ls, POLLIN, 0};
    ok = ok && poll(&p, 1, 2000) == 1;
    int s = ok ? accept(ls, nullptr, nullptr) : -1;
    ok = ok && s >= 0;
    printf("%s: a later listener accepts a connection\n", ok ? "PASS" : "FAIL");
    close(s);
    close(c);
    close(ls);

    int fails = !ok + (problems > 0);
    printf("%ld listener closes by %d threads in %d seconds, %ld problems\n",
           rounds.load(), nthreads, seconds, problems.load());
    printf("SUMMARY: 2 tests, %d failures\n", fails);
    return fails ? 1 : 0;
}
