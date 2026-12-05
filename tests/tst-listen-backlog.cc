/*
 * Copyright (C) 2026 Greg Burd
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

// listen() must honour the application's backlog.  A server that asks for
// listen(fd, 1000) and has not accepted yet must queue at least 900 completed
// connections.  Past the queue limit the stack drops the client's final ACK
// and keeps the SYN cache entry, so the client believes it is connected but
// the server cannot accept it until the SYN-ACK is retransmitted 3 s later.
// So both ends are checked: each client sees its connect complete, and the
// server accepts all of them within 1 s.  On the current tree the server
// accepts 193.
//
// A backlog of 0 is not "as many as allowed": Linux keeps it at 0, and OSv
// raises it only to its floor of 128 (SOMAXCONN in the kernel).  So a server
// that asks for listen(fd, 0) and has not accepted yet gets at least 128 of
// the completed connections queued, but not all of them.

#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <poll.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <cstdio>
#include <vector>
#include <algorithm>

// The smallest listen queue OSv gives (SOMAXCONN in the kernel).
static constexpr int listen_floor = 128;

// Listen with the given backlog, connect nconn clients, and return how many
// the server accepts within 1 s; *done is set to how many clients saw their
// connect complete.  Returns -1 if the test cannot be set up.
static int trial(int backlog, int nconn, int *done)
{
    int ls = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in a = {};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = 0;
    if (ls < 0 || bind(ls, (struct sockaddr *)&a, sizeof(a)) != 0 ||
        listen(ls, backlog) != 0) {
        printf("FAIL: listen setup: errno %d\n", errno);
        return -1;
    }
    socklen_t alen = sizeof(a);
    getsockname(ls, (struct sockaddr *)&a, &alen);

    // Connect in batches of 50 and let each batch's handshakes finish before
    // the next: a burst of 900 SYNs would overflow the loopback input queue
    // (256 packets) and lose packets for a reason that has nothing to do with
    // the listen queue.
    std::vector<int> fds;
    int failed = 0;
    *done = 0;
    for (int base = 0; base < nconn; base += 50) {
        int n = std::min(50, nconn - base);
        std::vector<struct pollfd> p(n);
        for (int i = 0; i < n; i++) {
            int s = socket(AF_INET, SOCK_STREAM, 0);
            if (s < 0) {
                printf("FAIL: socket %d: errno %d\n", base + i, errno);
                return -1;
            }
            fcntl(s, F_SETFL, fcntl(s, F_GETFL) | O_NONBLOCK);
            if (connect(s, (struct sockaddr *)&a, sizeof(a)) != 0 &&
                errno != EINPROGRESS) {
                printf("FAIL: connect %d: errno %d\n", base + i, errno);
                return -1;
            }
            fds.push_back(s);
            p[i] = {s, POLLOUT, 0};
        }
        // Up to 500 ms per batch: plenty on loopback, and short of the 1 s
        // SYN retransmit.
        int settled = 0;
        for (int round = 0; round < 50 && settled < n; round++) {
            poll(p.data(), n, 10);
            for (auto &e : p) {
                if (e.fd < 0 || !e.revents) {
                    continue;
                }
                int err = 0;
                socklen_t el = sizeof(err);
                getsockopt(e.fd, SOL_SOCKET, SO_ERROR, &err, &el);
                e.fd = -1;
                settled++;
                (err == 0 ? *done : failed)++;
            }
        }
    }
    printf("listen(%d): %d of %d connects completed, %d failed, %d pending\n",
           backlog, *done, nconn, failed, nconn - *done - failed);

    // Accept for 1 s: everything the listen queue holds, none of what waits
    // for the 3 s SYN-ACK retransmit.
    fcntl(ls, F_SETFL, fcntl(ls, F_GETFL) | O_NONBLOCK);
    std::vector<int> acc;
    struct pollfd lp = {ls, POLLIN, 0};
    for (int round = 0; round < 100 && (int)acc.size() < nconn; round++) {
        int c;
        while ((c = accept(ls, nullptr, nullptr)) >= 0) {
            acc.push_back(c);
        }
        poll(&lp, 1, 10);
    }
    int accepted = acc.size();
    printf("accepted %d of %d within 1 s\n", accepted, nconn);
    fflush(stdout);

    // Empty the queue before closing the listener: closing a listener that
    // still holds unaccepted connections is a separate problem.  Connections
    // past the limit reach the server on SYN-ACK retransmits, 3 s later, so
    // accept until as many as completed on the client side are accepted (up
    // to 30 s).  Then reset the clients rather than close them: a FIN from a
    // client the server has not accepted would complete its connection and
    // queue it.  Accept once more for 100 ms for anything that was queued
    // just before the reset; accept() may report ECONNABORTED for it.
    for (int round = 0; round < 3000 && (int)acc.size() < *done; round++) {
        int c;
        while ((c = accept(ls, nullptr, nullptr)) >= 0) {
            acc.push_back(c);
        }
        poll(&lp, 1, 10);
    }
    struct linger reset = {1, 0};
    for (int s : fds) {
        setsockopt(s, SOL_SOCKET, SO_LINGER, &reset, sizeof(reset));
        close(s);
    }
    for (int round = 0; round < 10; round++) {
        for (int k = 0; k <= nconn; k++) {
            int c = accept(ls, nullptr, nullptr);
            if (c >= 0) {
                acc.push_back(c);
            } else if (errno != ECONNABORTED) {
                break;
            }
        }
        poll(&lp, 1, 10);
    }
    for (int s : acc) {
        close(s);
    }
    close(ls);
    return accepted;
}

int main()
{
    int failures = 0;
    int done;
    int accepted = trial(1000, 900, &done);
    if (accepted < 0) {
        return 1;
    }
    bool ok = done >= 900;
    printf("%s: 900 clients complete the handshake with listen(fd, 1000)\n",
           ok ? "PASS" : "FAIL");
    failures += !ok;
    ok = accepted >= 900;
    printf("%s: the server accepts all 900 within 1 s\n", ok ? "PASS" : "FAIL");
    failures += !ok;

    accepted = trial(0, 300, &done);
    if (accepted < 0) {
        return 1;
    }
    ok = accepted >= listen_floor && accepted < done;
    printf("%s: listen(fd, 0) queues %d of %d, at least %d and not all\n",
           ok ? "PASS" : "FAIL", accepted, done, listen_floor);
    failures += !ok;

    printf("SUMMARY: %d failures\n", failures);
    return failures ? 1 : 0;
}
