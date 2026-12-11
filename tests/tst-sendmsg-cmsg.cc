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
#include <signal.h>
#include <stdint.h>
#include <errno.h>
#include <string.h>
#include <stdio.h>

#include <thread>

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

// Send @len bytes of @data over @sock with an SCM_RIGHTS message passing @n
// fds.
static ssize_t send_buf_fds(int sock, const char* data, size_t len, const int* fds, int n)
{
    alignas(struct cmsghdr) char buf[CMSG_SPACE(8 * sizeof(int))] = {};
    struct iovec iov = { (void*)data, len };
    struct msghdr m;
    memset(&m, 0, sizeof(m));
    m.msg_iov = &iov;
    m.msg_iovlen = 1;
    m.msg_control = buf;
    m.msg_controllen = CMSG_SPACE(n * sizeof(int));
    struct cmsghdr* h = CMSG_FIRSTHDR(&m);
    h->cmsg_level = SOL_SOCKET;
    h->cmsg_type = SCM_RIGHTS;
    h->cmsg_len = CMSG_LEN(n * sizeof(int));
    memcpy(CMSG_DATA(h), fds, n * sizeof(int));
    return sendmsg(sock, &m, 0);
}

// Send one byte @b over @sock with an SCM_RIGHTS message passing @n fds.
static ssize_t send_fds(int sock, char b, const int* fds, int n)
{
    return send_buf_fds(sock, &b, 1, fds, n);
}

// Receive up to @len bytes into @b from @sock with a control buffer of
// @ctl bytes; the fds received go to @fds (at most 8), their count to *@n.
static ssize_t recv_fds(int sock, char* b, size_t len, size_t ctl, int* fds, int* n,
                        int* flags)
{
    alignas(struct cmsghdr) char buf[CMSG_SPACE(8 * sizeof(int))] = {};
    struct iovec iov = { b, len };
    struct msghdr m;
    memset(&m, 0, sizeof(m));
    m.msg_iov = &iov;
    m.msg_iovlen = 1;
    m.msg_control = ctl ? buf : nullptr;
    m.msg_controllen = ctl;
    *n = 0;
    ssize_t r = recvmsg(sock, &m, 0);
    if (r < 0) {
        return r;
    }
    for (struct cmsghdr* h = CMSG_FIRSTHDR(&m); h; h = CMSG_NXTHDR(&m, h)) {
        if (h->cmsg_level == SOL_SOCKET && h->cmsg_type == SCM_RIGHTS) {
            int k = (h->cmsg_len - CMSG_LEN(0)) / sizeof(int);
            memcpy(fds + *n, CMSG_DATA(h), k * sizeof(int));
            *n += k;
        }
    }
    *flags = m.msg_flags;
    return r;
}

// Whether the read end of the pipe whose write end is @wr is still open
// somewhere: with no read end left, a write fails with EPIPE.
static bool pipe_read_end_open(int wr)
{
    return write(wr, "", 1) == 1;
}

