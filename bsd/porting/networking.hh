/*
 * Copyright (C) 2013 Cloudius Systems, Ltd.
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

#ifndef __NETWORKING_H__
#define __NETWORKING_H__

#include <osv/types.h>
#include <sys/cdefs.h>
#include <string>
#include <functional>

namespace osv {
    void for_each_if(std::function<void (std::string)> func);
    /* Interface Functions */
    int if_set_mtu(std::string if_name, u16 mtu);
    int start_if(std::string if_name, std::string ip_addr,
        std::string mask_addr);
    int stop_if(std::string if_name, std::string ip_addr);
    int ifup(std::string if_name);
    std::string if_ip(std::string if_name);

    int if_add_addr(std::string if_name, std::string ip_addr, std::string netmask);
    int if_del_addr(std::string if_name, std::string ip_addr, std::string netmask);

#ifdef INET6
    int set_ipv6_accept_rtadv(bool enable);
    bool get_ipv6_accept_rtadv(void);
    // Solicit and wait (up to timeout_ms) for a SLAAC-assigned global IPv6
    // address on if_name, or for a Router Advertisement that asks for DHCPv6.
    // Returns 0 if either happened, ETIMEDOUT if neither did.
    int if_ipv6_autoconf(std::string if_name, int timeout_ms);
    // True if the last RA on if_name had the Managed (M) flag: use DHCPv6.
    bool if_ipv6_wants_dhcp(std::string if_name);
#endif
}

#endif /* __NETWORKING_H__ */
