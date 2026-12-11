/* termios.h -- Windows stand-in; see rp_compat.h.  MIT license.
   Maps the few terminal modes rampart uses onto console modes:
     ICANON -> ENABLE_LINE_INPUT     ECHO -> ENABLE_ECHO_INPUT
     ISIG   -> ENABLE_PROCESSED_INPUT
   Leaving canonical mode also turns on ENABLE_VIRTUAL_TERMINAL_INPUT, so
   arrow and function keys arrive as the same escape sequences a POSIX
   terminal sends.  Every other flag is stored and returned unchanged. */
#ifndef RPC_TERMIOS_H
#define RPC_TERMIOS_H
#include "rp_compat.h"

typedef unsigned int  tcflag_t;
typedef unsigned char cc_t;
typedef unsigned int  speed_t;

#define NCCS 32
struct termios {
    tcflag_t c_iflag;
    tcflag_t c_oflag;
    tcflag_t c_cflag;
    tcflag_t c_lflag;
    cc_t     c_line;
    cc_t     c_cc[NCCS];
    speed_t  c_ispeed;
    speed_t  c_ospeed;
    unsigned int rpc_console_mode;  /* the console mode tcgetattr() saw */
};

/* c_cc indexes */
#define VINTR 0
#define VQUIT 1
#define VERASE 2
#define VKILL 3
#define VEOF 4
#define VTIME 5
#define VMIN 6
#define VSTART 8
#define VSTOP 9
#define VSUSP 10

/* c_iflag */
#define IGNBRK  0000001
#define BRKINT  0000002
#define IGNPAR  0000004
#define PARMRK  0000010
#define INPCK   0000020
#define ISTRIP  0000040
#define INLCR   0000100
#define IGNCR   0000200
#define ICRNL   0000400
#define IXON    0002000
#define IXANY   0004000
#define IXOFF   0010000
#define IUTF8   0040000

/* c_oflag */
#define OPOST   0000001
#define ONLCR   0000004

/* c_cflag */
#define CSIZE   0000060
#define CS5     0000000
#define CS6     0000020
#define CS7     0000040
#define CS8     0000060
#define CSTOPB  0000100
#define CREAD   0000200
#define PARENB  0000400
#define HUPCL   0002000
#define CLOCAL  0004000

/* c_lflag */
#define ISIG    0000001
#define ICANON  0000002
#define ECHO    0000010
#define ECHOE   0000020
#define ECHOK   0000040
#define ECHONL  0000100
#define NOFLSH  0000200
#define TOSTOP  0000400
#define IEXTEN  0100000

/* tcsetattr() actions */
#define TCSANOW   0
#define TCSADRAIN 1
#define TCSAFLUSH 2

#define TCIFLUSH  0
#define TCOFLUSH  1
#define TCIOFLUSH 2

#define B0      0
#define B9600   13
#define B38400  15
#define B115200 4098

#ifdef __cplusplus
extern "C" {
#endif
int  rpc_tcgetattr(int fd, struct termios *t);
int  rpc_tcsetattr(int fd, int action, const struct termios *t);
void rpc_cfmakeraw(struct termios *t);
int  rpc_tcflush(int fd, int queue);
speed_t rpc_cfgetospeed(const struct termios *t);
speed_t rpc_cfgetispeed(const struct termios *t);
int  rpc_cfsetospeed(struct termios *t, speed_t s);
int  rpc_cfsetispeed(struct termios *t, speed_t s);
#ifdef __cplusplus
}
#endif

#define tcgetattr rpc_tcgetattr
#define tcsetattr rpc_tcsetattr
#define cfmakeraw rpc_cfmakeraw
#define tcflush   rpc_tcflush
#define cfgetospeed rpc_cfgetospeed
#define cfgetispeed rpc_cfgetispeed
#define cfsetospeed rpc_cfsetospeed
#define cfsetispeed rpc_cfsetispeed
#endif
