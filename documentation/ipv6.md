# IPv6

OSv's IPv6 support is the FreeBSD 9.0 netinet6 stack, adapted for OSv.  It
provides AF_INET6 sockets (TCP, UDP, and raw ICMPv6), the Linux IPV6_* socket
options, IPv6 addresses and routes in the OSv API, and neighbor and router
discovery.

## Enabling IPv6

IPv6 is off by default.  It is the kconfig option `networking_ipv6`
(`CONF_networking_ipv6`, which defines the FreeBSD `INET6` macro in
bsd/porting/netport.h), and its default comes from `conf_networking_ipv6` in
conf/base.mk.  Set it on the `scripts/build` command line, which records it
in the build directory's .config:

    ./scripts/build conf_networking_ipv6=1 image=...

or set `conf_networking_ipv6=1` in conf/base.mk, or give the build a kernel
configuration file with the option set:

    cp build/release/.config /tmp/ipv6.config
    sed -i 's/^# CONF_networking_ipv6 is not set$/CONF_networking_ipv6=y/' /tmp/ipv6.config
    ./scripts/build conf_dot_file=/tmp/ipv6.config image=...

`make menuconfig` (Networking Stack, "Include the IPv6 stack") does the same
interactively.  Changing the option in an existing build directory rebuilds
what depends on it.

With the option off, no IPv6 code is compiled in and `socket(AF_INET6, ...)`
fails with EAFNOSUPPORT.

It stays off by default because part of neighbor discovery still runs
without a lock: the Duplicate Address Detection queue, and the address
flags word it shares with the state under nd6_mtx (see "Locking" below).

## Static configuration

The --ip, --defaultgw, and --nameserver loader options accept IPv6 addresses,
and each may be given more than once (one default route per address family):

    ./scripts/run.py --execute "--ip=eth0,2001:1:1::501,64 \
        --defaultgw=2001:1:1::1 /tools/iperf -s -V -B ::"

## Automatic configuration

Without a static --ip, the loader enables router discovery on every
interface, and the kernel sends its own Router Solicitations (FreeBSD leaves
that to the rtsold daemon, which OSv does not have).  When a Router
Advertisement carries a prefix with the Autonomous flag, the stack forms an
address from it (SLAAC).  When it carries the Managed flag, the loader starts
the DHCPv6 client (`networking_dhcp6`, on by default when IPv6 is on) as soon
as that advertisement has been processed.

This happens in the background, as on Linux and FreeBSD: boot does not wait
for it, and the address appears when the advertisement arrives.  Boot waits
only when IPv6 is the way to get an address: for up to 3 seconds when no
interface has an IPv4 address (for example, without the DHCPv4 client), and
for up to 10 seconds with the --ipv6 loader option.  --ipv6 is for IPv6-only
networks: DHCPv4 then runs in the background instead of blocking boot.

The DHCPv6 client is a minimal RFC 8415 stateful client: SOLICIT,
ADVERTISE, REQUEST, and REPLY, plus Rapid Commit, with a DUID-LLT client
identifier, one IA_NA, and the DNS servers option.  It has these limits:

- It does not renew its lease (no RENEW or REBIND at T1 and T2), and the
  address is installed without a lifetime, so a guest that runs longer than
  the lease keeps an address the server may give to another host.
- It installs the IA_NA address with a /64 prefix length, because DHCPv6
  does not carry one; the on-link prefix normally comes from the Router
  Advertisement.
- It has no INFORMATION-REQUEST (stateless DHCPv6), so on a network that
  sets only the Other-configuration flag it does not learn DNS servers.

## Locking

FreeBSD 9.0 serializes neighbor discovery with the Giant lock and splnet(),
and in OSv splnet() does nothing.  OSv puts the default router list, the
prefix list and the state hanging off them under one mutex, nd6_mtx
(bsd/sys/netinet6/nd6.h), which the timer, Router Advertisement processing,
address configuration, interface detach, and the ioctl and sysctl readers
take.  nd6.h gives the lock order.  The Duplicate Address Detection queue in
nd6_nbr.cc is not under it, and is still unlocked.  So is the address flags
word, ia6_flags: DAD in nd6_nbr.cc, in6_update_ifa() and the
SIOCSIFINFO_FLAGS ioctl modify it without nd6_mtx, so an update under
nd6_mtx (IN6_IFF_DETACHED, IN6_IFF_DEPRECATED) can lose a concurrent DAD
update of the same word, or be lost to one.

## Known limitations

1. IPv6 link-layer cache entries can expire and cause extra neighbor
   solicitations.  TCP keeps its entries alive with ND6_HINT(); UDP and raw
   IPv6 do not.

cloud-init does not configure IPv6.
