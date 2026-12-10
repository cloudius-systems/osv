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
#include <sys/un.h>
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

// Send @len bytes of @buf over @sock, split across two iovecs.
static ssize_t send2(int sock, const char* buf, size_t len, int flags)
{
    struct iovec iov[2] = {
        { (void*)buf, len / 2 },
        { (void*)(buf + len / 2), len - len / 2 },
    };
    struct msghdr m;
    memset(&m, 0, sizeof(m));
    m.msg_iov = iov;
    m.msg_iovlen = 2;
    return sendmsg(sock, &m, flags);
}

// Receive into @buf, split across two iovecs, offering a control buffer.
static ssize_t recv2(int sock, char* buf, size_t len, int flags, struct msghdr* m,
                     cmsg_buf* c)
{
    static struct iovec iov[2];
    iov[0] = { buf, len / 2 };
    iov[1] = { buf + len / 2, len - len / 2 };
    memset(m, 0, sizeof(*m));
    m->msg_iov = iov;
    m->msg_iovlen = 2;
    m->msg_control = c->buf;
    m->msg_controllen = sizeof(c->buf);
    return recvmsg(sock, m, flags);
}

// sendmsg() and recvmsg() on a socketpair, with no ancillary data.
static void test_socketpair()
{
    int sv[2];
    report(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0, "socketpair(AF_UNIX, SOCK_STREAM)");

    char in[8] = {};
    struct msghdr m;
    cmsg_buf c;
    ssize_t r;
    report(send2(sv[0], "abcdef", 6, 0) == 6, "socketpair: sendmsg() of 6 bytes in 2 iovecs");
    r = recv2(sv[1], in, 6, 0, &m, &c);
    report(r == 6 && !memcmp(in, "abcdef", 6), "socketpair: recvmsg() into 2 iovecs");
    report(m.msg_controllen == 0, "socketpair: no ancillary data, msg_controllen 0");

    // A destination address on a connected stream socket: EISCONN.  A
    // nonzero msg_namelen with no msg_name is no address, and is sent.
    struct sockaddr_un to;
    memset(&to, 0, sizeof(to));
    to.sun_family = AF_UNIX;
    struct iovec one = { (void*)"n", 1 };
    struct msghdr mn;
    memset(&mn, 0, sizeof(mn));
    mn.msg_iov = &one;
    mn.msg_iovlen = 1;
    mn.msg_name = &to;
    mn.msg_namelen = sizeof(to);
    r = sendmsg(sv[0], &mn, 0);
    report(r == -1 && errno == EISCONN, "socketpair: sendmsg() to an address: EISCONN");
    mn.msg_name = nullptr;
    report(sendmsg(sv[0], &mn, 0) == 1, "socketpair: msg_namelen without msg_name: sent");
    r = recv2(sv[1], in, 1, 0, &m, &c);
    report(r == 1 && in[0] == 'n', "socketpair: that byte arrives");

    // A recvmsg() of what write() sent, and the other direction.
    report(write(sv[1], "xyz", 3) == 3, "socketpair: write() the other way");
    r = recv2(sv[0], in, 8, 0, &m, &c);
    report(r == 3 && !memcmp(in, "xyz", 3), "socketpair: recvmsg() returns what is there");

    r = recv2(sv[1], in, 8, MSG_DONTWAIT, &m, &c);
    report(r == -1 && errno == EAGAIN, "socketpair: recvmsg(MSG_DONTWAIT) with nothing queued: EAGAIN");
    // MSG_PEEK: Linux returns the byte and leaves it queued; a system that
    // does not peek on a socketpair fails with EOPNOTSUPP.  Either way the
    // byte is still there for the next recvmsg().
    report(write(sv[0], "p", 1) == 1, "socketpair: queue one byte");
    r = recv2(sv[1], in, 2, MSG_PEEK | MSG_DONTWAIT, &m, &c);
    report((r == 1 && in[0] == 'p') || (r == -1 && errno == EOPNOTSUPP),
           "socketpair: recvmsg(MSG_PEEK): the byte, or EOPNOTSUPP");
    in[0] = 0;
    r = recv2(sv[1], in, 2, 0, &m, &c);
    report(r == 1 && in[0] == 'p', "socketpair: the byte is still there");

    close(sv[0]);
    r = recv2(sv[1], in, 8, 0, &m, &c);
    report(r == 0, "socketpair: recvmsg() after the peer closed: 0");
    r = send2(sv[1], "q", 1, MSG_NOSIGNAL);
    report(r == -1 && errno == EPIPE, "socketpair: sendmsg() after the peer closed: EPIPE");
    close(sv[1]);
}

int main()
{
    test_udp();
    test_too_many_iovecs();
    test_socketpair();
    printf("SUMMARY: %d tests, %d failures\n", tests, fails);
    return fails == 0 ? 0 : 1;
}
