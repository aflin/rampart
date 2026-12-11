/* grp.h -- Windows stand-in; see rp_compat.h.  MIT license.
   One group, "users" (gid 1000), containing the current user. */
#ifndef RPC_GRP_H
#define RPC_GRP_H
#include "rp_compat.h"

struct group {
    char  *gr_name;
    char  *gr_passwd;
    gid_t  gr_gid;
    char **gr_mem;
};

#ifdef __cplusplus
extern "C" {
#endif
struct group *rpc_getgrgid(gid_t gid);
struct group *rpc_getgrnam(const char *name);
#ifdef __cplusplus
}
#endif

#define getgrgid rpc_getgrgid
#define getgrnam rpc_getgrnam
#endif
