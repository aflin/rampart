/* sys/mman.h -- Windows stand-in; see rp_compat.h.  MIT license.
   mmap() is built on CreateFileMapping/MapViewOfFile.  Offsets need only
   be page aligned, as on POSIX; munmap() must be given an address mmap()
   returned (partial unmapping is not supported). */
#ifndef RPC_SYS_MMAN_H
#define RPC_SYS_MMAN_H
#include "rp_compat.h"

#define PROT_NONE  0x0
#define PROT_READ  0x1
#define PROT_WRITE 0x2
#define PROT_EXEC  0x4

#define MAP_SHARED    0x01
#define MAP_PRIVATE   0x02
#define MAP_FIXED     0x10
#define MAP_ANONYMOUS 0x20
#define MAP_ANON      MAP_ANONYMOUS
#define MAP_NORESERVE 0
#define MAP_POPULATE  0
#define MAP_FAILED    ((void *)-1)

#define MS_ASYNC      1
#define MS_INVALIDATE 2
#define MS_SYNC       4

#define MADV_NORMAL     0
#define MADV_RANDOM     1
#define MADV_SEQUENTIAL 2
#define MADV_WILLNEED   3
#define MADV_DONTNEED   4

#ifdef __cplusplus
extern "C" {
#endif
void *rpc_mmap(void *addr, size_t len, int prot, int flags, int fd, long long off);
/* shm_open(): only O_CREAT of a fresh, anonymous object shared by
   inheriting its fd -- see compat.c */
int rpc_shm_open(const char *name, int oflag, mode_t mode);
int rpc_shm_unlink(const char *name);
#define shm_open   rpc_shm_open
#define shm_unlink rpc_shm_unlink
int   rpc_munmap(void *addr, size_t len);
int   rpc_msync(void *addr, size_t len, int flags);
int   rpc_mprotect(void *addr, size_t len, int prot);
int   rpc_madvise(void *addr, size_t len, int advice);
int   rpc_mlock(const void *addr, size_t len);
int   rpc_munlock(const void *addr, size_t len);
#ifdef __cplusplus
}
#endif

#define mmap     rpc_mmap
#define munmap   rpc_munmap
#define msync    rpc_msync
#define mprotect rpc_mprotect
#define madvise  rpc_madvise
#define posix_madvise rpc_madvise
#define mlock    rpc_mlock
#define munlock  rpc_munlock
#endif
