/*
 * Copyright (C) 2026 Greg Burd
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

// sendmsg() and recvmsg() with ancillary data (control messages).
//
// A malformed control message fails sendmsg() with EINVAL, as on Linux, and
// a recvmsg() that offers a control buffer when there is no ancillary data
// reports msg_controllen 0.  Neither call may change the caller's struct
// msghdr except for the fields recvmsg() reports, and too many iovecs fail
// with EMSGSIZE rather than stopping the program.  This test also passes on
// Linux:
// g++ -g -std=c++11 tests/tst-sendmsg-cmsg.cc -o /tmp/tst-sendmsg-cmsg

#include <sys/socket.h>
#include <sys/uio.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <limits.h>
#include <errno.h>
#include <string.h>
#include <stdio.h>

static int tests = 0, fails = 0;

static void report(bool ok, const char* msg)
{
    ++tests;
    fails += !ok;
    printf("%s: %s\n", ok ? "PASS" : "FAIL", msg);
}

// A control buffer big enough for one message carrying one int.
union cmsg_buf {
    char buf[CMSG_SPACE(sizeof(int))];
    struct cmsghdr align;
};

// Fill @m to send the byte @b to @to with one control message of the given
// level and type carrying the int @val.
static void prepare(struct msghdr* m, struct iovec* iov, char* b, cmsg_buf* c,
                    struct sockaddr_in* to, int level, int type, int val)
{
    memset(m, 0, sizeof(*m));
    memset(c, 0, sizeof(*c));
    iov->iov_base = b;
    iov->iov_len = 1;
    m->msg_name = to;
    m->msg_namelen = sizeof(*to);
    m->msg_iov = iov;
    m->msg_iovlen = 1;
    m->msg_control = c->buf;
    m->msg_controllen = sizeof(c->buf);
    struct cmsghdr* h = CMSG_FIRSTHDR(m);
    h->cmsg_level = level;
    h->cmsg_type = type;
    h->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(h), &val, sizeof(int));
}

// A UDP socket bound to the loopback address; its address goes to *@a.
static int udp_socket(struct sockaddr_in* a)
{
    socklen_t al = sizeof(*a);
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    memset(a, 0, sizeof(*a));
    a->sin_family = AF_INET;
    a->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (s < 0 || bind(s, (struct sockaddr*)a, sizeof(*a)) < 0 ||
        getsockname(s, (struct sockaddr*)a, &al) < 0) {
        return -1;
    }
    return s;
}

static void test_udp()
{
    struct sockaddr_in a;
    int u = udp_socket(&a);
    report(u >= 0, "UDP socket on the loopback address");
    if (u < 0) {
        return;
    }

    // A malformed control message: its length runs past the buffer.  The
    // type is one OSv translates, so the length is what gets checked.
    struct msghdr m;
    struct iovec iov;
    cmsg_buf c;
    char out = 'u', in = 0;
    prepare(&m, &iov, &out, &c, &a, IPPROTO_IP, IP_PKTINFO, 0);
    CMSG_FIRSTHDR(&m)->cmsg_len = sizeof(c.buf) + 1;
    ssize_t r = sendmsg(u, &m, 0);
    report(r == -1 && errno == EINVAL, "cmsg_len past the buffer: EINVAL");

    // Shorter than a header.
    prepare(&m, &iov, &out, &c, &a, IPPROTO_IP, IP_PKTINFO, 0);
    CMSG_FIRSTHDR(&m)->cmsg_len = sizeof(struct cmsghdr) - 1;
    r = sendmsg(u, &m, 0);
    report(r == -1 && errno == EINVAL, "cmsg_len shorter than a header: EINVAL");

    // A well-formed IP_TOS message: Linux sends the datagram with that TOS;
    // OSv, which does not translate IP_TOS, fails with EINVAL.  Either way
    // the call returns and the caller's msghdr is unchanged.
    prepare(&m, &iov, &out, &c, &a, IPPROTO_IP, IP_TOS, 0x10);
    struct msghdr before = m;
    r = sendmsg(u, &m, 0);
    printf("IP_TOS sendmsg returned %zd (%s)\n", r, r < 0 ? strerror(errno) : "sent");
    report(r == 1 || (r == -1 && errno == EINVAL),
           "IP_TOS control message: sent, or EINVAL");
    report(!memcmp(&before, &m, sizeof(m)), "sendmsg() leaves the msghdr unchanged");
    if (r == 1) {
        report(recv(u, &in, 1, 0) == 1 && in == 'u', "IP_TOS datagram received");
    }

    // No control message at all, with a non-NULL msg_control and
    // msg_controllen 0 (as ping sends): the datagram goes out.
    prepare(&m, &iov, &out, &c, &a, IPPROTO_IP, IP_TOS, 0x10);
    m.msg_controllen = 0;
    before = m;
    r = sendmsg(u, &m, 0);
    report(r == 1, "msg_controllen 0: sent");
    report(!memcmp(&before, &m, sizeof(m)), "sendmsg() leaves msg_name and msg_control alone");
    // The same msghdr again, as a program sending to one peer does.
    r = sendmsg(u, &m, 0);
    report(r == 1, "sendmsg() again with the same msghdr: sent");
    report(recv(u, &in, 1, 0) == 1 && in == 'u', "first datagram received");

    // recvmsg() offering a control buffer: there is no ancillary data, so
    // msg_controllen comes back 0 and msg_control is left alone.
    struct sockaddr_in from;
    iov.iov_base = &in;
    iov.iov_len = 1;
    memset(&m, 0, sizeof(m));
    m.msg_name = &from;
    m.msg_namelen = sizeof(from);
    m.msg_iov = &iov;
    m.msg_iovlen = 1;
    m.msg_control = c.buf;
    m.msg_controllen = sizeof(c.buf);
    in = 0;
    r = recvmsg(u, &m, 0);
    report(r == 1 && in == 'u', "recvmsg() with a control buffer receives the datagram");
    report(m.msg_controllen == 0, "recvmsg() without ancillary data: msg_controllen 0");
    report(m.msg_control == c.buf, "recvmsg() leaves msg_control alone");
    report(m.msg_namelen == sizeof(from) && from.sin_port == a.sin_port,
           "recvmsg() reports the sender");
    close(u);
}

// More iovecs than IOV_MAX: EMSGSIZE from both calls, as on Linux.
static void test_too_many_iovecs()
{
    static struct iovec iov[IOV_MAX + 1];
    static char b[IOV_MAX + 1];
    for (int i = 0; i <= IOV_MAX; i++) {
        iov[i].iov_base = &b[i];
        iov[i].iov_len = 1;
    }
    struct sockaddr_in a;
    int u = udp_socket(&a);
    struct msghdr m;
    memset(&m, 0, sizeof(m));
    m.msg_name = &a;
    m.msg_namelen = sizeof(a);
    m.msg_iov = iov;
    m.msg_iovlen = IOV_MAX + 1;
    ssize_t r = sendmsg(u, &m, 0);
    report(r == -1 && errno == EMSGSIZE, "sendmsg() with IOV_MAX + 1 iovecs: EMSGSIZE");
    memset(&m, 0, sizeof(m));
    m.msg_iov = iov;
    m.msg_iovlen = IOV_MAX + 1;
    r = recvmsg(u, &m, MSG_DONTWAIT);
    report(r == -1 && errno == EMSGSIZE, "recvmsg() with IOV_MAX + 1 iovecs: EMSGSIZE");
    close(u);
}

int main()
{
    test_udp();
    test_too_many_iovecs();
    printf("SUMMARY: %d tests, %d failures\n", tests, fails);
    return fails == 0 ? 0 : 1;
}
