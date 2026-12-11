/* dirent.h -- Windows stand-in; see rp_compat.h.  MIT license.
   Replaces mingw's dirent.h, which has no d_type.  Names are UTF-8.
   Symbolic links and junctions are DT_LNK, matching lstat(). */
#ifndef RPC_DIRENT_H
#define RPC_DIRENT_H
#include "rp_compat.h"

#define DT_UNKNOWN 0
#define DT_FIFO    1
#define DT_CHR     2
#define DT_DIR     4
#define DT_BLK     6
#define DT_REG     8
#define DT_LNK     10
#define DT_SOCK    12

struct dirent {
    unsigned long long d_ino;
    long long          d_off;
    unsigned short     d_reclen;
    unsigned char      d_type;
    char               d_name[NAME_MAX * 3 + 1];   /* UTF-8 of a 255-unit name */
};

typedef struct rpc_dir DIR;

#ifdef __cplusplus
extern "C" {
#endif
DIR           *rpc_opendir(const char *path);
struct dirent *rpc_readdir(DIR *d);
int            rpc_readdir_r(DIR *d, struct dirent *entry, struct dirent **result);
int            rpc_closedir(DIR *d);
void           rpc_rewinddir(DIR *d);
int            rpc_dirfd(DIR *d);
DIR           *rpc_fdopendir(int fd);
int            rpc_scandir(const char *path, struct dirent ***list,
                           int (*filter)(const struct dirent *),
                           int (*compar)(const struct dirent **, const struct dirent **));
int            rpc_alphasort(const struct dirent **a, const struct dirent **b);
#ifdef __cplusplus
}
#endif

#define opendir   rpc_opendir
#define readdir   rpc_readdir
#define readdir_r rpc_readdir_r
#define closedir  rpc_closedir
#define rewinddir rpc_rewinddir
#define dirfd     rpc_dirfd
#define fdopendir rpc_fdopendir
#define scandir   rpc_scandir
#define alphasort rpc_alphasort
#endif
