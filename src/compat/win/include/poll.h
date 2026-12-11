/* poll.h -- Windows stand-in; see rp_compat.h.  MIT license.
   struct pollfd and the POLL* flags come from winsock2.h.  rpc_poll()
   accepts sockets (via WSAPoll) and also CRT fds: regular files are always
   ready, pipes are checked with PeekNamedPipe and consoles for pending key
   presses. */
#ifndef RPC_POLL_H
#define RPC_POLL_H
#include "rp_compat.h"
#include "rpc_winsock.h"

typedef unsigned long nfds_t;

#ifdef __cplusplus
extern "C" {
#endif
int rpc_poll(struct pollfd *fds, nfds_t n, int timeout_ms);
#ifdef __cplusplus
}
#endif

#define poll rpc_poll
#endif