// SCM_RIGHTS on a socketpair: the files travel with their byte.
static void test_rights()
{
    signal(SIGPIPE, SIG_IGN);
    int sv[2], p[2], q[2];
    report(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0 && pipe(p) == 0 && pipe(q) == 0,
           "socketpair and two pipes");

    // The way Erlang's runtime hands a port program its pipes: one byte
    // with the read end of a pipe, then data through the received fd.
    char b = 0;
    int got[8], n, flags;
    report(send_fds(sv[0], 'r', &p[0], 1) == 1, "SCM_RIGHTS: sendmsg() of one fd");
    ssize_t r = recv_fds(sv[1], &b, 1, CMSG_SPACE(sizeof(int)), got, &n, &flags);
    report(r == 1 && b == 'r' && n == 1 && got[0] != p[0], "SCM_RIGHTS: recvmsg() gets a new fd");
    char buf[4] = {};
    report(n == 1 && write(p[1], "osv", 3) == 3 && read(got[0], buf, 3) == 3 &&
           !strcmp(buf, "osv"), "SCM_RIGHTS: the new fd reads the pipe");
    if (n == 1) {
        close(got[0]);
    }

    // A control buffer that is not cleared first: recvmsg() writes the whole
    // header.  A program built against glibc reads cmsg_len as a 64-bit
    // size_t, so read 8 bytes, as it does.
    report(send_fds(sv[0], 'h', &p[0], 1) == 1, "SCM_RIGHTS: sendmsg() of one more fd");
    alignas(struct cmsghdr) char dirty[CMSG_SPACE(sizeof(int))];
    memset(dirty, 0xff, sizeof(dirty));
    struct iovec hiov = { &b, 1 };
    struct msghdr hm;
    memset(&hm, 0, sizeof(hm));
    hm.msg_iov = &hiov;
    hm.msg_iovlen = 1;
    hm.msg_control = dirty;
    hm.msg_controllen = sizeof(dirty);
    r = recvmsg(sv[1], &hm, 0);
    uint64_t len64;
    memcpy(&len64, dirty, sizeof(len64));
    printf("cmsg_len read as 8 bytes: %#llx\n", (unsigned long long)len64);
    report(r == 1 && b == 'h' && len64 == CMSG_LEN(sizeof(int)),
           "SCM_RIGHTS: all 8 bytes of cmsg_len are written");
    struct cmsghdr* hh = CMSG_FIRSTHDR(&hm);
    if (r == 1 && hh && hh->cmsg_level == SOL_SOCKET && hh->cmsg_type == SCM_RIGHTS) {
        int fd;
        memcpy(&fd, CMSG_DATA(hh), sizeof(fd));
        close(fd);
    }

    // Several fds in one message, and the bytes around them: a read stops at
    // the byte the fds came with, so the files of two messages never mix.
    int three[3] = { p[0], q[0], q[1] };
    report(write(sv[0], "ab", 2) == 2, "two plain bytes");
    report(send_fds(sv[0], 'c', three, 3) == 1, "SCM_RIGHTS: sendmsg() of three fds");
    report(write(sv[0], "de", 2) == 2, "two more plain bytes");
    char in[8] = {};
    r = recv_fds(sv[1], in, sizeof(in), CMSG_SPACE(3 * sizeof(int)), got, &n, &flags);
    report(r == 3 && !memcmp(in, "abc", 3) && n == 3, "SCM_RIGHTS: three fds with their byte");
    for (int i = 0; i < n; i++) {
        close(got[i]);
    }
    r = recv_fds(sv[1], in, sizeof(in), CMSG_SPACE(3 * sizeof(int)), got, &n, &flags);
    report(r == 2 && !memcmp(in, "de", 2) && n == 0, "SCM_RIGHTS: then the plain bytes, no fds");

    // A control buffer with room for one fd of two: MSG_CTRUNC, one fd, and
    // the other file is not kept.
    int pr[2];
    report(pipe(pr) == 0, "a third pipe");
    int two[2] = { p[0], pr[0] };
    close(pr[0]);
    report(send_fds(sv[0], 't', two, 2) == -1 && errno == EBADF,
           "SCM_RIGHTS of a closed fd: EBADF");
    report(pipe(pr) == 0, "the third pipe again");
    two[1] = pr[0];
    report(send_fds(sv[0], 't', two, 2) == 1, "SCM_RIGHTS: sendmsg() of two fds");
    close(pr[0]);
    r = recv_fds(sv[1], &b, 1, CMSG_LEN(sizeof(int)), got, &n, &flags);
    report(r == 1 && n == 1 && (flags & MSG_CTRUNC), "SCM_RIGHTS: room for one: MSG_CTRUNC");
    if (n == 1) {
        close(got[0]);
    }
    report(!pipe_read_end_open(pr[1]) && errno == EPIPE,
           "SCM_RIGHTS: the fd that did not fit is released");
    close(pr[1]);

    // No control buffer at all: the files are dropped.
    report(pipe(pr) == 0, "a fourth pipe");
    report(send_fds(sv[0], 'n', &pr[0], 1) == 1, "SCM_RIGHTS: sendmsg() of one fd");
    close(pr[0]);
    r = recv_fds(sv[1], &b, 1, 0, got, &n, &flags);
    report(r == 1 && n == 0 && (flags & MSG_CTRUNC), "SCM_RIGHTS: no control buffer: MSG_CTRUNC");
    report(!pipe_read_end_open(pr[1]) && errno == EPIPE,
           "SCM_RIGHTS: the dropped fd is released");
    close(pr[1]);

    // A file passed and never received is released when the pair closes.
    report(pipe(pr) == 0, "a fifth pipe");
    report(send_fds(sv[0], 'u', &pr[0], 1) == 1, "SCM_RIGHTS: sendmsg() of an fd never read");
    close(pr[0]);
    report(pipe_read_end_open(pr[1]), "the read end lives while the fd is queued");
    close(sv[0]);
    close(sv[1]);
    report(!pipe_read_end_open(pr[1]) && errno == EPIPE,
           "closing the pair releases the unread fd");
    close(pr[1]);

    // The sending end of a pair passed over the pair itself, with a pipe's
    // read end, then everything closed unread: closing the receiving end
    // releases both.  (Passing the receiving end over its own pair is not
    // covered: its file is held by its own receive buffer, so it never
    // closes; Linux's garbage collector frees it.)
    report(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0 && pipe(pr) == 0,
           "a second socketpair and a pipe");
    int two_self[2] = { sv[0], pr[0] };
    report(send_fds(sv[0], 's', two_self, 2) == 1,
           "SCM_RIGHTS: pass the sending end over its own pair");
    close(pr[0]);
    close(sv[0]);
    close(sv[1]);
    report(!pipe_read_end_open(pr[1]) && errno == EPIPE,
           "closing the pair releases the sending end passed over it");
    close(pr[1]);

    // A message bigger than the socket buffer, with a file, sent while the
    // other end reads: every byte arrives, and the file comes once, with
    // the first bytes.
    static char big[20000];
    for (size_t i = 0; i < sizeof(big); i++) {
        big[i] = (char)(i * 7 + 1);
    }
    report(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0 && pipe(pr) == 0,
           "a socketpair and a pipe for a big message");
    ssize_t sent = -1;
    std::thread sender([&] { sent = send_buf_fds(sv[0], big, sizeof(big), &pr[0], 1); });
    static char bigin[sizeof(big)];
    size_t total = 0;
    int first_fds = -1, later_fds = 0;
    while (total < sizeof(big)) {
        r = recv_fds(sv[1], bigin + total, sizeof(big) - total, CMSG_SPACE(sizeof(int)),
                     got, &n, &flags);
        if (r <= 0) {
            break;
        }
        if (first_fds < 0) {
            first_fds = n;
        } else {
            later_fds += n;
        }
        for (int i = 0; i < n; i++) {
            close(got[i]);
        }
        total += r;
    }
    sender.join();
    report(sent == (ssize_t)sizeof(big), "SCM_RIGHTS with 20000 bytes: sendmsg() sends them all");
    report(total == sizeof(big) && !memcmp(big, bigin, sizeof(big)),
           "SCM_RIGHTS with 20000 bytes: every byte arrives in order");
    report(first_fds == 1 && later_fds == 0,
           "SCM_RIGHTS with 20000 bytes: the fd comes once, with the first bytes");
    close(pr[0]);
    close(pr[1]);
    close(sv[0]);
    close(sv[1]);

    // A control message other than SCM_RIGHTS on a socketpair.
    report(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0, "a third socketpair");
    alignas(struct cmsghdr) char cb[CMSG_SPACE(sizeof(int))] = {};
    struct iovec iov = { &b, 1 };
    struct msghdr m;
    memset(&m, 0, sizeof(m));
    m.msg_iov = &iov;
    m.msg_iovlen = 1;
    m.msg_control = cb;
    m.msg_controllen = sizeof(cb);
    struct cmsghdr* h = CMSG_FIRSTHDR(&m);
    h->cmsg_level = SOL_SOCKET;
    h->cmsg_type = SCM_RIGHTS;
    h->cmsg_len = sizeof(cb) + 1;
    report(sendmsg(sv[0], &m, 0) == -1 && errno == EINVAL,
           "socketpair: cmsg_len past the buffer: EINVAL");
    close(sv[0]);
    close(sv[1]);
    close(p[0]);
    close(p[1]);
    close(q[0]);
    close(q[1]);
}

int main()
{
    test_udp();
    test_too_many_iovecs();
    test_socketpair();
    test_rights();
    printf("SUMMARY: %d tests, %d failures\n", tests, fails);
    return fails == 0 ? 0 : 1;
}
