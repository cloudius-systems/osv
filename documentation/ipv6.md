# IPv6

OSv's IPv6 support is the FreeBSD 9.0 netinet6 stack, adapted for OSv.  It
provides AF_INET6 sockets (TCP, UDP, and raw ICMPv6), the Linux IPV6_* socket
options, IPv6 addresses and routes in the OSv API, and neighbor and router
discovery.

## Enabling IPv6

IPv6 is off by default.  It is the kconfig option `networking_ipv6`
(`CONF_networking_ipv6`, which defines the FreeBSD `INET6` macro in
bsd/porting/netport.h), and its default comes from `conf_networking_ipv6` in
conf/base.mk.  Either set `conf_networking_ipv6=1` there, or give the build a
kernel configuration file with the option set:

    cp build/release/.config /tmp/ipv6.config
    sed -i 's/^# CONF_networking_ipv6 is not set$/CONF_networking_ipv6=y/' /tmp/ipv6.config
    ./scripts/build conf_dot_file=/tmp/ipv6.config image=...

`make menuconfig` (Networking Stack, "Include the IPv6 stack") does the same
interactively.  Changing the option in an existing build directory rebuilds
what depends on it.  Do not set conf_networking_ipv6 on the `scripts/build`
command line: kconfig ignores it there (it reads defaults only from
conf/base.mk), while the Makefile does not, so the kernel fails to link.

With the option off, no IPv6 code is compiled in and `socket(AF_INET6, ...)`
fails with EAFNOSUPPORT.

## Static configuration

The --ip, --defaultgw, and --nameserver loader options accept IPv6 addresses,
and each may be given more than once (one default route per address family):

    ./scripts/run.py --execute "--ip=eth0,2001:1:1::501,64 \
        --defaultgw=2001:1:1::1 /tools/iperf -s -V -B ::"

## Known limitations

1. The neighbor discovery (NDP) code is not thread safe.  FreeBSD 9.0
   serializes it with the Giant lock and splnet(), and in OSv splnet() does
   nothing.  The nd6_timer() callout walks the default router list, the
   prefix list, and the interface address list while Router Advertisement
   processing on the network thread adds and removes entries in the same
   lists.  This is the reason IPv6 is off by default.  FreeBSD 11 fixed it,
   but a back port reaches well beyond netinet6.

2. IPv6 link-layer cache entries can expire and cause extra neighbor
   solicitations.  TCP keeps its entries alive with ND6_HINT(); UDP and raw
   IPv6 do not.

cloud-init does not configure IPv6.
