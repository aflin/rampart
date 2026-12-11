/* pty.h -- Windows stand-in; see rp_compat.h.  MIT license.
   forkpty() is fork() plus a pseudo terminal, so like fork() it compiles
   but fails with ENOSYS.  The Windows equivalent is rpc_pty_spawn(): a
   ConPTY (CreatePseudoConsole) attached to a program started as
   rpc_spawn() starts one, used at the call site under #ifdef _WIN32. */
#ifndef RPC_PTY_H
#define RPC_PTY_H
#include "rp_compat.h"
#include <termios.h>
#include <sys/ioctl.h>

#ifdef __cplusplus
extern "C" {
#endif
pid_t rpc_forkpty(int *amaster, char *name, const struct termios *t, const struct winsize *ws);
int   rpc_openpty(int *amaster, int *aslave, char *name, const struct termios *t, const struct winsize *ws);

/* Start `file' with `argv' (looked up as rpc_spawn() does; envp NULL: this
   process's environment) in a new pseudo console of cols x rows (0: 80x24).
   *amaster gets the master side: one socket, read for the terminal's output
   and written for its keyboard input, that reads EOF once the program has
   exited and its last output is delivered.  Returns the pid (waitpid() and
   kill() work on it as on any rpc_spawn() child), or -1 with errno set.
   Needs Windows 10 1809 or later (ENOSYS before).

   The output is what the console renders, as VT sequences: text plus
   cursor movement and redraws, not the program's bytes verbatim. */
pid_t rpc_pty_spawn(const char *file, char *const argv[], char *const envp[],
                    int cols, int rows, int *amaster);
/* resize the pseudo console behind a master from rpc_pty_spawn() */
int   rpc_pty_resize(int master, int cols, int rows);
#ifdef __cplusplus
}
#endif

#define forkpty rpc_forkpty
#define openpty rpc_openpty
#endif
