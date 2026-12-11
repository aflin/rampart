/* win_etpan.h -- for the native Windows build of rampart's libetpan subset
 * (extern/libetpan).  Upstream's version maps POSIX calls to Windows ones;
 * the subset does not include it, and rampart's compat layer
 * (src/compat/win) already provides those calls, so this only pulls in the
 * POSIX headers the WIN32 branches leave out. */
#ifndef RP_WIN_ETPAN_H
#define RP_WIN_ETPAN_H
#include <unistd.h>
#include <sys/types.h>
#endif
