/* sys/statvfs.h -- Windows stand-in; see rp_compat.h.  MIT license.
   Sizes come from GetDiskFreeSpaceEx for the volume holding `path'. */
#ifndef RPC_SYS_STATVFS_H
#define RPC_SYS_STATVFS_H
#include "rp_compat.h"

typedef unsigned long long fsblkcnt_t;
typedef unsigned long long fsfilcnt_t;

struct statvfs {
    unsigned long f_bsize;
    unsigned long f_frsize;
    fsblkcnt_t    f_blocks;
    fsblkcnt_t    f_bfree;
    fsblkcnt_t    f_bavail;
    fsfilcnt_t    f_files;
    fsfilcnt_t    f_ffree;
    fsfilcnt_t    f_favail;
    unsigned long f_fsid;
    unsigned long f_flag;
    unsigned long f_namemax;
};

#define ST_RDONLY 1
#define ST_NOSUID 2

#ifdef __cplusplus
extern "C" {
#endif
int rpc_statvfs(const char *path, struct statvfs *s);
#ifdef __cplusplus
}
#endif

#define statvfs(p, s) rpc_statvfs(p, s)
#endif
