/* sys/shm.h -- Windows stand-in; see rp_compat.h and sys/ipc.h.
   MIT license.  No System V shared memory on Windows: the calls fail with
   ENOSYS, so code that only inspects segments (texis's TXgetshminfo)
   finds none. */
#ifndef RPC_SYS_SHM_H
#define RPC_SYS_SHM_H
#include <sys/ipc.h>
#include <errno.h>
#include <time.h>

typedef unsigned long shmatt_t;

struct shmid_ds {
    struct ipc_perm shm_perm;
    size_t          shm_segsz;
    time_t          shm_atime, shm_dtime, shm_ctime;
    pid_t           shm_cpid, shm_lpid;
    shmatt_t        shm_nattch;
};

#define SHM_RDONLY 010000
#define SHM_RND    020000

static inline int rpc_shmget(key_t key, size_t size, int flags)
{ (void)key; (void)size; (void)flags; errno = ENOSYS; return -1; }
static inline void *rpc_shmat(int id, const void *addr, int flags)
{ (void)id; (void)addr; (void)flags; errno = ENOSYS; return (void *)-1; }
static inline int rpc_shmdt(const void *addr)
{ (void)addr; errno = ENOSYS; return -1; }
static inline int rpc_shmctl(int id, int cmd, struct shmid_ds *buf)
{ (void)id; (void)cmd; (void)buf; errno = ENOSYS; return -1; }

#define shmget rpc_shmget
#define shmat  rpc_shmat
#define shmdt  rpc_shmdt
#define shmctl rpc_shmctl
#endif
