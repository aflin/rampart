/* Copyright (C) 2026 Aaron Flin - All Rights Reserved
 * You may use, distribute or alter this code under the
 * terms of the MIT license
 * see https://opensource.org/licenses/MIT
 */

/* rp_compat.h -- POSIX compatibility layer for native Windows builds.
 *
 * Built with llvm-mingw (UCRT).  This header is force-included
 * (-include rp_compat.h) into every rampart C file when building for
 * _WIN32, and src/compat/win/include is put ahead of the system include
 * path so that the shim headers next to it (sys/wait.h, dlfcn.h, poll.h,
 * termios.h, ...) stand in for the POSIX headers mingw lacks.
 * The implementation is in src/compat/win/compat.c.
 *
 * Conventions
 *   - Every compat function is named rpc_<posixname>, and the POSIX name is
 *     mapped to it with a macro.  Using our own symbol names means nothing
 *     clashes with mingw's libraries or with a vendored library that brings
 *     its own strsep(), memmem(), ... at link time.
 *   - Names the CRT already declares with different behaviour (read, write,
 *     close, open, mkdir, getcwd, signal) get FUNCTION-LIKE macros, and the
 *     CRT headers that declare them are included first, below, so the macros
 *     never rename the CRT's own declarations.  Call them through a pointer
 *     member as (ops->read)(...) to keep the macro off a member call.
 *   - Names mingw does not have at all get plain object-like macros.
 *   - Paths are UTF-8; the implementation converts to UTF-16 and uses the
 *     W APIs.  "/tmp" and "/tmp/..." name the temporary directory (%TEMP%),
 *     and "/dev/null", "/dev/urandom" and "/dev/random" can be opened.
 *
 * File descriptors, sockets and pipes
 *   Windows keeps C-runtime fds and sockets in separate namespaces, and
 *   only sockets work with select()/WSAPoll()/libevent.  So pipe() here
 *   returns a connected pair of loopback TCP sockets.  read(), write(),
 *   close(), fcntl() and poll() accept either kind: a number is treated as a
 *   socket if compat created it (see rpc_is_socket) or if it is not an open
 *   CRT fd and Winsock recognizes it.
 *
 * Processes
 *   There is no fork().  fork() and the exec*() family compile but fail with
 *   ENOSYS; call sites use rpc_spawn() (CreateProcess) under #ifdef _WIN32.
 *   waitpid() and kill() work on the pids rpc_spawn() returns.
 *
 * This is not part of the POSIX builds: nothing here is compiled unless
 * _WIN32 is defined.
 */

#ifndef RP_COMPAT_H
#define RP_COMPAT_H

#ifdef _WIN32

/* --- target Windows 10 and pull in the CRT headers first --------------- */

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00         /* Windows 10: WSAPoll, ConPTY, symlinks */
#endif
#ifndef WINVER
#define WINVER _WIN32_WINNT
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef NOGDI
#define NOGDI                       /* no ERROR, RGB, GetObject, ... */
#endif
#ifndef _FILE_OFFSET_BITS
#define _FILE_OFFSET_BITS 64        /* 64-bit off_t and st_size */
#endif
#ifndef _POSIX_THREAD_SAFE_FUNCTIONS
#define _POSIX_THREAD_SAFE_FUNCTIONS 200112L   /* localtime_r, gmtime_r */
#endif

/* pid_t is an int, as on Linux.  mingw-w64 makes it 64-bit on Win64, which
   texis rejects (it stores pids in 4 bytes); Windows process ids are DWORDs
   and fit.  Defining _PID_T_ keeps sys/types.h from declaring its own. */
#ifndef _PID_T_
#define _PID_T_
typedef int _pid_t;
typedef int pid_t;
#endif

#include <stddef.h>
#include <stdint.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <errno.h>
#include <limits.h>
#include <time.h>
#include <signal.h>
#include <fcntl.h>
#include <io.h>
#include <direct.h>
#include <process.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <pthread.h>
/* Winsock and windows.h come in here, ahead of the macros below, so that
   no compat macro renames one of their declarations.  (libevent's headers
   include them in most rampart files anyway.) */
#include <winsock2.h>
#include <ws2tcpip.h>
#include <afunix.h>
#include <windows.h>

