/* rp_texis_posix.h -- force-included (instead of rp_compat.h) into texis's
 * C sources and into the rampart code that includes texis headers.
 *
 * texis still carries the remains of an old MSVC port under #ifdef _WIN32
 * (and MSDOS/_WINDOWS, which its headers derive from it).  The native
 * Windows build uses texis's POSIX code instead, as the Cygwin build always
 * has, with the POSIX calls supplied by rampart's compat layer
 * (src/compat/win).  So: include the compat layer and the system headers
 * texis uses while _WIN32 is still defined (the C runtime and Windows
 * headers need it), then hide the Windows macros from texis.
 *
 * RP_TEXIS_POSIX_WIN marks code compiled this way, for the few places that
 * must still know they are on Windows (use it, or __MINGW32__, not _WIN32).
 */
#ifndef RP_TEXIS_POSIX_H
#define RP_TEXIS_POSIX_H

#include "rp_compat.h"

#include <assert.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <float.h>
#include <limits.h>
#include <locale.h>
#include <malloc.h>
#include <math.h>
#include <setjmp.h>
#include <signal.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <wchar.h>
#include <wctype.h>
#include <io.h>
#include <process.h>
#include <direct.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/timeb.h>
#include <sys/utime.h>
#include <utime.h>
#include <pthread.h>
#include <sched.h>
#include <unistd.h>

#define RP_TEXIS_POSIX_WIN 1

/* rp_compat.h maps most of these with function-like macros, so that the C
   runtime's own declarations of the same names stay intact.  Those are all
   behind us now, and texis has struct members named open, close, read,
   dup ... (p->close(p)): object-like macros rename declaration and use
   alike.  (stat and sigaction stay function-like: they are also struct
   tags.) */
#undef open
#undef read
#undef write
#undef close
#undef dup
#undef dup2
#undef isatty
#undef rename
#undef access
#undef truncate
#undef mkstemp
#undef mkdtemp
#undef chmod
#undef chdir
#undef fopen
#undef unlink
#undef remove
#undef rmdir
#undef mkdir
#undef getcwd
#undef lstat
#undef puts
#undef usleep
#undef sleep
#undef signal
#define open     rpc_open
#define read     rpc_read
#define write    rpc_write
#define close    rpc_close
#define dup      rpc_dup
#define dup2     rpc_dup2
#define isatty   rpc_isatty
#define rename   rpc_rename
#define access   rpc_access
#define truncate rpc_truncate
#define mkstemp  rpc_mkstemp
#define mkdtemp  rpc_mkdtemp
#define chmod    rpc_chmod
#define chdir    rpc_chdir
#define fopen    rpc_fopen
#define unlink   rpc_unlink
#define remove   rpc_remove
#define rmdir    rpc_rmdir
#define mkdir    rpc_mkdir
#define getcwd   rpc_getcwd
#define lstat    rpc_lstat
#define puts     rpc_puts
#define usleep   rpc_usleep
#define sleep    rpc_sleep
#define signal   rpc_signal

/* getpass() is declared by the compat layer (texis's passwd.h would
   declare it again, without const) */
#ifndef HAVE_GETPASS_DECL
#define HAVE_GETPASS_DECL 1
#endif

/* Winsock takes char pointers for socket option values */
#define setsockopt(s, l, o, v, n) setsockopt((s), (l), (o), (const char *)(v), (n))
#define getsockopt(s, l, o, v, n) getsockopt((s), (l), (o), (char *)(v), (n))

#undef _WIN32
#undef _WIN64
#undef WIN32
#undef WIN64
#undef __WIN32__
#undef __WIN64__
#undef __WIN32
#undef __WIN64

/* texis picks its platform from these, which gcc predefines on Linux and
   Cygwin */
#ifndef unix
#define unix 1
#endif
#ifndef __unix
#define __unix 1
#endif
#ifndef __unix__
#define __unix__ 1
#endif

/* texis's own sources (built with RP_TEXIS_AS_CYGWIN): its few __CYGWIN__
   tests skip Unix-only pieces (sys/stropts.h, sys_errlist), as wanted here.
   Not for rampart code, whose __CYGWIN__ branches call Cygwin itself. */
#if defined(RP_TEXIS_AS_CYGWIN) && !defined(__CYGWIN__)
#define __CYGWIN__ 1
#endif
#undef _WINDOWS
#undef __WINDOWS__

#endif
