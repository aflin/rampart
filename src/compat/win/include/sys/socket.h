/* sys/socket.h -- Windows stand-in; see rp_compat.h.  MIT license.
   Winsock provides the BSD socket API.  Differences that matter:
     - sockets are not CRT fds; use read()/write()/close() from rp_compat.h
       (they handle both) rather than _read/_write/_close.
     - there is no SIGPIPE: send() to a closed peer fails with EPIPE, so
       MSG_NOSIGNAL is accepted and ignored.
     - errors arrive in WSAGetLastError(); the compat wrappers copy them to
       errno, the raw Winsock calls do not. */
#ifndef RPC_SYS_SOCKET_H
#define RPC_SYS_SOCKET_H
#include "rp_compat.h"
#include "rpc_winsock.h"

typedef unsigned short sa_family_t;
typedef uint32_t in_addr_t;
typedef uint16_t in_port_t;

#ifndef SHUT_RD
#define SHUT_RD   SD_RECEIVE
#define SHUT_WR   SD_SEND
#define SHUT_RDWR SD_BOTH
#endif
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif
#ifndef MSG_DONTWAIT
#define MSG_DONTWAIT 0
#endif
#ifndef SOCK_CLOEXEC
#define SOCK_CLOEXEC  0x80000
#endif
#ifndef SOCK_NONBLOCK
#define SOCK_NONBLOCK 0x800
#endif
#ifndef SO_REUSEPORT
#define SO_REUSEPORT SO_REUSEADDR
#endif

#ifdef __cplusplus
extern "C" {
#endif
/* AF_UNIX/AF_INET stream pairs, built on a loopback TCP connection. */
int rpc_socketpair(int domain, int type, int protocol, int sv[2]);
/* socket() that takes SOCK_CLOEXEC and SOCK_NONBLOCK in `type', as Linux
   does, and sets errno on failure */
SOCKET rpc_socket(int domain, int type, int protocol);
#ifdef __cplusplus
}
#endif

#define socketpair rpc_socketpair
#define socket(d, t, p) rpc_socket(d, t, p)
#endif
