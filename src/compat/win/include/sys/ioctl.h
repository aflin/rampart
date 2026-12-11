/* sys/ioctl.h -- Windows stand-in; see rp_compat.h.  MIT license.
   Supports TIOCGWINSZ on a console, and FIONBIO / FIONREAD on sockets
   (FIONREAD also works on pipes). */
#ifndef RPC_SYS_IOCTL_H
#define RPC_SYS_IOCTL_H
#include <sys/socket.h>

struct winsize {
    unsigned short ws_row;
    unsigned short ws_col;
    unsigned short ws_xpixel;
    unsigned short ws_ypixel;
};

#define TIOCGWINSZ 0x5413
#define TIOCSWINSZ 0x5414

#ifdef __cplusplus
extern "C" {
#endif
int rpc_ioctl(int fd, unsigned long request, ...);
#ifdef __cplusplus
}
#endif

#define ioctl rpc_ioctl
#endif
