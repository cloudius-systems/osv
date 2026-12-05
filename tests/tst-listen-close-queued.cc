/*
 * Copyright (C) 2026 Nadav Har'El
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

// Closing a listening socket that still has connections waiting to be
// accepted. Each waiting connection is aborted: its client gets a reset.
// OSv used to free each waiting socket twice in this case (once inside
// soisdisconnected(), once in soabort()), and crashed with a page fault at
// address 0 on the first close.
//
// This test also passes on Linux.

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <poll.h>
#include <fcntl.h>
#include <unistd.h>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <vector>

static int tests = 0, fails = 0;

static void report(bool ok, const char *msg, int n)
{
    tests++;
    fails += !ok;
    printf("%s: %s (%d queued)\n", ok ? "PASS" : "FAIL", msg, n);
}

// Make a listener on a loopback port, connect n non-blocking clients to it,
// wait until their handshakes complete (so the connections wait in the
// listener's accept queue), then close the listener without accepting them.
static void close_with_queued(int n)
{
    int ls = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a = {};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (ls < 0 || bind(ls, (sockaddr *)&a, sizeof a) || listen(ls, 128)) {
        report(false, "listener setup", n);
        return;
    }
    socklen_t al = sizeof a;
    getsockname(ls, (sockaddr *)&a, &al);

    std::vector<int> clients;
    int connected = 0;
    for (int i = 0; i < n; i++) {
        int s = socket(AF_INET, SOCK_STREAM, 0);
        fcntl(s, F_SETFL, O_NONBLOCK);
        connect(s, (sockaddr *)&a, sizeof a);
        clients.push_back(s);
    }
    for (int s : clients) {
        pollfd p = {s, POLLOUT, 0};
        int err = 0;
        socklen_t el = sizeof err;
        if (poll(&p, 1, 2000) == 1 && !getsockopt(s, SOL_SOCKET, SO_ERROR, &err, &el) && !err) {
            connected++;
        }
    }
    report(connected == n, "every client connected before the listener closed", n);

    // Check that the listener closes (this crashed OSv).
    report(close(ls) == 0, "close() of the listener succeeds", n);

    // Check that every waiting connection was reset.
    int reset = 0;
    for (int s : clients) {
        pollfd p = {s, POLLIN, 0};
        char c;
        if (poll(&p, 1, 2000) == 1 && recv(s, &c, 1, 0) < 0 && errno == ECONNRESET) {
            reset++;
        }
        close(s);
    }
    report(reset == n, "every client sees ECONNRESET", n);
}

int main()
{
    for (int round = 0; round < 5; round++) {
        close_with_queued(1);
        close_with_queued(10);
    }

    // Check that the stack still works: a new listener accepts a connection.
    int ls = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a = {};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t al = sizeof a;
    bool ok = ls >= 0 && !bind(ls, (sockaddr *)&a, sizeof a) && !listen(ls, 1) &&
              !getsockname(ls, (sockaddr *)&a, &al);
    int c = socket(AF_INET, SOCK_STREAM, 0);
    ok = ok && c >= 0 && !connect(c, (sockaddr *)&a, sizeof a);
    int s = ok ? accept(ls, nullptr, nullptr) : -1;
    report(s >= 0, "a later listener accepts a connection", 1);
    close(s);
    close(c);
    close(ls);

    printf("SUMMARY: %d tests, %d failures\n", tests, fails);
    return fails ? 1 : 0;
}
