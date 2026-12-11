/*
 * Copyright (C) 2026 Greg Burd
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

// Neighbor discovery under concurrent change.
//
// nd6_timer() runs once a second on the callout thread and removes expired
// default routers, prefixes and addresses.  At the same time Router
// Advertisements add, update and withdraw the same entries on the network
// receive path, address configuration adds and removes addresses and their
// prefixes, and the neighbor cache timer frees unreachable neighbors.  This
// test keeps all of them busy at once on eth0:
//
// - Six routers.  The test adds six link-local addresses, fe80::a:1 to
//   fe80::a:6, and sends Router Advertisements from each to ff02::1 with
//   multicast loopback on, so each one comes back through nd6_ra_input() as
//   if that router had sent it.  Every two seconds the routers change roles:
//   a third of them go silent, so the timer expires them, and the rest
//   advertise lifetimes of 1 s or 2 s, now and then 0, which withdraws the
//   router in nd6_ra_input().  The default route keeps moving between them.
// - Changing prefixes.  Each advertisement carries the current eight
//   prefixes of 2001:db8:6:<n>::/64 with the on-link and autonomous flags,
//   an 8 s valid lifetime and a 4 s preferred lifetime.  The set moves on
//   every two seconds, so SLAAC keeps forming addresses on new prefixes while
//   the timer expires the old ones.
// - Address configuration.  Another thread adds and removes the static
//   addresses 2001:db8:7::<n>/64, whose prefixes go on and off the list.
// - Neighbors that never answer.  Another thread sends UDP to absent hosts
//   on the test prefixes, so neighbor cache entries are created and then
//   freed after their solicitations go unanswered.
//
// A SLAAC address is usable once bind() to it succeeds, that is, once
// duplicate address detection has finished.  The test fails if no more than
// one address was ever usable at once (then it did not exercise concurrent
// expiry), if any thread fails, or if, once the advertisements stop, any
// address from a test prefix outlives its lifetime.  A kernel that corrupts
// the lists typically crashes instead, which the harness reports: without
// the locking, the Router Advertisement path follows a prefix the timer has
// just freed.
//
// It needs a kernel built with IPv6 and an eth0 (scripts/test.py gives the
// guest one); built without IPv6 it prints SKIP.  The first argument is the
// duration in seconds (default 40).

#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/icmp6.h>
#include <arpa/inet.h>
#include <net/if.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <time.h>
#include <atomic>
#include <string>
#include <thread>
#include <vector>
#include <bsd/porting/netport.h>
#include <bsd/porting/networking.hh>

#ifndef INET6

int main()
{
    printf("SKIP: the kernel is built without IPv6\n");
    return 0;
}

#else

static const int nrouters = 6;
static const int nprefixes = 256;
static const int prefixes_per_epoch = 8;     // at most nd6_maxndopt (10) options
static const int epoch_seconds = 2;
static const unsigned valid_lifetime = 8;
static const unsigned preferred_lifetime = 4;

static std::atomic<bool> stop(false);
static std::atomic<int> failures(0);
static unsigned ifindex;
static unsigned char mac[6];

static void fail(const char *what)
{
    printf("FAIL: %s: %s\n", what, strerror(errno));
    failures++;
}

static double now()
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void set_test_prefix(struct in6_addr *a, int n)
{
    memset(a, 0, sizeof(*a));
    a->s6_addr[0] = 0x20;
    a->s6_addr[1] = 0x01;
    a->s6_addr[2] = 0x0d;
    a->s6_addr[3] = 0xb8;
    a->s6_addr[5] = 0x06;
    a->s6_addr[6] = (n >> 8) & 0xff;
    a->s6_addr[7] = n & 0xff;
}

// The SLAAC address of prefix n: the prefix and eth0's EUI-64 identifier.
static void set_slaac_address(struct in6_addr *a, int n)
{
    set_test_prefix(a, n);
    a->s6_addr[8] = mac[0] ^ 0x02;
    a->s6_addr[9] = mac[1];
    a->s6_addr[10] = mac[2];
    a->s6_addr[11] = 0xff;
    a->s6_addr[12] = 0xfe;
    a->s6_addr[13] = mac[3];
    a->s6_addr[14] = mac[4];
    a->s6_addr[15] = mac[5];
}

static std::string router_address(int r)
{
    return "fe80::a:" + std::to_string(r + 1);
}

// What router r does in an epoch: stay silent, so that its entry expires,
// or advertise a lifetime of 1 s or 2 s.
enum role { silent, short_lived, long_lived };

static role router_role(int r, int epoch)
{
    return role((r + epoch) % 3);
}

// Build advertisement number seq of router r into buf and return its
// length.  It carries the epoch's prefixes; one advertisement in 64 of a
// short-lived router withdraws it.
static size_t build_ra(unsigned char *buf, int r, unsigned seq, int epoch)
{
    struct nd_router_advert *ra = (struct nd_router_advert *)buf;
    memset(ra, 0, sizeof(*ra));
    ra->nd_ra_type = ND_ROUTER_ADVERT;
    ra->nd_ra_curhoplimit = 64;
    uint16_t lifetime = router_role(r, epoch) == long_lived ? 2 : 1;
    if (router_role(r, epoch) == short_lived && seq % 64 == 0) {
        lifetime = 0;
    }
    ra->nd_ra_router_lifetime = htons(lifetime);
    size_t len = sizeof(*ra);
    for (int i = 0; i < prefixes_per_epoch; i++) {
        struct nd_opt_prefix_info *pi = (struct nd_opt_prefix_info *)(buf + len);
        memset(pi, 0, sizeof(*pi));
        pi->nd_opt_pi_type = ND_OPT_PREFIX_INFORMATION;
        pi->nd_opt_pi_len = 4;
        pi->nd_opt_pi_prefix_len = 64;
        pi->nd_opt_pi_flags_reserved = ND_OPT_PI_FLAG_ONLINK | ND_OPT_PI_FLAG_AUTO;
        pi->nd_opt_pi_valid_time = htonl(valid_lifetime);
        pi->nd_opt_pi_preferred_time = htonl(preferred_lifetime);
        set_test_prefix(&pi->nd_opt_pi_prefix,
                        (epoch * prefixes_per_epoch + i) % nprefixes);
        len += sizeof(*pi);
    }
    return len;
}

// A raw ICMPv6 socket that sends from router r's link-local address.
static int router_socket(int r)
{
    int s = socket(AF_INET6, SOCK_RAW, IPPROTO_ICMPV6);
    if (s < 0) {
        fail("socket(SOCK_RAW)");
        return -1;
    }
    struct sockaddr_in6 a;
    memset(&a, 0, sizeof(a));
    a.sin6_family = AF_INET6;
    a.sin6_scope_id = ifindex;
    inet_pton(AF_INET6, router_address(r).c_str(), &a.sin6_addr);
    // The address is tentative until duplicate address detection is done.
    int rc = -1;
    for (int i = 0; i < 50 && rc != 0; i++) {
        rc = bind(s, (struct sockaddr *)&a, sizeof(a));
        if (rc != 0) {
            usleep(100 * 1000);
        }
    }
    if (rc != 0) {
        fail("bind(router address)");
        close(s);
        return -1;
    }
    // An advertisement must arrive with hop limit 255.
    int hops = 255;
    int loop = 1;
    if (setsockopt(s, IPPROTO_IPV6, IPV6_MULTICAST_IF, &ifindex, sizeof(ifindex)) != 0 ||
        setsockopt(s, IPPROTO_IPV6, IPV6_MULTICAST_HOPS, &hops, sizeof(hops)) != 0 ||
        setsockopt(s, IPPROTO_IPV6, IPV6_MULTICAST_LOOP, &loop, sizeof(loop)) != 0) {
        fail("setsockopt(IPV6_MULTICAST_*)");
        close(s);
        return -1;
    }
    return s;
}

// Send advertisements from routers first, first + 2, ... in turn until
// stop is set.  Counts what it sent in *sent.
static void send_ras(const std::vector<int> &socks, int first, double start,
                     std::atomic<unsigned> *sent)
{
    unsigned char buf[sizeof(struct nd_router_advert) +
                      prefixes_per_epoch * sizeof(struct nd_opt_prefix_info)];
    struct sockaddr_in6 dst;
    memset(&dst, 0, sizeof(dst));
    dst.sin6_family = AF_INET6;
    dst.sin6_scope_id = ifindex;
    inet_pton(AF_INET6, "ff02::1", &dst.sin6_addr);
    for (unsigned seq = 0; !stop; seq++) {
        int epoch = (int)((now() - start) / epoch_seconds);
        for (int r = first; r < nrouters; r += 2) {
            if (router_role(r, epoch) == silent) {
                continue;
            }
            size_t len = build_ra(buf, r, seq, epoch);
            if (sendto(socks[r], buf, len, 0, (struct sockaddr *)&dst,
                       sizeof(dst)) != (ssize_t)len) {
                fail("sendto(router advertisement)");
                return;
            }
            (*sent)++;
        }
        usleep(500);
    }
}

// Add and remove static addresses, whose prefixes come and go with them.
static void churn_addresses()
{
    for (unsigned i = 0; !stop; i++) {
        std::string a = "2001:db8:7::" + std::to_string(i % 8 + 1);
        if (osv::if_add_addr("eth0", a, "64") != 0) {
            fail("if_add_addr(2001:db8:7::/64)");
            return;
        }
        usleep(20 * 1000);
        if (osv::if_del_addr("eth0", a, "64") != 0) {
            fail("if_del_addr(2001:db8:7::/64)");
            return;
        }
    }
}

// Send to hosts that do not exist on the test prefixes: each destination
// gets a neighbor cache entry that is freed when its solicitations go
// unanswered.
static void probe_absent_neighbors(double start)
{
    int s = socket(AF_INET6, SOCK_DGRAM, 0);
    if (s < 0) {
        fail("socket(SOCK_DGRAM)");
        return;
    }
    for (unsigned i = 0; !stop; i++) {
        int epoch = (int)((now() - start) / epoch_seconds);
        struct sockaddr_in6 a;
        memset(&a, 0, sizeof(a));
        a.sin6_family = AF_INET6;
        a.sin6_port = htons(9);
        int n = epoch * prefixes_per_epoch + i % prefixes_per_epoch;
        set_test_prefix(&a.sin6_addr, n % nprefixes);
        a.sin6_addr.s6_addr[15] = 1 + i % 200;
        // No route or no address yet is expected while the lists change.
        sendto(s, "x", 1, 0, (struct sockaddr *)&a, sizeof(a));
        usleep(5 * 1000);
    }
    close(s);
}

// The number of SLAAC addresses from the test prefixes usable now.
static int count_slaac_addresses()
{
    int n = 0;
    for (int i = 0; i < nprefixes; i++) {
        struct sockaddr_in6 a;
        memset(&a, 0, sizeof(a));
        a.sin6_family = AF_INET6;
        set_slaac_address(&a.sin6_addr, i);
        int s = socket(AF_INET6, SOCK_DGRAM, 0);
        if (s < 0) {
            fail("socket(SOCK_DGRAM)");
            return -1;
        }
        if (bind(s, (struct sockaddr *)&a, sizeof(a)) == 0) {
            n++;
        }
        close(s);
    }
    return n;
}

int main(int argc, char **argv)
{
    int seconds = argc > 1 ? atoi(argv[1]) : 40;
    printf("Running the neighbor discovery race test for %d s\n", seconds);

    ifindex = if_nametoindex("eth0");
    if (ifindex == 0) {
        printf("SKIP: no eth0\n");
        return 0;
    }
    int s = socket(AF_INET6, SOCK_DGRAM, 0);
    if (s < 0) {
        printf("FAIL: socket(AF_INET6): %s\n", strerror(errno));
        return 1;
    }
    struct ifreq ifr;
    memset(&ifr, 0, sizeof(ifr));
    strncpy(ifr.ifr_name, "eth0", IFNAMSIZ - 1);
    if (ioctl(s, SIOCGIFHWADDR, &ifr) != 0) {
        printf("FAIL: SIOCGIFHWADDR: %s\n", strerror(errno));
        return 1;
    }
    memcpy(mac, ifr.ifr_hwaddr.sa_data, sizeof(mac));
    close(s);

    for (int r = 0; r < nrouters; r++) {
        if (osv::if_add_addr("eth0", router_address(r), "64") != 0) {
            printf("FAIL: if_add_addr(%s)\n", router_address(r).c_str());
            return 1;
        }
    }
    std::vector<int> socks;
    for (int r = 0; r < nrouters; r++) {
        socks.push_back(router_socket(r));
        if (socks.back() < 0) {
            return 1;
        }
    }

    // Run everything at once; count the SLAAC addresses once a second.
    std::atomic<unsigned> sent(0);
    double start = now();
    std::thread ra0(send_ras, std::cref(socks), 0, start, &sent);
    std::thread ra1(send_ras, std::cref(socks), 1, start, &sent);
    std::thread churn(churn_addresses);
    std::thread neighbors(probe_absent_neighbors, start);
    int most = 0;
    std::string counts;
    while (now() - start < seconds && failures == 0) {
        usleep(500 * 1000);
        int n = count_slaac_addresses();
        counts += " " + std::to_string(n);
        if (n > most) {
            most = n;
        }
    }
    printf("  usable SLAAC addresses, twice a second:%s\n", counts.c_str());
    stop = true;
    ra0.join();
    ra1.join();
    churn.join();
    neighbors.join();
    printf("  sent %u Router Advertisements from %d routers, up to %d SLAAC "
           "addresses at once\n", sent.load(), nrouters, most);

    // Withdraw every router, then let the timer expire every test address.
    unsigned char buf[sizeof(struct nd_router_advert)];
    struct nd_router_advert *ra = (struct nd_router_advert *)buf;
    memset(ra, 0, sizeof(*ra));
    ra->nd_ra_type = ND_ROUTER_ADVERT;
    ra->nd_ra_curhoplimit = 64;
    struct sockaddr_in6 dst;
    memset(&dst, 0, sizeof(dst));
    dst.sin6_family = AF_INET6;
    dst.sin6_scope_id = ifindex;
    inet_pton(AF_INET6, "ff02::1", &dst.sin6_addr);
    for (int r = 0; r < nrouters; r++) {
        sendto(socks[r], buf, sizeof(buf), 0, (struct sockaddr *)&dst, sizeof(dst));
        close(socks[r]);
    }
    int left = -1;
    for (unsigned i = 0; i < valid_lifetime + 7; i++) {
        sleep(1);
        left = count_slaac_addresses();
        if (left == 0) {
            break;
        }
    }
    for (int r = 0; r < nrouters; r++) {
        osv::if_del_addr("eth0", router_address(r), "64");
    }

    if (failures != 0) {
        return 1;
    }
    if (most <= 1) {
        printf("FAIL: at most %d SLAAC address existed at once\n", most);
        return 1;
    }
    if (left != 0) {
        printf("FAIL: %d addresses from the test prefixes did not expire\n", left);
        return 1;
    }
    printf("nd6 race test PASSED\n");
    return 0;
}

#endif
