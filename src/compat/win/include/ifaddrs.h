/* rampart Windows compat: <ifaddrs.h>, from GetAdaptersAddresses (compat.c).
   One entry per unicast address of every adapter that is up; ifa_name is
   the adapter's friendly name ("Ethernet", "Wi-Fi", "Loopback Pseudo-
   Interface 1") in UTF-8. */
#ifndef RPC_IFADDRS_H
#define RPC_IFADDRS_H

#include "rp_compat.h"

struct ifaddrs {
    struct ifaddrs  *ifa_next;
    char            *ifa_name;
    unsigned int     ifa_flags;     /* IFF_* from <net/if.h> */
    struct sockaddr *ifa_addr;
    struct sockaddr *ifa_netmask;
    union {
        struct sockaddr *ifu_broadaddr;
        struct sockaddr *ifu_dstaddr;
    } ifa_ifu;
    void            *ifa_data;
};
#define ifa_broadaddr ifa_ifu.ifu_broadaddr
#define ifa_dstaddr   ifa_ifu.ifu_dstaddr

int  rpc_getifaddrs(struct ifaddrs **ifap);
void rpc_freeifaddrs(struct ifaddrs *ifa);
#define getifaddrs  rpc_getifaddrs
#define freeifaddrs rpc_freeifaddrs

#endif
