/* sys/uio.h -- Windows stand-in; see rp_compat.h.  MIT license. */
#ifndef RPC_SYS_UIO_H
#define RPC_SYS_UIO_H
#include "rp_compat.h"

struct iovec {
    void  *iov_base;
    size_t iov_len;
};

#ifdef __cplusplus
extern "C" {
#endif
ssize_t rpc_readv(int fd, const struct iovec *iov, int n);
ssize_t rpc_writev(int fd, const struct iovec *iov, int n);
#ifdef __cplusplus
}
#endif

#define readv  rpc_readv
#define writev rpc_writev
#endif
