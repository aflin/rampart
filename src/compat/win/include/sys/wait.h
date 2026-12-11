/* sys/wait.h -- Windows stand-in; see rp_compat.h.  MIT license. */
#ifndef RPC_SYS_WAIT_H
#define RPC_SYS_WAIT_H
#include "rp_compat.h"

#define WNOHANG    1
#define WUNTRACED  2
#define WCONTINUED 8

/* Linux status layout: exit code in bits 8-15, terminating signal in 0-6 */
#define WEXITSTATUS(s)  (((s) >> 8) & 0xff)
#define WTERMSIG(s)     ((s) & 0x7f)
#define WIFEXITED(s)    (WTERMSIG(s) == 0)
#define WIFSIGNALED(s)  (WTERMSIG(s) != 0 && WTERMSIG(s) != 0x7f)
#define WIFSTOPPED(s)   0
#define WSTOPSIG(s)     0
#define WIFCONTINUED(s) 0
#define WCOREDUMP(s)    0

#ifdef __cplusplus
extern "C" {
#endif
/* Works on children started with rpc_spawn().  pid -1 waits for any of
   them.  A child that exits with a code above 255 (e.g. 0xC0000005 for an
   access violation) is reported as killed by the closest signal. */
pid_t rpc_waitpid(pid_t pid, int *status, int options);
pid_t rpc_wait(int *status);
#ifdef __cplusplus
}
#endif

#define waitpid rpc_waitpid
#define wait    rpc_wait
#endif
