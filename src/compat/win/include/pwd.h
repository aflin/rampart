/* pwd.h -- Windows stand-in; see rp_compat.h.  MIT license.
   There is one user: the account running the process (uid 1000).  Its
   pw_dir is %USERPROFILE% with '/' separators.  Looking up any other name
   or uid fails, as a missing user would. */
#ifndef RPC_PWD_H
#define RPC_PWD_H
#include "rp_compat.h"

struct passwd {
    char *pw_name;
    char *pw_passwd;
    uid_t pw_uid;
    gid_t pw_gid;
    char *pw_gecos;
    char *pw_dir;
    char *pw_shell;
};

#ifdef __cplusplus
extern "C" {
#endif
struct passwd *rpc_getpwuid(uid_t uid);
struct passwd *rpc_getpwnam(const char *name);
int rpc_getpwuid_r(uid_t uid, struct passwd *pw, char *buf, size_t len, struct passwd **res);
int rpc_getpwnam_r(const char *name, struct passwd *pw, char *buf, size_t len, struct passwd **res);
#ifdef __cplusplus
}
#endif

#define getpwuid   rpc_getpwuid
#define getpwnam   rpc_getpwnam
#define getpwuid_r rpc_getpwuid_r
#define getpwnam_r rpc_getpwnam_r
#endif
