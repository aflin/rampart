/* sys/ipc.h -- Windows stand-in; see rp_compat.h.  MIT license.
   System V IPC is not available; the header exists so that includes
   compile.  Nothing in rampart's core calls these functions. */
#ifndef RPC_SYS_IPC_H
#define RPC_SYS_IPC_H
#include "rp_compat.h"

typedef int key_t;
#define IPC_CREAT  01000
#define IPC_EXCL   02000
#define IPC_NOWAIT 04000
#define IPC_PRIVATE ((key_t)0)
#define IPC_RMID   0
#define IPC_SET    1
#define IPC_STAT   2

struct ipc_perm {
    key_t          key;
    uid_t          uid, gid, cuid, cgid;
    unsigned short mode;
    unsigned short seq;
};
#endif
