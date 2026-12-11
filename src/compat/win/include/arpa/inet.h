/* arpa/inet.h -- Windows stand-in; see rp_compat.h.  MIT license.
   inet_pton/inet_ntop/htons/... come from ws2tcpip.h. */
#ifndef RPC_ARPA_INET_H
#define RPC_ARPA_INET_H
#include <sys/socket.h>
#include <string.h>

/* inet_aton(): Winsock's inet_addr() parses the same forms (a, a.b, a.b.c,
   octal and hex parts) but reports failure as INADDR_NONE, which is also
   the valid address 255.255.255.255 */
static inline int rpc_inet_aton(const char *cp, struct in_addr *inp)
{
    unsigned long a;

    if (!cp)
        return 0;
    a = inet_addr(cp);
    if (a == INADDR_NONE && strcmp(cp, "255.255.255.255") != 0)
        return 0;
    if (inp)
        inp->s_addr = a;
    return 1;
}
#define inet_aton rpc_inet_aton
#endif