/* PATH_MAX as on Linux.  mingw's is MAX_PATH (260), but the compat layer
   takes UTF-8 paths of any length (it converts to UTF-16 and uses the long
   path form where needed), and rampart sizes its path buffers by PATH_MAX:
   with 260 a path that works on Linux overran them here. */
#undef PATH_MAX
#define PATH_MAX 4096

#ifdef __cplusplus
extern "C" {
#endif

/* --- types ------------------------------------------------------------- */

#ifndef _POSIX
typedef _sigset_t sigset_t;          /* mingw only declares it under _POSIX */
#endif
typedef unsigned int uid_t;
typedef unsigned int gid_t;
typedef unsigned int id_t;
typedef unsigned int nlink_t;
typedef long suseconds_t;
typedef long blksize_t;
typedef long long blkcnt_t;
typedef unsigned long long rlim_t;
typedef char *caddr_t;               /* BSD's, still used by texis */

/* --- struct tm with tm_gmtoff and tm_zone -------------------------------
 *
 * rampart reads and writes tm_gmtoff (a BSD/glibc field) and expects
 * strptime("%z") to fill it.  UCRT's struct tm has only the nine standard
 * fields, so in C files `struct tm' is renamed to struct rpc_tm: the same
 * nine fields in the same order, then the two extras.  The time functions
 * below take it, pass the first nine fields to the CRT where useful, and
 * fill in the rest:
 *   gmtime/gmtime_r    any time_t, including before 1970 and after 3000
 *   localtime(_r)      tm_gmtoff and tm_zone set, as on glibc
 *   mktime             also sets tm_gmtoff/tm_zone
 *   strftime           %z/%Z from tm_gmtoff/tm_zone; glibc extensions
 *                      %k %l %P %s %C %G %g %V %u and the - _ 0 ^ flags
 *   strptime           %z stores the offset in tm_gmtoff
 */
#ifndef __cplusplus
typedef struct tm rpc_crt_tm;       /* the CRT's own struct tm */
struct rpc_tm {
    int tm_sec;
    int tm_min;
    int tm_hour;
    int tm_mday;
    int tm_mon;
    int tm_year;
    int tm_wday;
    int tm_yday;
    int tm_isdst;
    long tm_gmtoff;                 /* seconds east of UTC */
    const char *tm_zone;            /* abbreviation, may be NULL */
};
#define tm rpc_tm

struct tm *rpc_gmtime_r(const time_t *t, struct tm *out);
struct tm *rpc_localtime_r(const time_t *t, struct tm *out);
/* rampart installs a provider of local time from its tz database: offset from
   UTC in seconds, daylight flag and zone abbreviation at t; 0 on success,
   -1 to decline (the layer then uses what Windows knows) */
/* 1 if each component of path from byte offset `from` is spelled as its
   directory lists it (letter case, long name not 8.3 short name) */
int rpc_path_spelled_exactly(const char *path, size_t from);
/* the same for a module path given without its extension */
int rpc_module_spelled_exactly(const char *path, size_t from);

/* errno for the last Winsock error; the current errno if there is none */
int rpc_wsa_errno(void);

typedef int (*rpc_localtime_provider)(time_t t, long *gmtoff, int *isdst, const char **abbr);
void rpc_set_localtime_provider(rpc_localtime_provider fn);
struct tm *rpc_gmtime(const time_t *t);
struct tm *rpc_localtime(const time_t *t);
time_t     rpc_mktime(struct tm *tm);
size_t     rpc_strftime(char *buf, size_t max, const char *fmt, const struct tm *tm);
char      *rpc_asctime(const struct tm *tm);

#undef gmtime_r
#undef localtime_r
#define gmtime_r    rpc_gmtime_r
#define localtime_r rpc_localtime_r
#define gmtime      rpc_gmtime
#define localtime   rpc_localtime
#define mktime      rpc_mktime
#define strftime    rpc_strftime
#define asctime     rpc_asctime
#endif /* !__cplusplus */

/* --- constants --------------------------------------------------------- */

/* open() flags mingw lacks.  O_CLOEXEC is the CRT's own no-inherit flag;
   the others are compat-only bits that rpc_open() strips and acts on. */
#define O_CLOEXEC   _O_NOINHERIT
#define O_NONBLOCK  0x00100000
#define O_NDELAY    O_NONBLOCK
#define O_NOFOLLOW  0x00200000
#define O_DIRECTORY 0x00400000
#define O_NOCTTY    0
#define O_SYNC      0
#define O_DSYNC     0
#define O_NOATIME   0
#define O_PATH      0             /* opens read-only; directories work too */
#ifndef O_ACCMODE
#define O_ACCMODE   (O_RDONLY | O_WRONLY | O_RDWR)
#endif

/* fcntl() */
#define F_DUPFD   0
#define F_GETFD   1
#define F_SETFD   2
#define F_GETFL   3
#define F_SETFL   4
#define F_DUPFD_CLOEXEC 1030
#define FD_CLOEXEC 1

/* file types mingw's sys/stat.h lacks */
#define S_IFLNK   0xA000
#define S_IFSOCK  0xC000
#ifndef S_ISLNK
#define S_ISLNK(m)  (((m) & S_IFMT) == S_IFLNK)
#endif
#ifndef S_ISSOCK
#define S_ISSOCK(m) (((m) & S_IFMT) == S_IFSOCK)
#endif
#ifndef S_ISVTX
#define S_ISVTX 01000
#endif
#ifndef S_ISUID
#define S_ISUID 04000
#endif
#ifndef S_ISGID
#define S_ISGID 02000
#endif

/* signals the CRT does not know.  Values follow Linux and avoid the CRT's
   own numbers (SIGINT 2, SIGILL 4, SIGFPE 8, SIGSEGV 11, SIGTERM 15,
   SIGBREAK 21, SIGABRT 22).  signal()/sigaction() accept them and remember
   the disposition; only kill() can deliver them (by terminating). */
#define SIGHUP    1
#define SIGQUIT   3
#define SIGTRAP   5
#define SIGBUS    7
#define SIGKILL   9
#define SIGUSR1   10
#define SIGUSR2   12
#define SIGPIPE   13
#define SIGALRM   14
#define SIGSTKFLT 16
#define SIGCHLD   17
#define SIGCONT   18
#define SIGSTOP   19
#define SIGTSTP   20
#define SIGURG    23
#define SIGXCPU   24
#define SIGXFSZ   25
#define SIGVTALRM 26
#define SIGPROF   27
#define SIGWINCH  28
#define SIGIO     29
#define SIGPOLL   SIGIO
#define SIGPWR    30
#define SIGSYS    31
#define SIGTTIN   33     /* Linux uses 21 and 22, the CRT's SIGBREAK/SIGABRT */
#define SIGTTOU   34
#define RPC_NSIG  35

#define SA_NOCLDSTOP 0x0001
#define SA_NOCLDWAIT 0x0002
#define SA_SIGINFO   0x0004
#define SA_ONSTACK   0x0008
#define SA_RESTART   0x0010
#define SA_NODEFER   0x0040
#define SA_RESETHAND 0x0080

#define SIG_BLOCK   0
#define SIG_UNBLOCK 1
#define SIG_SETMASK 2

/* UCRT has categories up to LC_TIME (5).  setlocale() rejects this one,
   returning NULL as it does for any unknown locale. */
#ifndef LC_MESSAGES
#define LC_MESSAGES 6
#endif

#define PIPE_BUF      4096
#ifndef NAME_MAX
#define NAME_MAX      255
#endif
#define HOST_NAME_MAX 255
#define IOV_MAX       1024

/* sysconf() names */
#define _SC_ARG_MAX          0
#define _SC_CHILD_MAX        1
#define _SC_CLK_TCK          2
#define _SC_OPEN_MAX         4
#define _SC_PAGESIZE         30
#define _SC_PAGE_SIZE        _SC_PAGESIZE
#define _SC_NPROCESSORS_CONF 83
#define _SC_NPROCESSORS_ONLN 84
#define _SC_PHYS_PAGES       85
#define _SC_AVPHYS_PAGES     86
#define _SC_HOST_NAME_MAX    180
#define _SC_GETPW_R_SIZE_MAX 70
#define _SC_GETGR_R_SIZE_MAX 69

/* --- signals ----------------------------------------------------------- */

typedef struct {
    int   si_signo;
    int   si_errno;
    int   si_code;
    pid_t si_pid;
    uid_t si_uid;
    int   si_status;
    void *si_addr;
} siginfo_t;

struct sigaction {
    union {
        void (*sa_handler)(int);
        void (*sa_sigaction)(int, siginfo_t *, void *);
    } __sa_u;
    sigset_t sa_mask;
    int      sa_flags;
};
#define sa_handler   __sa_u.sa_handler
#define sa_sigaction __sa_u.sa_sigaction

int rpc_sigaction(int sig, const struct sigaction *act, struct sigaction *old);
void (*rpc_signal(int sig, void (*handler)(int)))(int);
int rpc_sigemptyset(sigset_t *set);
int rpc_sigfillset(sigset_t *set);
int rpc_sigaddset(sigset_t *set, int sig);
int rpc_sigdelset(sigset_t *set, int sig);
int rpc_sigismember(const sigset_t *set, int sig);
int rpc_sigprocmask(int how, const sigset_t *set, sigset_t *old);
int rpc_pthread_sigmask(int how, const sigset_t *set, sigset_t *old);
int rpc_kill(pid_t pid, int sig);
int rpc_kill_tree(pid_t pid, int sig);   /* kill(), then end what that child started */
unsigned int rpc_alarm(unsigned int seconds);
/* 1 ms system timer tick while a timer shorter than 50 ms is pending */
void rpc_timer_need(double seconds);
void rpc_timer_check(void);
void rpc_timer_short_begin(void);   /* around a sleep shorter than 50 ms */
void rpc_timer_short_end(void);

#define sigaction(s, a, o) rpc_sigaction(s, a, o)
#define signal(s, h)       rpc_signal(s, h)
#define sigemptyset        rpc_sigemptyset
#define sigfillset         rpc_sigfillset
#define sigaddset          rpc_sigaddset
#define sigdelset          rpc_sigdelset
#define sigismember        rpc_sigismember
#define sigprocmask        rpc_sigprocmask
#undef  pthread_sigmask    /* winpthreads: a macro that leaves `old' unset */
#define pthread_sigmask    rpc_pthread_sigmask
#define kill               rpc_kill
#define alarm              rpc_alarm

/* the disposition last set for sig (SIG_DFL, SIG_IGN or a handler) */
void (*rpc_signal_disposition(int sig))(int);

/* --- file descriptors, sockets, pipes ----------------------------------- */

int     rpc_open(const char *path, int flags, ...);
ssize_t rpc_read(int fd, void *buf, size_t n);
ssize_t rpc_write(int fd, const void *buf, size_t n);
int     rpc_close(int fd);
int     rpc_pipe(int fds[2]);
int     rpc_pipe2(int fds[2], int flags);
int     rpc_fcntl(int fd, int cmd, ...);
int     rpc_dup(int fd);
int     rpc_dup2(int fd, int fd2);
int     rpc_isatty(int fd);
int     rpc_fsync(int fd);
ssize_t rpc_pread(int fd, void *buf, size_t n, long long off);
ssize_t rpc_pwrite(int fd, const void *buf, size_t n, long long off);
int     rpc_closefrom(int lowfd);

/* 1 if fd is a socket (including the ends of a compat pipe), else 0 */
int     rpc_is_socket(int fd);
/* the Win32 HANDLE behind fd or socket, or INVALID_HANDLE_VALUE */
intptr_t rpc_fd_handle(int fd);

#define open(...)       rpc_open(__VA_ARGS__)
#define read(f, b, n)   rpc_read(f, b, n)
#define write(f, b, n)  rpc_write(f, b, n)
#define close(f)        rpc_close(f)
#define dup(f)          rpc_dup(f)
#define dup2(f, g)      rpc_dup2(f, g)
#define isatty(f)       rpc_isatty(f)
#define pipe            rpc_pipe
#define pipe2           rpc_pipe2
#define fcntl           rpc_fcntl
#define fsync           rpc_fsync
#define fdatasync       rpc_fsync
#define pread           rpc_pread
#define pwrite          rpc_pwrite
#define closefrom       rpc_closefrom

/* --- files and paths --------------------------------------------------- */

int   rpc_mkdir(const char *path, mode_t mode);
char *rpc_getcwd(char *buf, size_t size);
char *rpc_realpath(const char *path, char *resolved);
int   rpc_symlink(const char *target, const char *linkpath);
ssize_t rpc_readlink(const char *path, char *buf, size_t size);
int   rpc_link(const char *oldpath, const char *newpath);
int   rpc_fchmod(int fd, mode_t mode);
int   rpc_chown(const char *path, uid_t uid, gid_t gid);
int   rpc_fchown(int fd, uid_t uid, gid_t gid);
int   rpc_utimes(const char *path, const struct timeval tv[2]);
int   rpc_futimes(int fd, const struct timeval tv[2]);
int   rpc_flock(int fd, int op);
int   rpc_mkfifo(const char *path, mode_t mode);
/* *at() calls: dirfd must be AT_FDCWD (or path absolute) */
#define AT_FDCWD            (-100)
#define AT_SYMLINK_NOFOLLOW 0x100
#define AT_REMOVEDIR        0x200
#define AT_EACCESS          0x200
#define UTIME_NOW           ((1l << 30) - 1l)
#define UTIME_OMIT          ((1l << 30) - 2l)
int   rpc_utimensat(int dirfd, const char *path, const struct timespec ts[2], int flags);
int   rpc_futimens(int fd, const struct timespec ts[2]);
int   rpc_faccessat(int dirfd, const char *path, int mode, int flags);
#define utimensat       rpc_utimensat
#define futimens        rpc_futimens
#define faccessat       rpc_faccessat

int   rpc_rename(const char *from, const char *to);   /* replaces `to', like POSIX */
int   rpc_access(const char *path, int mode);         /* X_OK means "exists" */

/* lchmod: Windows link objects have no mode of their own; acts on the file */
int   rpc_lutimes(const char *path, const struct timeval tv[2]);
#define lchmod(p, m)    chmod(p, m)
#define lutimes         rpc_lutimes

#define rename(a, b)    rpc_rename(a, b)
#define access(p, m)    rpc_access(p, m)
/* fopen() through rpc_open(): the file can be renamed or deleted while open,
   as on POSIX (the CRT's own fopen() denies both) */
FILE *rpc_fopen(const char *path, const char *mode);
/* unlink()/remove() also delete read-only files, as POSIX does */
int   rpc_unlink(const char *path);
int   rpc_remove(const char *path);
int   rpc_rmdir(const char *path);
/* lstat(): a symbolic link is reported as S_IFLNK; otherwise as stat() */
int   rpc_lstat(const char *path, struct stat *st);
/* stat(), chmod(), chdir(): UTF-8 paths, "/tmp" mapped as described above,
   and a trailing '/' on a directory accepted as on POSIX */
int   rpc_stat(const char *path, struct stat *st);
int   rpc_chmod(const char *path, mode_t mode);
int   rpc_chdir(const char *path);
/* fstat(): sockets are S_IFSOCK; for files the same fields as stat() */
int   rpc_fstat(int fd, struct stat *st);
#define fstat(fd, s)    rpc_fstat(fd, s)
/* utime(): UTF-8 path, "/tmp" mapped (as utimes()) */
#include <sys/utime.h>
int   rpc_utime(const char *path, const struct utimbuf *times);
#define utime(p, t)     rpc_utime(p, t)
/* 1 if both paths name the same file (volume and 64-bit file index; stat()'s
   st_ino holds only 16 bits of the index on Windows), else 0 */
int   rpc_same_file(const char *a, const char *b);
/* truncate(): UTF-8 path, "/tmp" mapped; 64-bit length */
int   rpc_truncate(const char *path, long long length);
/* mkstemp()/mkdtemp(): UTF-8 templates, "/tmp" mapped (the template keeps
   the caller's spelling) */
int   rpc_mkstemp(char *tmpl);
char *rpc_mkdtemp(char *tmpl);

#define stat(p, s)      rpc_stat(p, s)
#define truncate(p, l)  rpc_truncate(p, l)
#define mkstemp(t)      rpc_mkstemp(t)
#define mkdtemp(t)      rpc_mkdtemp(t)
#define chmod(p, m)     rpc_chmod(p, m)
#define chdir(p)        rpc_chdir(p)

#define fopen(p, m)     rpc_fopen(p, m)
#define unlink(p)       rpc_unlink(p)
#define remove(p)       rpc_remove(p)
#define rmdir(p)        rpc_rmdir(p)
#define mkdir(p, m)     rpc_mkdir(p, m)
#define getcwd(b, s)    rpc_getcwd(b, s)
#define lstat(p, s)     rpc_lstat(p, s)
#define realpath        rpc_realpath
#define symlink         rpc_symlink
#define readlink        rpc_readlink
#define link            rpc_link
#define fchmod          rpc_fchmod
#define chown           rpc_chown
#define lchown          rpc_chown
#define fchown          rpc_fchown
#define utimes          rpc_utimes
#define futimes         rpc_futimes
#define flock           rpc_flock
#define mkfifo          rpc_mkfifo

/* --- strings, time, environment --------------------------------------- */

void   *rpc_memmem(const void *hay, size_t hlen, const void *needle, size_t nlen);
char   *rpc_strsep(char **sp, const char *delim);
ssize_t rpc_getdelim(char **line, size_t *cap, int delim, FILE *fp);
ssize_t rpc_getline(char **line, size_t *cap, FILE *fp);
char   *rpc_strptime(const char *s, const char *fmt, struct tm *tm);
time_t  rpc_timegm(struct tm *tm);
int     rpc_strerror_r(int err, char *buf, size_t len);
char   *rpc_strerror(int err);
int     rpc_setenv(const char *name, const char *value, int overwrite);
int     rpc_unsetenv(const char *name);
FILE   *rpc_fmemopen(void *buf, size_t size, const char *mode);

char   *rpc_strcasestr(const char *hay, const char *needle);
#define strcasestr      rpc_strcasestr

long    rpc_random(void);                 /* 0 .. 2^31-1, seeded by srandom() */
void    rpc_srandom(unsigned int seed);
#define random          rpc_random
#define srandom         rpc_srandom

#define memmem          rpc_memmem
#define strsep          rpc_strsep
#define getdelim        rpc_getdelim
#define getline         rpc_getline
#define strptime        rpc_strptime
#define timegm          rpc_timegm
#define strerror_r      rpc_strerror_r
#ifndef __cplusplus                 /* C++ code calls std::strerror */
#define strerror(e)     rpc_strerror(e)
#endif
#define setenv          rpc_setenv
#define unsetenv        rpc_unsetenv
#define fmemopen        rpc_fmemopen
/* fflush()/fclose() bring a writing fmemopen() stream's buffer up to date */
int     rpc_fflush(FILE *fp);
int     rpc_fclose(FILE *fp);
#define fflush(f)       rpc_fflush(f)
#define fclose(f)       rpc_fclose(f)
#define setlinebuf(f)   setvbuf((f), NULL, _IOLBF, BUFSIZ)

/* Assignable stdin/stdout/stderr.  rampart redirects output by assigning
 * to them, which glibc allows; in UCRT they are function calls.  Here each
 * is a slot that starts out holding the CRT's stream, and printf(),
 * puts(), putchar(), vprintf() and getchar() go through the slots, as
 * glibc's do.  (Code outside rampart, and the CRT itself, still writes to
 * the real streams.) */
FILE **rpc_std_slot(int which);
int    rpc_puts(const char *s);
FILE  *rpc_tmpfile(void);    /* in %TEMP%, removed on close (UCRT uses C:\) */
#ifndef __cplusplus
#undef stdin
#undef stdout
#undef stderr
#define stdin            (*rpc_std_slot(0))
#define stdout           (*rpc_std_slot(1))
#define stderr           (*rpc_std_slot(2))
#define printf(...)      fprintf(stdout, __VA_ARGS__)
#define vprintf(f, a)    vfprintf(stdout, f, a)
#define puts(s)          rpc_puts(s)
#define putchar(c)       fputc(c, stdout)
#define getchar()        fgetc(stdin)
#define tmpfile          rpc_tmpfile
#endif

/* stdio locking: UCRT names */
#define flockfile(f)        _lock_file(f)
#define funlockfile(f)      _unlock_file(f)
#define ftrylockfile(f)     (_lock_file(f), 0)
#define getc_unlocked(f)    _getc_nolock(f)
#define putc_unlocked(c, f) _putc_nolock(c, f)
#define fwrite_unlocked     _fwrite_nolock
#define fread_unlocked      _fread_nolock
#define fflush_unlocked     _fflush_nolock

/* sleep()/usleep() are thread cancellation points, as on POSIX (mingw's are
   not, so pthread_cancel() of a sleeping thread waited out the sleep) */
int          rpc_usleep(useconds_t usec);
unsigned int rpc_sleep(unsigned int seconds);
#define usleep(u)       rpc_usleep(u)
#define sleep(s)        rpc_sleep(s)

/* there is no process title to set on Windows */
void rpc_setproctitle(const char *fmt, ...);
#define setproctitle    rpc_setproctitle

/* --- system information, users ---------------------------------------- */

long  rpc_sysconf(int name);
int   rpc_getpagesize(void);
int   rpc_gethostname(char *name, size_t len);
uid_t rpc_getuid(void);
gid_t rpc_getgid(void);
int   rpc_setuid(uid_t uid);
int   rpc_setgid(gid_t gid);
int   rpc_initgroups(const char *user, gid_t group);
int   rpc_setgroups(size_t n, const gid_t *list);
char *rpc_getlogin(void);
/* Windows has no load average: always -1 (as Node reports [0,0,0]) */
int   rpc_getloadavg(double loadavg[], int nelem);
/* getpass(): prompt on stderr, read a line from the console without echo */
char *rpc_getpass(const char *prompt);
#define getpass         rpc_getpass
/* the size of the descriptor table, as sysconf(_SC_OPEN_MAX) */
int   rpc_getdtablesize(void);
/* interval timers (SIGALRM) are not implemented: they fail with ENOSYS */
struct itimerval {
    struct timeval it_interval;
    struct timeval it_value;
};
#define ITIMER_REAL    0
#define ITIMER_VIRTUAL 1
#define ITIMER_PROF    2
int   rpc_setitimer(int which, const struct itimerval *nv, struct itimerval *ov);
int   rpc_getitimer(int which, struct itimerval *cur);
#ifndef NGROUPS_MAX
#define NGROUPS_MAX 65536
#endif

#define sysconf         rpc_sysconf
#define getpagesize     rpc_getpagesize
#define gethostname     rpc_gethostname
#define getuid          rpc_getuid
#define geteuid         rpc_getuid
#define getgid          rpc_getgid
#define getegid         rpc_getgid
#define setuid          rpc_setuid
#define seteuid         rpc_setuid
#define setgid          rpc_setgid
#define setegid         rpc_setgid
#define initgroups      rpc_initgroups
#define setgroups       rpc_setgroups
#define getlogin        rpc_getlogin
#define getloadavg      rpc_getloadavg
#define getdtablesize   rpc_getdtablesize
#define setitimer       rpc_setitimer
#define getitimer       rpc_getitimer

/* --- processes ---------------------------------------------------------- */

/* rpc_spawn(): start `file' with `argv', the Windows stand-in for the
 * fork()+exec() pattern.  `file' is looked up on PATH like execvp() when it
 * has no directory part (PATHEXT extensions are tried; .bat/.cmd run
 * through cmd.exe).  A POSIX absolute path that does not exist, such as
 * /bin/sh, falls back to that name on PATH.  Returns the child's pid, or -1
 * with errno set.
 *
 * stdio slots take an fd or socket, or RPC_SPAWN_INHERIT / RPC_SPAWN_NULL.
 * keep_fds lists additional sockets (e.g. the two ends of a compat pipe) or
 * C runtime fds (files, above 2) the child must inherit; their numbers are
 * the same in the child (C runtime fds through the CRT's lpReserved2
 * protocol, which the child's C runtime reads at startup), so they can be
 * passed on the command line just as the POSIX code does.  Nothing else is
 * inherited -- the equivalent of every other fd being CLOEXEC.
 */
#define RPC_SPAWN_INHERIT (-1)
#define RPC_SPAWN_NULL    (-2)

#define RPC_SPAWN_DETACH    0x1  /* own process group, no console; not waitable */
#define RPC_SPAWN_NEW_GROUP 0x2  /* own process group (Ctrl-C not forwarded) */
#define RPC_SPAWN_VERBATIM  0x4  /* argv[1..] joined with spaces, unquoted
                                    (Node's windowsVerbatimArguments; for cmd.exe /c) */
#define RPC_SPAWN_END_WITH_US 0x8 /* ended by Windows when this process ends,
                                     however that happens (also if killed) */

typedef struct rpc_spawn_opts {
    int stdin_fd, stdout_fd, stderr_fd;
    const int *keep_fds;
    int nkeep;
    const char *cwd;          /* NULL: the parent's */
    char *const *envp;        /* NULL: the parent's environment */
    int flags;
    void *pseudo_console;     /* an HPCON: the child's console (its stdio
                                 slots are then ignored); see rpc_pty_spawn() */
} rpc_spawn_opts;

#define RPC_SPAWN_OPTS_INIT { RPC_SPAWN_INHERIT, RPC_SPAWN_INHERIT, RPC_SPAWN_INHERIT, NULL, 0, NULL, NULL, 0, NULL }

pid_t rpc_spawn(const char *file, char *const argv[], const rpc_spawn_opts *opts);
/* 1 if rpc_spawn() would find `file' (resolved as it does, PATH and
   PATHEXT included, and a POSIX path such as /usr/bin/bash by its name) */
int   rpc_program_exists(const char *file);

/* the full path of the running executable (UTF-8, '/' separators) */
const char *rpc_exe_path(void);

/* turn '\' into '/' in place; rampart splits paths on '/' (Windows accepts
   either).  Returns path. */
char *rpc_slashify(char *path);

/* a path for a library that opens files with the narrow CRT functions in
   the ANSI code page (an MSVC-built DLL): "/tmp" mapped as for open(), the
   UTF-8 converted to the ANSI code page.  malloc()ed; NULL with errno. */
char *rpc_ansi_path(const char *path);
/* the same as UTF-16, for a library taking wchar_t paths (ONNX Runtime) */
wchar_t *rpc_wide_path(const char *path);

/* A PEM file of the trusted root certificates in the Windows certificate
   store (ROOT), for OpenSSL and curl, which want a CA bundle file.  Written
   to %LOCALAPPDATA%/rampart/ca-bundle.crt and rewritten when over a day
   old.  Returns its path ('/' separators), or NULL if it cannot be made. */
const char *rpc_windows_ca_bundle(void);

pid_t rpc_fork(void);                     /* always -1, errno ENOSYS */
int   rpc_execvp(const char *file, char *const argv[]);
int   rpc_execvpe(const char *file, char *const argv[], char *const envp[]);
int   rpc_execv(const char *path, char *const argv[]);
int   rpc_execve(const char *path, char *const argv[], char *const envp[]);
int   rpc_execl(const char *path, const char *arg, ...);
int   rpc_execlp(const char *file, const char *arg, ...);
pid_t rpc_setsid(void);
pid_t rpc_getppid(void);
int   rpc_pthread_atfork(void (*prepare)(void), void (*parent)(void), void (*child)(void));
int   rpc_daemon(int nochdir, int noclose);

#define fork            rpc_fork
#define vfork           rpc_fork
#define execvp          rpc_execvp
#define execvpe         rpc_execvpe
#define execv           rpc_execv
#define execve          rpc_execve
#define execl           rpc_execl
#define execlp          rpc_execlp
#define setsid          rpc_setsid
#define getppid         rpc_getppid
#undef  pthread_atfork  /* winpthreads: a macro that drops its arguments */
#define pthread_atfork  rpc_pthread_atfork
#define daemon          rpc_daemon

/* --- initialization ---------------------------------------------------- */

/* Runs automatically before main() (a constructor in compat.c): starts
 * Winsock, makes CRT streams binary, turns on UTF-8 and VT escape handling
 * for an attached console, and makes CRT parameter errors return EBADF /
 * EINVAL instead of terminating the process. */
void rpc_init(void);

#ifdef __cplusplus
}
#endif

#endif /* _WIN32 */
#endif /* RP_COMPAT_H */
