/* sys/utsname.h -- Windows stand-in; see rp_compat.h.  MIT license.
   sysname "Windows", release "10.0.<build>", machine "x86_64"/"aarch64". */
#ifndef RPC_SYS_UTSNAME_H
#define RPC_SYS_UTSNAME_H
#include "rp_compat.h"

struct utsname {
    char sysname[65];
    char nodename[257];
    char release[65];
    char version[65];
    char machine[65];
};

#ifdef __cplusplus
extern "C" {
#endif
int rpc_uname(struct utsname *u);
#ifdef __cplusplus
}
#endif

#define uname rpc_uname
#endif
