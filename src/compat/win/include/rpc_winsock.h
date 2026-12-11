/* rpc_winsock.h -- include Winsock without the compat macros renaming
   its declarations (it declares gethostname with an int length).
   MIT license; see rp_compat.h. */
#ifndef RPC_WINSOCK_H
#define RPC_WINSOCK_H
#include "rp_compat.h"
#pragma push_macro("gethostname")
#undef gethostname
#include <winsock2.h>
#include <ws2tcpip.h>
#include <afunix.h>
#pragma pop_macro("gethostname")
#endif
