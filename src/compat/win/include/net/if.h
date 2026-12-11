/* rampart Windows compat: <net/if.h>.  if_nametoindex() and friends come
   from iphlpapi (netioapi.h, through rp_compat.h's winsock includes). */
#ifndef RPC_NET_IF_H
#define RPC_NET_IF_H

#include "rp_compat.h"
#include <netioapi.h>

/* ws2ipdef.h already has IFF_UP, IFF_BROADCAST, IFF_LOOPBACK,
   IFF_POINTTOPOINT and IFF_MULTICAST (with Winsock's values) */
#ifndef IFF_UP
#define IFF_UP          0x1
#endif
#ifndef IFF_BROADCAST
#define IFF_BROADCAST   0x2
#endif
#ifndef IFF_LOOPBACK
#define IFF_LOOPBACK    0x4
#endif
#ifndef IFF_POINTOPOINT
#define IFF_POINTOPOINT 0x8
#endif
#ifndef IFF_MULTICAST
#define IFF_MULTICAST   0x10
#endif
#ifndef IFF_RUNNING
#define IFF_RUNNING     0x40
#endif

#ifndef IF_NAMESIZE
#define IF_NAMESIZE 16
#endif
#ifndef IFNAMSIZ
#define IFNAMSIZ IF_NAMESIZE
#endif

#endif
