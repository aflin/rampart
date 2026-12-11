/* sys/select.h -- Windows stand-in; see rp_compat.h.  MIT license.
   Winsock's select() works on sockets only (that includes compat pipes). */
#ifndef RPC_SYS_SELECT_H
#define RPC_SYS_SELECT_H
#include <sys/socket.h>
#endif
