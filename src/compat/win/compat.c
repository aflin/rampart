/* Copyright (C) 2026 Aaron Flin - All Rights Reserved
 * You may use, distribute or alter this code under the
 * terms of the MIT license
 * see https://opensource.org/licenses/MIT
 */

/* compat.c -- implementation of the POSIX compatibility layer for native
 * Windows builds.  See include/rp_compat.h for the design and conventions.
 *
 * Sections:
 *   1. helpers: UTF-8 <-> UTF-16, Win32/Winsock error -> errno
 *   2. initialization
 *   3. file descriptors, sockets, pipes
 *   4. poll, ioctl, terminal
 *   5. files, paths, directories
 *   6. memory mapping
 *   7. dynamic loading
 *   8. signals
 *   9. processes: spawn, wait, kill
 *  10. strings, time, environment
 *  11. system information, users
 *
 * Inside this file the CRT functions are always called by their
 * underscore names (_read, _close, ...) or through parentheses, never
 * through the names rp_compat.h redirects to us.
 */

#ifdef _WIN32

#include "rp_compat.h"
#include "rpc_winsock.h"
#include <windows.h>
#include <winioctl.h>
#include <tlhelp32.h>
#include <bcrypt.h>
#include <wincrypt.h>
#ifndef PSAPI_VERSION
#define PSAPI_VERSION 2
#endif
#include <psapi.h>
#include <iphlpapi.h>
#include <ctype.h>
#include <wchar.h>
#include <ifaddrs.h>
#include <net/if.h>

#include <sys/wait.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/utsname.h>
#include <sys/file.h>
#include <sys/statvfs.h>
#include <sys/uio.h>
#include <dlfcn.h>
#include <poll.h>
#include <termios.h>
#include <pwd.h>
#include <grp.h>
#include <langinfo.h>
#include <dirent.h>
#include <pty.h>
#include <iconv.h>

/* In this file the plain time-function names are the CRT's (taking
   rpc_crt_tm); compat code calls the rpc_ versions by name. */
#undef gmtime_r
#undef localtime_r
#undef gmtime
#undef localtime
#undef mktime
#undef strftime
#undef asctime

/* ======================================================================
 * 1. helpers
 * ====================================================================== */

/* Lenient UTF-8 -> UTF-16, for text that strict UTF-8 conversion rejects.
   Duktape keeps a string from JavaScript source or JSON that has a
   character above U+FFFF ("😀", an emoji) as its two UTF-16
   surrogates, each encoded as three bytes (CESU-8).  Those become the
   surrogate pair they stand for, so a file named from such a string gets
   the real character.  Any other invalid byte becomes U+FFFD. */
static wchar_t *wtf8_to_w(const char *s)
{
    const unsigned char *p = (const unsigned char *)s;
    size_t len = strlen(s), o = 0;
    wchar_t *w = (wchar_t *)malloc((len + 1) * sizeof(wchar_t));   /* never more units than bytes */

    if (!w) { errno = ENOMEM; return NULL; }
    while (*p)
    {
        unsigned long cp;
        int need;

        if (p[0] < 0x80) { w[o++] = (wchar_t)*p++; continue; }
        else if ((p[0] & 0xe0) == 0xc0 && p[0] >= 0xc2) { cp = p[0] & 0x1f; need = 1; }
        else if ((p[0] & 0xf0) == 0xe0) { cp = p[0] & 0x0f; need = 2; }
        else if ((p[0] & 0xf8) == 0xf0 && p[0] <= 0xf4) { cp = p[0] & 0x07; need = 3; }
        else { w[o++] = 0xfffd; p++; continue; }

        if ((p[1] & 0xc0) != 0x80 || (need > 1 && (p[2] & 0xc0) != 0x80) ||
            (need > 2 && (p[3] & 0xc0) != 0x80))
        {
            w[o++] = 0xfffd;
            p++;
            continue;
        }
        cp = (cp << 6) | (p[1] & 0x3f);
        if (need > 1) cp = (cp << 6) | (p[2] & 0x3f);
        if (need > 2) cp = (cp << 6) | (p[3] & 0x3f);
        if ((need == 2 && cp < 0x800) || (need == 3 && (cp < 0x10000 || cp > 0x10ffff)))
        {
            w[o++] = 0xfffd;                    /* overlong or out of range */
            p++;
            continue;
        }
        p += need + 1;
        if (cp >= 0x10000)
        {
            cp -= 0x10000;
            w[o++] = (wchar_t)(0xd800 | (cp >> 10));
            w[o++] = (wchar_t)(0xdc00 | (cp & 0x3ff));
        }
        else
            w[o++] = (wchar_t)cp;               /* including a lone or paired surrogate */
    }
    w[o] = 0;
    return w;
}

/* UTF-8 -> newly allocated UTF-16.  NULL with errno set on failure. */
static wchar_t *u8_to_w(const char *s)
{
    int n;
    wchar_t *w;

    if (!s) { errno = EINVAL; return NULL; }
    n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, NULL, 0);
    if (n <= 0) return wtf8_to_w(s);            /* not strict UTF-8 */
    w = (wchar_t *)malloc((size_t)n * sizeof(wchar_t));
    if (!w) { errno = ENOMEM; return NULL; }
    MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n);
    return w;
}

/* "/c" and "/c/dir/file", the form Git Bash, MSYS2 and Cygwin shells write
   for C:\ and C:\dir\file.  Returns the drive letter when s is of that
   form and should be read that way, else 0.

   The form is ambiguous: "/c/dir" is also a correct name for \c\dir on the
   current drive.  That reading wins whenever it can be meant: when \c
   exists on the current drive.  It also stays when there is no drive of
   that letter, so that the error names the path as it was given. */
static int path_drive_form(const char *s)
{
    wchar_t top[3];
    DWORD attr;
    int c;

    if (!s || (s[0] != '/' && s[0] != '\\')) return 0;
    c = (unsigned char)s[1];
    if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'))) return 0;
    if (s[2] != 0 && s[2] != '/' && s[2] != '\\') return 0;
    if (!(GetLogicalDrives() & (1u << ((c | 0x20) - 'a')))) return 0;
    top[0] = L'\\'; top[1] = (wchar_t)c; top[2] = 0;
    attr = GetFileAttributesW(top);
    if (attr != INVALID_FILE_ATTRIBUTES) return 0;      /* \c exists here */
    return c;
}

/* A path argument -> newly allocated UTF-16, with the POSIX locations that
   have a Windows equivalent translated: "/tmp" and "/tmp/..." are the
   temporary directory (%TEMP%), and "/c/..." is drive C: (see
   path_drive_form).  Used for paths only, never for argv or environment
   strings handed to other programs. */
static wchar_t *path_to_w_short(const char *s)
{
    int drv = path_drive_form(s);

    if (drv)
    {
        /* "/c" -> "C:\", "/c/x" -> "C:/x" */
        wchar_t *rest = u8_to_w(s[2] ? s + 2 : "\\"), *w;
        size_t rl;

        if (!rest) return NULL;
        rl = wcslen(rest);
        if (!(w = (wchar_t *)malloc((2 + rl + 1) * sizeof(wchar_t)))) { free(rest); errno = ENOMEM; return NULL; }
        w[0] = (wchar_t)(drv & ~0x20);
        w[1] = L':';
        wmemcpy(w + 2, rest, rl + 1);
        free(rest);
        return w;
    }
    if (s && !strncmp(s, "/tmp", 4) && (s[4] == 0 || s[4] == '/' || s[4] == '\\'))
    {
        wchar_t tmp[MAX_PATH + 1], *rest, *w;
        DWORD n = GetTempPathW(MAX_PATH + 1, tmp);
        if (n && n <= MAX_PATH)
        {
            size_t rl;
            while (n > 3 && (tmp[n - 1] == L'\\' || tmp[n - 1] == L'/')) tmp[--n] = 0;
            if (!(rest = u8_to_w(s + 4))) return NULL;
            rl = wcslen(rest);
            if (!(w = (wchar_t *)malloc((n + rl + 1) * sizeof(wchar_t)))) { free(rest); errno = ENOMEM; return NULL; }
            wmemcpy(w, tmp, n);
            wmemcpy(w + n, rest, rl + 1);
            free(rest);
            return w;
        }
    }
    return u8_to_w(s);
}

/* Windows refuses a path of MAX_PATH (260) characters or more -- 248 for a
   directory to be created -- unless it is in the extended-length form
   \\?\C:\dir\file (or \\?\UNC\server\share\...), which must be absolute,
   use backslashes and have no "." or ".." parts.  (The longPathAware
   manifest entry lifts the limit only where the machine's LongPathsEnabled
   policy is also set.)  So a path whose full form is that long is rewritten
   to it here; GetFullPathNameW does the normalizing and has no length limit
   itself.  Device paths (\\.\NUL) and paths already in a verbatim form are
   left alone.  Takes ownership of w. */
#define RPC_LONG_PATH_MIN 248
static wchar_t *path_long_form(wchar_t *w)
{
    DWORD n, m;
    wchar_t *full, *out;
    size_t pre;

    if (!w) return NULL;
    if (w[0] == L'\\' && w[1] == L'\\' && (w[2] == L'?' || w[2] == L'.') && w[3] == L'\\') return w;
    if (!w[0]) return w;
    n = GetFullPathNameW(w, 0, NULL, NULL);          /* includes the NUL */
    if (n < RPC_LONG_PATH_MIN) return w;
    if (!(full = (wchar_t *)malloc(((size_t)n + 1) * sizeof(wchar_t)))) return w;
    m = GetFullPathNameW(w, n + 1, full, NULL);
    if (!m || m > n || (full[0] == L'\\' && full[1] == L'\\' && (full[2] == L'?' || full[2] == L'.') && full[3] == L'\\'))
    {
        free(full);
        return w;
    }
    if (full[0] == L'\\' && full[1] == L'\\')        /* \\server\share\x -> \\?\UNC\server\share\x */
    {
        pre = 8;
        if (!(out = (wchar_t *)malloc((pre + m) * sizeof(wchar_t)))) { free(full); return w; }
        wmemcpy(out, L"\\\\?\\UNC\\", pre);
        wmemcpy(out + pre, full + 2, m - 2 + 1);
    }
    else
    {
        pre = 4;
        if (!(out = (wchar_t *)malloc((pre + m + 1) * sizeof(wchar_t)))) { free(full); return w; }
        wmemcpy(out, L"\\\\?\\", pre);
        wmemcpy(out + pre, full, m + 1);
    }
    free(full);
    free(w);
    return out;
}

static wchar_t *path_to_w(const char *s)
{
    return path_long_form(path_to_w_short(s));
}

/* A path for a library that opens files with the narrow CRT functions in
   the ANSI code page (e.g. an MSVC-built DLL): "/tmp" mapped as above,
   UTF-8 converted to the ANSI code page.  Characters that page lacks
   cannot be named this way.  Newly allocated; NULL with errno on error. */
char *rpc_ansi_path(const char *path)
{
    wchar_t *w = path_to_w_short(path);
    char *s;
    int n;

    if (!w) return NULL;
    n = WideCharToMultiByte(CP_ACP, 0, w, -1, NULL, 0, NULL, NULL);
    if (n <= 0 || !(s = (char *)malloc((size_t)n)))
    {
        free(w);
        errno = n <= 0 ? EINVAL : ENOMEM;
        return NULL;
    }
    WideCharToMultiByte(CP_ACP, 0, w, -1, s, n, NULL, NULL);
    free(w);
    return s;
}

/* The same for a library that takes UTF-16 paths (wchar_t, e.g. ONNX
   Runtime's ORTCHAR_T): "/tmp" mapped as above.  Newly allocated; NULL with
   errno on error. */
wchar_t *rpc_wide_path(const char *path)
{
    return path_to_w_short(path);
}

/* UTF-16 -> newly allocated UTF-8. */
static char *w_to_u8(const wchar_t *w)
{
    int n;
    char *s;

    n = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
    if (n <= 0) { errno = EINVAL; return NULL; }
    s = (char *)malloc((size_t)n);
    if (!s) { errno = ENOMEM; return NULL; }
    WideCharToMultiByte(CP_UTF8, 0, w, -1, s, n, NULL, NULL);
    return s;
}

/* UTF-16 -> UTF-8 into buf.  Returns the length without the NUL, or -1
   with errno ERANGE if it does not fit. */
static int w_to_u8_buf(const wchar_t *w, char *buf, size_t len)
{
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
    if (n <= 0) { errno = EINVAL; return -1; }
    if ((size_t)n > len) { errno = ERANGE; return -1; }
    WideCharToMultiByte(CP_UTF8, 0, w, -1, buf, n, NULL, NULL);
    return n - 1;
}

static void slashify(char *p)    { for (; *p; p++) if (*p == '\\') *p = '/'; }
char *rpc_slashify(char *path)   { if (path) slashify(path); return path; }
static void backslashify(wchar_t *p) { for (; *p; p++) if (*p == L'/') *p = L'\\'; }

static int errno_from_win(DWORD e)
{
    switch (e)
    {
        case ERROR_FILE_NOT_FOUND:
        case ERROR_PATH_NOT_FOUND:
        case ERROR_INVALID_DRIVE:
        case ERROR_BAD_NETPATH:
        case ERROR_BAD_NET_NAME:
        case ERROR_BAD_PATHNAME:
        case ERROR_MOD_NOT_FOUND:
        case ERROR_PROC_NOT_FOUND:     return ENOENT;
        case ERROR_ACCESS_DENIED:
        case ERROR_SHARING_VIOLATION:
        case ERROR_LOCK_VIOLATION:
        case ERROR_NETWORK_ACCESS_DENIED: return EACCES;
        case ERROR_PRIVILEGE_NOT_HELD:  return EPERM;
        case ERROR_ALREADY_EXISTS:
        case ERROR_FILE_EXISTS:         return EEXIST;
        case ERROR_DIR_NOT_EMPTY:       return ENOTEMPTY;
        case ERROR_DIRECTORY:           return ENOTDIR;
        case ERROR_NOT_ENOUGH_MEMORY:
        case ERROR_OUTOFMEMORY:
        case ERROR_COMMITMENT_LIMIT:    return ENOMEM;
        case ERROR_INVALID_HANDLE:      return EBADF;
        case ERROR_BROKEN_PIPE:
        case ERROR_NO_DATA:
        case ERROR_PIPE_NOT_CONNECTED:  return EPIPE;
        case ERROR_DISK_FULL:
        case ERROR_HANDLE_DISK_FULL:    return ENOSPC;
        case ERROR_NOT_SAME_DEVICE:     return EXDEV;
        case ERROR_BAD_EXE_FORMAT:
        case ERROR_EXE_MACHINE_TYPE_MISMATCH: return ENOEXEC;
        case ERROR_TOO_MANY_OPEN_FILES: return EMFILE;
        case ERROR_NOT_SUPPORTED:
        case ERROR_CALL_NOT_IMPLEMENTED: return ENOSYS;
        case ERROR_FILENAME_EXCED_RANGE: return ENAMETOOLONG;
        case ERROR_WAIT_NO_CHILDREN:    return ECHILD;
        case ERROR_INVALID_PARAMETER:
        case ERROR_INVALID_NAME:        return EINVAL;
        case ERROR_WRITE_PROTECT:       return EROFS;
        case ERROR_NEGATIVE_SEEK:       return EINVAL;
        default:                        return EIO;
    }
}

static int fail_win(void) { errno = errno_from_win(GetLastError()); return -1; }

/* "path not found" covers two POSIX errors: a missing directory (ENOENT)
   and a path that runs through something that is not a directory, e.g.
   "file.txt/x" (ENOTDIR).  Find which by looking at the nearest existing
   ancestor of w. */
static int enoent_or_enotdir(const wchar_t *w)
{
    size_t n = wcslen(w);
    wchar_t *p = (wchar_t *)malloc((n + 1) * sizeof(wchar_t));
    int r = ENOENT;

    if (!p) return ENOENT;
    wmemcpy(p, w, n + 1);
    while (n > 0)
    {
        DWORD attr;
        /* drop the last component */
        while (n > 0 && (p[n - 1] == L'/' || p[n - 1] == L'\\')) n--;
        while (n > 0 && p[n - 1] != L'/' && p[n - 1] != L'\\') n--;
        while (n > 1 && (p[n - 1] == L'/' || p[n - 1] == L'\\') && p[n - 2] != L':') n--;
        if (n == 0) break;
        p[n] = 0;
        attr = GetFileAttributesW(p);
        if (attr != INVALID_FILE_ATTRIBUTES)
        {
            if (!(attr & FILE_ATTRIBUTE_DIRECTORY)) r = ENOTDIR;
            break;
        }
        if (n <= 3) break;                           /* "C:\" or shorter */
    }
    free(p);
    return r;
}

/* 1 if both names are the same file (volume serial and file index) */
static int rpc_same_file_w(const wchar_t *a, const wchar_t *b)
{
    BY_HANDLE_FILE_INFORMATION ia, ib;
    HANDLE ha, hb;
    int same = 0;

    ha = CreateFileW(a, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                     NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    if (ha == INVALID_HANDLE_VALUE) return 0;
    hb = CreateFileW(b, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                     NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    if (hb != INVALID_HANDLE_VALUE)
    {
        same = GetFileInformationByHandle(ha, &ia) && GetFileInformationByHandle(hb, &ib) &&
               ia.dwVolumeSerialNumber == ib.dwVolumeSerialNumber &&
               ia.nFileIndexHigh == ib.nFileIndexHigh && ia.nFileIndexLow == ib.nFileIndexLow;
        CloseHandle(hb);
    }
    CloseHandle(ha);
    return same;
}

/* rename() with POSIX semantics (FileRenameInfoEx; Windows 10 1809+, NTFS):
   the target is replaced even if it is open elsewhere or read-only, and the
   switch is atomic.  0 if the system or file system does not do it (the
   caller then falls back to MoveFileEx). */
#ifndef FILE_RENAME_FLAG_REPLACE_IF_EXISTS
#define FILE_RENAME_FLAG_REPLACE_IF_EXISTS              0x00000001
#define FILE_RENAME_FLAG_POSIX_SEMANTICS                0x00000002
#endif
#ifndef FILE_RENAME_FLAG_IGNORE_READONLY_ATTRIBUTE
#define FILE_RENAME_FLAG_IGNORE_READONLY_ATTRIBUTE      0x00000040
#endif
static int posix_rename(const wchar_t *from, const wchar_t *to)
{
    /* FILE_RENAME_INFO with its union's Flags member (the Ex form) */
    struct rp_rename_info { DWORD Flags; HANDLE RootDirectory; DWORD FileNameLength; WCHAR FileName[1]; } *ri;
    wchar_t *full;
    DWORD n, m;
    size_t bytes, sz;
    HANDLE h;
    BOOL ok;

    /* the target must be a full path; the \\?\ form is accepted as is */
    n = GetFullPathNameW(to, 0, NULL, NULL);
    if (!n || !(full = (wchar_t *)malloc(((size_t)n + 1) * sizeof(wchar_t)))) return 0;
    m = GetFullPathNameW(to, n + 1, full, NULL);
    if (!m || m > n) { free(full); return 0; }
    bytes = (size_t)m * sizeof(wchar_t);
    sz = offsetof(struct rp_rename_info, FileName) + bytes + sizeof(wchar_t);
    if (!(ri = (struct rp_rename_info *)calloc(1, sz))) { free(full); return 0; }
    ri->Flags = FILE_RENAME_FLAG_REPLACE_IF_EXISTS | FILE_RENAME_FLAG_POSIX_SEMANTICS |
                FILE_RENAME_FLAG_IGNORE_READONLY_ATTRIBUTE;
    ri->FileNameLength = (DWORD)bytes;
    memcpy(ri->FileName, full, bytes);
    free(full);

    h = CreateFileW(from, DELETE | SYNCHRONIZE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    if (h == INVALID_HANDLE_VALUE) { free(ri); return 0; }
    ok = SetFileInformationByHandle(h, (FILE_INFO_BY_HANDLE_CLASS)22 /* FileRenameInfoEx */, ri, (DWORD)sz);
    CloseHandle(h);
    free(ri);
    return ok != 0;
}

static int errno_from_wsa(int e)
{
    switch (e)
    {
        case WSAEWOULDBLOCK:   return EAGAIN;
        case WSAEINTR:         return EINTR;
        case WSAEBADF:
        case WSAENOTSOCK:      return EBADF;
        case WSAEACCES:        return EACCES;
        case WSAEFAULT:        return EFAULT;
        case WSAEINVAL:        return EINVAL;
        case WSAEMFILE:        return EMFILE;
        case WSAEINPROGRESS:   return EINPROGRESS;
        case WSAEALREADY:      return EALREADY;
        case WSAEMSGSIZE:      return EMSGSIZE;
        case WSAEPROTOTYPE:    return EPROTOTYPE;
        case WSAENOPROTOOPT:   return ENOPROTOOPT;
        case WSAEPROTONOSUPPORT: return EPROTONOSUPPORT;
        case WSAEOPNOTSUPP:    return EOPNOTSUPP;
        case WSAEAFNOSUPPORT:  return EAFNOSUPPORT;
        case WSAEADDRINUSE:    return EADDRINUSE;
        case WSAEADDRNOTAVAIL: return EADDRNOTAVAIL;
        case WSAENETDOWN:      return ENETDOWN;
        case WSAENETUNREACH:   return ENETUNREACH;
        case WSAENETRESET:     return ENETRESET;
        case WSAECONNABORTED:  return ECONNABORTED;
        case WSAECONNRESET:    return ECONNRESET;
        case WSAENOBUFS:       return ENOBUFS;
        case WSAEISCONN:       return EISCONN;
        case WSAENOTCONN:      return ENOTCONN;
        case WSAESHUTDOWN:     return EPIPE;
        case WSAETIMEDOUT:     return ETIMEDOUT;
        case WSAECONNREFUSED:  return ECONNREFUSED;
        case WSAEHOSTUNREACH:  return EHOSTUNREACH;
        case WSAENAMETOOLONG:  return ENAMETOOLONG;
        default:               return EIO;
    }
}

static int fail_wsa(void) { errno = errno_from_wsa(WSAGetLastError()); return -1; }

/* A growable UTF-16 buffer, used to build command lines and env blocks. */
typedef struct { wchar_t *p; size_t len, cap; int oom; } wbuf;

static void wb_putn(wbuf *b, const wchar_t *s, size_t n)
{
    if (b->oom) return;
    if (b->len + n + 1 > b->cap)
    {
        size_t cap = b->cap ? b->cap : 256;
        wchar_t *np;
        while (cap < b->len + n + 1) cap *= 2;
        np = (wchar_t *)realloc(b->p, cap * sizeof(wchar_t));
        if (!np) { b->oom = 1; return; }
        b->p = np;
        b->cap = cap;
    }
    memcpy(b->p + b->len, s, n * sizeof(wchar_t));
    b->len += n;
    b->p[b->len] = 0;
}
static void wb_puts(wbuf *b, const wchar_t *s) { wb_putn(b, s, wcslen(s)); }
static void wb_putc(wbuf *b, wchar_t c)        { wb_putn(b, &c, 1); }

/* ======================================================================
 * 2. initialization
 * ====================================================================== */

static UINT saved_cp_in, saved_cp_out;
static int  console_cp_saved;
static SYSTEM_INFO sysinfo;

static void __cdecl ignore_invalid_parameter(const wchar_t *expr, const wchar_t *func,
                                             const wchar_t *file, unsigned int line,
                                             uintptr_t reserved)
{
    (void)expr; (void)func; (void)file; (void)line; (void)reserved;
    /* the CRT call that triggered this then fails with errno set */
}

static void restore_console(void)
{
    if (console_cp_saved)
    {
        SetConsoleCP(saved_cp_in);
        SetConsoleOutputCP(saved_cp_out);
    }
}

static void enable_vt_output(DWORD which)
{
    HANDLE h = GetStdHandle(which);
    DWORD mode;
    if (h && h != INVALID_HANDLE_VALUE && GetConsoleMode(h, &mode))
        SetConsoleMode(h, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
}

static void inherited_pipes(void);

void rpc_init(void)
{
    static LONG done = 0;
    WSADATA wsa;

    if (InterlockedExchange(&done, 1)) return;

    GetSystemInfo(&sysinfo);
    WSAStartup(MAKEWORD(2, 2), &wsa);

    /* POSIX functions report bad arguments through errno; the CRT's
       default is to terminate the process. */
    _set_invalid_parameter_handler(ignore_invalid_parameter);

    /* fill the stdin/stdout/stderr slots before any thread can race */
    rpc_std_slot(0);
    rpc_std_slot(1);
    rpc_std_slot(2);

    /* no CRLF translation anywhere, as on POSIX */
    _set_fmode(_O_BINARY);
    _setmode(0, _O_BINARY);
    _setmode(1, _O_BINARY);
    _setmode(2, _O_BINARY);

    /* an attached console: UTF-8 both ways and ANSI escape sequences */
    if (GetConsoleWindow())
    {
        saved_cp_in = GetConsoleCP();
        saved_cp_out = GetConsoleOutputCP();
        console_cp_saved = 1;
        SetConsoleCP(CP_UTF8);
        SetConsoleOutputCP(CP_UTF8);
        atexit(restore_console);
    }
    enable_vt_output(STD_OUTPUT_HANDLE);
    enable_vt_output(STD_ERROR_HANDLE);

    inherited_pipes();
}

__attribute__((constructor)) static void rpc_constructor(void)
{
    rpc_init();
}

/* ======================================================================
 * 3. file descriptors, sockets, pipes
 * ====================================================================== */

/* Per-socket state, keyed by the SOCKET value.  Sockets created elsewhere
   (libevent's accept(), curl) are not in the table until something sets a
   flag on them; rpc_is_socket() recognizes those by asking Winsock. */
#define SF_NONBLOCK 0x1
#define SF_PIPE     0x2     /* one end of an rpc_pipe() */

typedef struct sockent { SOCKET s; int flags; struct sockent *next; } sockent;

#define SOCK_BUCKETS 256
static sockent *sock_tab[SOCK_BUCKETS];
static SRWLOCK sock_lock = SRWLOCK_INIT;

static unsigned sock_bucket(SOCKET s) { return (unsigned)((s >> 2) % SOCK_BUCKETS); }

static int sock_get(SOCKET s, int *flags)
{
    sockent *e;
    int found = 0;
    AcquireSRWLockShared(&sock_lock);
    for (e = sock_tab[sock_bucket(s)]; e; e = e->next)
        if (e->s == s) { if (flags) *flags = e->flags; found = 1; break; }
    ReleaseSRWLockShared(&sock_lock);
    return found;
}

static void sock_set(SOCKET s, int flags)
{
    sockent *e;
    unsigned b = sock_bucket(s);
    AcquireSRWLockExclusive(&sock_lock);
    for (e = sock_tab[b]; e; e = e->next)
        if (e->s == s) { e->flags = flags; break; }
    if (!e && (e = (sockent *)malloc(sizeof(*e))))
    {
        e->s = s;
        e->flags = flags;
        e->next = sock_tab[b];
        sock_tab[b] = e;
    }
    ReleaseSRWLockExclusive(&sock_lock);
}

/* The rpc_pipe() ends a parent passed down (RPC_PIPE_FDS, set by
   rpc_spawn): mark them as pipes here, so that a reset when the parent
   exits reads as EOF, as a pipe's would.  The variable goes, so it does
   not reach this process's own children. */
static void inherited_pipes(void)
{
    wchar_t v[16 + 60 * 12], *p, *end;
    DWORD n = GetEnvironmentVariableW(L"RPC_PIPE_FDS", v, sizeof(v) / sizeof(v[0]));

    if (!n || n >= sizeof(v) / sizeof(v[0])) return;
    for (p = v; *p; p = (*end == L',') ? end + 1 : end)
    {
        long fd = wcstol(p, &end, 10);
        if (end == p) break;
        if (fd > 0 && rpc_is_socket((int)fd)) sock_set((SOCKET)fd, SF_PIPE);
    }
    _wputenv_s(L"RPC_PIPE_FDS", L"");     /* also removes it from the OS block */
}

static void sock_del(SOCKET s)
{
    sockent **pp, *e;
    AcquireSRWLockExclusive(&sock_lock);
    for (pp = &sock_tab[sock_bucket(s)]; (e = *pp); pp = &e->next)
        if (e->s == s) { *pp = e->next; free(e); break; }
    ReleaseSRWLockExclusive(&sock_lock);
}

/* Flags for CRT fds (pipes and consoles opened as fds): only non-blocking
   mode and whether an flock() is held. */
#define CRT_FD_MAX 8192
#define CF_NONBLOCK 0x1
#define CF_LOCKED   0x2
#define CF_RANDOM   0x4     /* /dev/urandom: read() returns random bytes */
static volatile unsigned char crt_flags[CRT_FD_MAX];

static HANDLE crt_handle(int fd)
{
    if (fd < 0) return INVALID_HANDLE_VALUE;
    return (HANDLE)_get_osfhandle(fd);
}

int rpc_is_socket(int fd)
{
    int type, len = sizeof(type), saved = errno, r;

    if (fd < 0) return 0;
    if (sock_get((SOCKET)fd, NULL)) return 1;
    if (crt_handle(fd) != INVALID_HANDLE_VALUE) { errno = saved; return 0; }
    r = getsockopt((SOCKET)fd, SOL_SOCKET, SO_TYPE, (char *)&type, &len) == 0;
    errno = saved;
    return r;
}

intptr_t rpc_fd_handle(int fd)
{
    if (rpc_is_socket(fd)) return (intptr_t)(SOCKET)fd;
    return (intptr_t)crt_handle(fd);
}

static int console_key_pending(HANDLE h);

int rpc_open(const char *path, int flags, ...)
{
    int mode = 0666, acc = flags & O_ACCMODE, fd, crtflags;
    DWORD access, disp, attrs = FILE_FLAG_BACKUP_SEMANTICS;
    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, FALSE };
    BY_HANDLE_FILE_INFORMATION info;
    HANDLE h;
    wchar_t *w;

    if (flags & O_CREAT)
    {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, int);
        va_end(ap);
    }

    if (!path) { errno = EFAULT; return -1; }
    /* POSIX device names */
    if (!strcmp(path, "/dev/urandom") || !strcmp(path, "/dev/random"))
    {
        /* an fd on NUL that rpc_read() fills from the system RNG */
        int rfd = rpc_open("NUL", O_RDONLY);
        if (rfd >= 0 && rfd < CRT_FD_MAX) crt_flags[rfd] |= CF_RANDOM;
        return rfd;
    }
    if (!strcmp(path, "/dev/null")) path = "NUL";
    else if (!strcmp(path, "/dev/tty")) path = (acc == O_RDONLY) ? "CONIN$" : "CONOUT$";

    access = acc == O_WRONLY ? GENERIC_WRITE
           : acc == O_RDWR   ? (GENERIC_READ | GENERIC_WRITE)
           :                   GENERIC_READ;

    if ((flags & O_CREAT) && (flags & O_EXCL)) disp = CREATE_NEW;
    else if ((flags & O_CREAT) && (flags & O_TRUNC)) disp = CREATE_ALWAYS;
    else if (flags & O_CREAT) disp = OPEN_ALWAYS;
    else if (flags & O_TRUNC) disp = TRUNCATE_EXISTING;
    else disp = OPEN_EXISTING;

    if ((flags & O_CREAT) && !(mode & 0200)) attrs |= FILE_ATTRIBUTE_READONLY;
    else attrs |= FILE_ATTRIBUTE_NORMAL;
    if (flags & O_NOFOLLOW) attrs |= FILE_FLAG_OPEN_REPARSE_POINT;
    if (flags & _O_TEMPORARY) attrs |= FILE_FLAG_DELETE_ON_CLOSE;

    if (!(w = path_to_w(path))) return -1;
    /* FILE_SHARE_DELETE lets the file be renamed or unlinked while open,
       as on POSIX. */
    h = CreateFileW(w, access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    &sa, disp, attrs, NULL);
    free(w);
    if (h == INVALID_HANDLE_VALUE) return fail_win();

    if (GetFileType(h) == FILE_TYPE_DISK && GetFileInformationByHandle(h, &info))
    {
        int isdir = (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        if (isdir && acc != O_RDONLY) { CloseHandle(h); errno = EISDIR; return -1; }
        if (!isdir && (flags & O_DIRECTORY)) { CloseHandle(h); errno = ENOTDIR; return -1; }
    }

    crtflags = (acc == O_WRONLY ? _O_WRONLY : acc == O_RDWR ? _O_RDWR : _O_RDONLY)
             | (flags & (_O_APPEND | _O_NOINHERIT))
             | ((flags & (_O_TEXT | _O_WTEXT | _O_U8TEXT | _O_U16TEXT)) ? (flags & _O_TEXT) : _O_BINARY);
    fd = _open_osfhandle((intptr_t)h, crtflags);
    if (fd < 0) { CloseHandle(h); return -1; }
    if (fd < CRT_FD_MAX) crt_flags[fd] = (flags & O_NONBLOCK) ? CF_NONBLOCK : 0;
    return fd;
}

/* 1 if the descriptor is open on a directory */
static int fd_is_directory(int fd)
{
    HANDLE h = crt_handle(fd);
    BY_HANDLE_FILE_INFORMATION bi;
    return h != INVALID_HANDLE_VALUE && GetFileType(h) == FILE_TYPE_DISK &&
           GetFileInformationByHandle(h, &bi) && (bi.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY);
}

ssize_t rpc_read(int fd, void *buf, size_t n)
{
    unsigned cap = n > INT_MAX ? INT_MAX : (unsigned)n;

    if (rpc_is_socket(fd))
    {
        int flags = 0, r = recv((SOCKET)fd, (char *)buf, (int)cap, 0);
        if (r != SOCKET_ERROR) return r;
        /* a pipe whose writer went away is at EOF, even when TCP reports
           the close as a reset */
        if (WSAGetLastError() == WSAECONNRESET && sock_get((SOCKET)fd, &flags) && (flags & SF_PIPE))
            return 0;
        return fail_wsa();
    }

    if (fd >= 0 && fd < CRT_FD_MAX && (crt_flags[fd] & CF_RANDOM))
    {
        if (!BCRYPT_SUCCESS(BCryptGenRandom(NULL, (PUCHAR)buf, cap, BCRYPT_USE_SYSTEM_PREFERRED_RNG)))
        {
            errno = EIO;
            return -1;
        }
        return (ssize_t)cap;
    }

    if (fd >= 0 && fd < CRT_FD_MAX && (crt_flags[fd] & CF_NONBLOCK))
    {
        HANDLE h = crt_handle(fd);
        DWORD type = GetFileType(h), avail = 0, mode;

        if (type == FILE_TYPE_PIPE)
        {
            if (!PeekNamedPipe(h, NULL, 0, NULL, &avail, NULL))
            {
                if (GetLastError() == ERROR_BROKEN_PIPE) return 0;
                return fail_win();
            }
            if (!avail) { errno = EAGAIN; return -1; }
            if (cap > avail) cap = avail;
        }
        else if (type == FILE_TYPE_CHAR && GetConsoleMode(h, &mode))
        {
            if (!console_key_pending(h)) { errno = EAGAIN; return -1; }
        }
    }
    {
        int r = _read(fd, buf, cap);
        if (r <= 0 && cap > 0 && fd_is_directory(fd))
        {
            errno = EISDIR;         /* open() of a directory works; reading it does not */
            return -1;
        }
        return r;
    }
}

ssize_t rpc_write(int fd, const void *buf, size_t n)
{
    unsigned cap = n > INT_MAX ? INT_MAX : (unsigned)n;

    if (rpc_is_socket(fd))
    {
        int r = send((SOCKET)fd, (const char *)buf, (int)cap, 0);
        if (r != SOCKET_ERROR) return r;
        switch (WSAGetLastError())
        {
            case WSAECONNRESET:
            case WSAECONNABORTED:
            case WSAESHUTDOWN:  errno = EPIPE; return -1;
            default:            return fail_wsa();
        }
    }
    return _write(fd, buf, cap);
}

int rpc_close(int fd)
{
    if (fd < 0) { errno = EBADF; return -1; }
    if (rpc_is_socket(fd))
    {
        sock_del((SOCKET)fd);
        if (closesocket((SOCKET)fd) == SOCKET_ERROR) return fail_wsa();
        return 0;
    }
    if (fd < CRT_FD_MAX) crt_flags[fd] = 0;
    return _close(fd);
}

/* A connected AF_UNIX stream pair (Windows 10 1803+).  Preferred over
   loopback TCP: a closed TCP connection holds its port in TIME_WAIT for
   minutes, and ~16000 pipes in that time used up every ephemeral port.
   The socket file gets a name no other process can be handed, and is
   deleted as soon as the pair is connected (the connection does not need
   it).  Returns 0, -1 with errno set, or -2 if AF_UNIX is not available. */
static volatile LONG afunix_state = -1;     /* -1 unknown, 0 unavailable, 1 works */
static volatile LONG afunix_counter;

static int socketpair_unix(SOCKET *pa, SOCKET *pc)
{
    SOCKET l = INVALID_SOCKET, a = INVALID_SOCKET, c = INVALID_SOCKET;
    struct sockaddr_un addr;
    wchar_t tmpw[MAX_PATH + 1], *pathw = NULL;
    char tmp[MAX_PATH * 3];
    int n, e;

    if (afunix_state == 0) return -2;
    if (!GetTempPathW(MAX_PATH + 1, tmpw) || w_to_u8_buf(tmpw, tmp, sizeof(tmp)) < 0) return -2;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    /* Windows takes sun_path as UTF-8 */
    n = snprintf(addr.sun_path, sizeof(addr.sun_path), "%srpc-%lu-%lu-%llx.sock", tmp,
                 (unsigned long)GetCurrentProcessId(), (unsigned long)InterlockedIncrement(&afunix_counter),
                 (unsigned long long)GetTickCount64());
    if (n <= 0 || n >= (int)sizeof(addr.sun_path)) return -2;          /* temp path too long */

    l = WSASocketW(AF_UNIX, SOCK_STREAM, 0, NULL, 0, WSA_FLAG_NO_HANDLE_INHERIT);
    if (l == INVALID_SOCKET)
    {
        InterlockedExchange(&afunix_state, 0);
        return -2;
    }
    InterlockedExchange(&afunix_state, 1);
    if (!(pathw = u8_to_w(addr.sun_path))) { closesocket(l); return -1; }

    if (bind(l, (struct sockaddr *)&addr, sizeof(addr)) == SOCKET_ERROR ||
        listen(l, 1) == SOCKET_ERROR)
        goto fail;
    c = WSASocketW(AF_UNIX, SOCK_STREAM, 0, NULL, 0, WSA_FLAG_NO_HANDLE_INHERIT);
    if (c == INVALID_SOCKET ||
        connect(c, (struct sockaddr *)&addr, sizeof(addr)) == SOCKET_ERROR)
        goto fail;
    /* the file is in the user's own temp directory, and the listener is
       closed straight after this one accept */
    a = accept(l, NULL, NULL);
    if (a == INVALID_SOCKET) goto fail;
    closesocket(l);
    DeleteFileW(pathw);
    free(pathw);
    SetHandleInformation((HANDLE)a, HANDLE_FLAG_INHERIT, 0);
    *pa = a;
    *pc = c;
    return 0;

fail:
    e = WSAGetLastError();
    if (c != INVALID_SOCKET) closesocket(c);
    closesocket(l);
    DeleteFileW(pathw);
    free(pathw);
    errno = errno_from_wsa(e);
    return -1;
}

/* A connected pair of sockets: AF_UNIX where Windows has it, else loopback
   TCP.  The sockets are created without WSA_FLAG_OVERLAPPED so that a child
   process can use one as its stdin/stdout through ReadFile/WriteFile, and
   without inheritance. */
SOCKET rpc_socket(int domain, int type, int protocol)
{
    int nonblock = (type & SOCK_NONBLOCK) != 0;
    SOCKET s;

    /* SOCK_CLOEXEC: not inheriting is what rpc_spawn() does anyway */
    type &= ~(SOCK_CLOEXEC | SOCK_NONBLOCK);
    s = (socket)(domain, type, protocol);
    if (s == INVALID_SOCKET)
    {
        fail_wsa();
        return INVALID_SOCKET;
    }
    if (nonblock)
    {
        u_long nb = 1;
        if (ioctlsocket(s, FIONBIO, &nb) != 0)
        {
            int e = WSAGetLastError();
            closesocket(s);
            errno = errno_from_wsa(e);
            return INVALID_SOCKET;
        }
    }
    return s;
}

static int socketpair_impl(int domain, int type, int protocol, int sv[2], int allow_unix);

int rpc_socketpair(int domain, int type, int protocol, int sv[2])
{
    return socketpair_impl(domain, type, protocol, sv, 1);
}

/* A loopback TCP pair of overlapped sockets, for an end that one thread
   sends on while another is blocked in recv() (the pty relay,
   rpc_pty_spawn).  I/O on a non-overlapped handle is serialized, so there
   the send() would wait until the recv() returned. */
static int socketpair_tcp(int sv[2])
{
    return socketpair_impl(AF_INET, SOCK_STREAM, 0, sv, 0);
}

static int socketpair_impl(int domain, int type, int protocol, int sv[2], int allow_unix)
{
    SOCKET l = INVALID_SOCKET, a = INVALID_SOCKET, c = INVALID_SOCKET;
    struct sockaddr_in addr, local, peer;
    int alen, nonblock = (type & SOCK_NONBLOCK) != 0, tries;
    BOOL yes = TRUE;
    u_long nb = 1;
    /* overlapped (as socket() makes them) unless AF_UNIX may be used: I/O on
       a non-overlapped handle is serialized, so a send() would wait for
       another thread's blocked recv() on the same socket */
    DWORD wsaflags = WSA_FLAG_NO_HANDLE_INHERIT | (allow_unix ? 0 : WSA_FLAG_OVERLAPPED);

    (void)protocol;
    type &= ~(SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (type != SOCK_STREAM) { errno = EOPNOTSUPP; return -1; }
    if (domain != AF_UNIX && domain != AF_INET) { errno = EAFNOSUPPORT; return -1; }
    if (!sv) { errno = EFAULT; return -1; }

    if (allow_unix)
    {
        int r = socketpair_unix(&a, &c);
        if (r == -1) return -1;
        if (r == 0) goto made;
        a = c = INVALID_SOCKET;                  /* -2: fall back to TCP */
    }

    l = WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, NULL, 0, wsaflags);
    if (l == INVALID_SOCKET) return fail_wsa();

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    setsockopt(l, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char *)&yes, sizeof(yes));
    alen = sizeof(addr);
    if (bind(l, (struct sockaddr *)&addr, sizeof(addr)) == SOCKET_ERROR ||
        listen(l, 1) == SOCKET_ERROR ||
        getsockname(l, (struct sockaddr *)&addr, &alen) == SOCKET_ERROR)
        goto fail;

    c = WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, NULL, 0, wsaflags);
    if (c == INVALID_SOCKET) goto fail;
    if (connect(c, (struct sockaddr *)&addr, sizeof(addr)) == SOCKET_ERROR) goto fail;
    alen = sizeof(local);
    if (getsockname(c, (struct sockaddr *)&local, &alen) == SOCKET_ERROR) goto fail;

    /* Accept our own connection; anything else that raced in to the
       listening port is dropped. */
    for (tries = 0; tries < 16; tries++)
    {
        a = accept(l, NULL, NULL);
        if (a == INVALID_SOCKET) goto fail;
        alen = sizeof(peer);
        if (getpeername(a, (struct sockaddr *)&peer, &alen) != SOCKET_ERROR &&
            peer.sin_port == local.sin_port &&
            peer.sin_addr.s_addr == local.sin_addr.s_addr)
            break;
        closesocket(a);
        a = INVALID_SOCKET;
    }
    if (a == INVALID_SOCKET) { WSASetLastError(WSAECONNABORTED); goto fail; }
    closesocket(l);

    SetHandleInformation((HANDLE)a, HANDLE_FLAG_INHERIT, 0);
    setsockopt(a, IPPROTO_TCP, TCP_NODELAY, (const char *)&yes, sizeof(yes));
    setsockopt(c, IPPROTO_TCP, TCP_NODELAY, (const char *)&yes, sizeof(yes));
made:
    if (nonblock)
    {
        ioctlsocket(a, FIONBIO, &nb);
        ioctlsocket(c, FIONBIO, &nb);
    }
    sock_set(a, SF_PIPE | (nonblock ? SF_NONBLOCK : 0));
    sock_set(c, SF_PIPE | (nonblock ? SF_NONBLOCK : 0));

    /* Windows handle values always fit in 32 bits */
    sv[0] = (int)a;
    sv[1] = (int)c;
    return 0;

fail:
    {
        int e = WSAGetLastError();
        if (a != INVALID_SOCKET) closesocket(a);
        if (c != INVALID_SOCKET) closesocket(c);
        if (l != INVALID_SOCKET) closesocket(l);
        errno = errno_from_wsa(e);
        return -1;
    }
}

int rpc_pipe(int fds[2])
{
    return rpc_socketpair(AF_INET, SOCK_STREAM, 0, fds);
}

int rpc_pipe2(int fds[2], int flags)
{
    return rpc_socketpair(AF_INET, SOCK_STREAM | ((flags & O_NONBLOCK) ? SOCK_NONBLOCK : 0), 0, fds);
}

static int set_nonblock(int fd, int on)
{
    if (rpc_is_socket(fd))
    {
        u_long m = on ? 1 : 0;
        int flags = 0;
        if (ioctlsocket((SOCKET)fd, FIONBIO, &m) == SOCKET_ERROR) return fail_wsa();
        sock_get((SOCKET)fd, &flags);
        sock_set((SOCKET)fd, on ? (flags | SF_NONBLOCK) : (flags & ~SF_NONBLOCK));
        return 0;
    }
    if (crt_handle(fd) == INVALID_HANDLE_VALUE) { errno = EBADF; return -1; }
    if (fd < CRT_FD_MAX)
        crt_flags[fd] = on ? (crt_flags[fd] | CF_NONBLOCK) : (crt_flags[fd] & ~CF_NONBLOCK);
    return 0;
}

static int is_nonblock(int fd)
{
    int flags = 0;
    if (sock_get((SOCKET)fd, &flags)) return (flags & SF_NONBLOCK) != 0;
    return fd >= 0 && fd < CRT_FD_MAX && (crt_flags[fd] & CF_NONBLOCK);
}

int rpc_fcntl(int fd, int cmd, ...)
{
    va_list ap;
    int arg, r;

    if (!rpc_is_socket(fd) && crt_handle(fd) == INVALID_HANDLE_VALUE)
    {
        errno = EBADF;
        return -1;
    }

    switch (cmd)
    {
        case F_GETFD:
            /* nothing is inherited implicitly (see rpc_spawn), so every
               descriptor behaves as close-on-exec */
            return FD_CLOEXEC;

        case F_SETFD:
            return 0;

        case F_GETFL:
            return O_RDWR | (is_nonblock(fd) ? O_NONBLOCK : 0);

        case F_SETFL:
            va_start(ap, cmd);
            arg = va_arg(ap, int);
            va_end(ap);
            return set_nonblock(fd, (arg & O_NONBLOCK) != 0);

        case F_DUPFD:
        case F_DUPFD_CLOEXEC:
        {
            int fds[64], n = 0, i;
            va_start(ap, cmd);
            arg = va_arg(ap, int);
            va_end(ap);
            if (rpc_is_socket(fd)) { errno = EINVAL; return -1; }
            /* dup until the CRT hands out a number >= arg */
            r = _dup(fd);
            while (r >= 0 && r < arg && n < 64)
            {
                fds[n++] = r;
                r = _dup(fd);
            }
            for (i = 0; i < n; i++) _close(fds[i]);
            if (r >= 0 && r < arg) { _close(r); errno = EMFILE; return -1; }
            return r;
        }

        default:
            errno = EINVAL;
            return -1;
    }
}

int rpc_dup(int fd)
{
    if (rpc_is_socket(fd)) { errno = EINVAL; return -1; }
    return _dup(fd);
}

int rpc_dup2(int fd, int fd2)
{
    if (rpc_is_socket(fd)) { errno = EINVAL; return -1; }
    if (fd == fd2) return crt_handle(fd) == INVALID_HANDLE_VALUE ? (errno = EBADF, -1) : fd2;
    if (_dup2(fd, fd2) != 0) return -1;
    return fd2;
}

int rpc_isatty(int fd)
{
    DWORD mode;
    if (!rpc_is_socket(fd) && GetConsoleMode(crt_handle(fd), &mode)) return 1;
    errno = ENOTTY;
    return 0;
}

int rpc_fsync(int fd)
{
    if (rpc_is_socket(fd)) { errno = EINVAL; return -1; }
    if (_commit(fd) != 0)
    {
        /* FlushFileBuffers needs write access; a descriptor opened read-only
           (or on a directory) has nothing of its own to flush, and fsync()
           succeeds on it on POSIX */
        if (GetLastError() == ERROR_ACCESS_DENIED && crt_handle(fd) != INVALID_HANDLE_VALUE) return 0;
        return -1;
    }
    return 0;
}

static ssize_t prw(int fd, void *buf, size_t n, long long off, int writing)
{
    HANDLE h = crt_handle(fd);
    OVERLAPPED ov;
    LARGE_INTEGER cur, zero;
    DWORD done = 0, cap = n > 0x7fffffff ? 0x7fffffff : (DWORD)n;
    BOOL ok;

    if (h == INVALID_HANDLE_VALUE) { errno = EBADF; return -1; }
    if (off < 0) { errno = EINVAL; return -1; }
    memset(&ov, 0, sizeof(ov));
    ov.Offset = (DWORD)((unsigned long long)off & 0xffffffff);
    ov.OffsetHigh = (DWORD)((unsigned long long)off >> 32);
    /* a synchronous handle moves its file pointer; put it back */
    zero.QuadPart = 0;
    if (!SetFilePointerEx(h, zero, &cur, FILE_CURRENT)) return fail_win();
    ok = writing ? WriteFile(h, buf, cap, &done, &ov) : ReadFile(h, buf, cap, &done, &ov);
    {
        DWORD e = GetLastError();
        SetFilePointerEx(h, cur, NULL, FILE_BEGIN);
        if (!ok)
        {
            if (!writing && e == ERROR_HANDLE_EOF) return 0;
            errno = errno_from_win(e);
            return -1;
        }
    }
    return (ssize_t)done;
}

ssize_t rpc_pread(int fd, void *buf, size_t n, long long off)        { return prw(fd, buf, n, off, 0); }
ssize_t rpc_pwrite(int fd, const void *buf, size_t n, long long off) { return prw(fd, (void *)buf, n, off, 1); }

int rpc_closefrom(int lowfd)
{
    int fd;
    for (fd = lowfd < 0 ? 0 : lowfd; fd < CRT_FD_MAX; fd++)
        if (crt_handle(fd) != INVALID_HANDLE_VALUE) rpc_close(fd);
    return 0;
}

ssize_t rpc_readv(int fd, const struct iovec *iov, int n)
{
    ssize_t total = 0, r;
    int i;
    for (i = 0; i < n; i++)
    {
        if (!iov[i].iov_len) continue;
        r = rpc_read(fd, iov[i].iov_base, iov[i].iov_len);
        if (r < 0) return total ? total : -1;
        total += r;
        if ((size_t)r < iov[i].iov_len) break;
    }
    return total;
}

ssize_t rpc_writev(int fd, const struct iovec *iov, int n)
{
    ssize_t total = 0, r;
    int i;
    for (i = 0; i < n; i++)
    {
        if (!iov[i].iov_len) continue;
        r = rpc_write(fd, iov[i].iov_base, iov[i].iov_len);
        if (r < 0) return total ? total : -1;
        total += r;
        if ((size_t)r < iov[i].iov_len) break;
    }
    return total;
}

/* ======================================================================
 * 4. poll, ioctl, terminal
 * ====================================================================== */

/* Is there a key press waiting on console input h?  Events that will
   never produce input (mouse, focus, resize, key releases) are discarded
   so they do not wake poll() over and over. */
static int console_key_pending(HANDLE h)
{
    INPUT_RECORD rec[64];
    DWORD n, i;

    for (;;)
    {
        if (!GetNumberOfConsoleInputEvents(h, &n) || n == 0) return 0;
        if (!PeekConsoleInputW(h, rec, 64, &n) || n == 0) return 0;
        for (i = 0; i < n; i++)
            if (rec[i].EventType == KEY_EVENT &&
                rec[i].Event.KeyEvent.bKeyDown &&
                rec[i].Event.KeyEvent.uChar.UnicodeChar)
                return 1;
        ReadConsoleInputW(h, rec, n, &n);
    }
}

/* readiness of a CRT fd (not a socket) */
static short crt_revents(int fd, short events)
{
    HANDLE h = crt_handle(fd);
    short want_in = events & (POLLRDNORM | POLLRDBAND), want_out = events & POLLWRNORM;
    DWORD type, avail, mode;

    if (h == INVALID_HANDLE_VALUE) return POLLNVAL;
    type = GetFileType(h);
    switch (type)
    {
        case FILE_TYPE_PIPE:
            if (!PeekNamedPipe(h, NULL, 0, NULL, &avail, NULL))
            {
                /* a write-only end cannot be peeked: treat as writable */
                if (GetLastError() == ERROR_BROKEN_PIPE) return POLLHUP | want_in;
                return want_out;
            }
            return (avail ? want_in : 0) | want_out;

        case FILE_TYPE_CHAR:
            if (GetNumberOfConsoleInputEvents(h, &avail))       /* console input */
                return (want_in && console_key_pending(h)) ? want_in : 0;
            if (GetConsoleMode(h, &mode)) return want_out;       /* console output */
            return want_in | want_out;                           /* NUL and friends */

        default:                                                 /* disk files */
            return want_in | want_out;
    }
}

int rpc_poll(struct pollfd *fds, nfds_t n, int timeout)
{
    WSAPOLLFD *ws = NULL;
    nfds_t *idx = NULL, i;
    int nsock = 0, nother = 0, ready, r;
    ULONGLONG deadline = timeout > 0 ? GetTickCount64() + (ULONGLONG)timeout : 0;
    unsigned char *issock = NULL;

    if (n)
    {
        ws = (WSAPOLLFD *)malloc(n * sizeof(*ws));
        idx = (nfds_t *)malloc(n * sizeof(*idx));
        issock = (unsigned char *)malloc(n);
        if (!ws || !idx || !issock) { free(ws); free(idx); free(issock); errno = ENOMEM; return -1; }
    }
    for (i = 0; i < n; i++)
    {
        int fd = (int)fds[i].fd;
        issock[i] = fd >= 0 && rpc_is_socket(fd);
        if (fd >= 0 && !issock[i]) nother++;
    }

    for (;;)
    {
        int slice;
        ready = 0;
        nsock = 0;
        for (i = 0; i < n; i++)
        {
            int fd = (int)fds[i].fd;
            fds[i].revents = 0;
            if (fd < 0) continue;
            if (issock[i])
            {
                ws[nsock].fd = (SOCKET)fd;
                /* WSAPoll rejects anything but these in events */
                ws[nsock].events = fds[i].events & (POLLRDNORM | POLLRDBAND | POLLWRNORM);
                ws[nsock].revents = 0;
                idx[nsock++] = i;
            }
            else if ((fds[i].revents = crt_revents(fd, fds[i].events)))
                ready++;
        }

        if (ready) slice = 0;
        else if (timeout == 0) slice = 0;
        else
        {
            long long left = timeout < 0 ? -1 : (long long)(deadline - GetTickCount64());
            if (timeout > 0 && left < 0) left = 0;
            /* CRT fds cannot be waited on together with sockets: look at
               them again every 15ms */
            slice = nother ? (left < 0 || left > 15 ? 15 : (int)left) : (int)left;
        }

        if (nsock)
        {
            r = WSAPoll(ws, (ULONG)nsock, slice);
            if (r == SOCKET_ERROR) { r = fail_wsa(); goto out; }
            for (r = 0; r < nsock; r++)
                if ((fds[idx[r]].revents = ws[r].revents)) ready++;
        }
        else if (!ready && slice != 0)
            Sleep(slice < 0 ? INFINITE : (DWORD)slice);

        if (ready || timeout == 0 || (timeout > 0 && GetTickCount64() >= deadline))
        {
            r = ready;
            goto out;
        }
    }
out:
    free(ws);
    free(idx);
    free(issock);
    return r;
}

static HANDLE console_output_for(int fd, int *must_close)
{
    HANDLE h = crt_handle(fd);
    CONSOLE_SCREEN_BUFFER_INFO csbi;
    *must_close = 0;
    if (h != INVALID_HANDLE_VALUE && GetConsoleScreenBufferInfo(h, &csbi)) return h;
    /* stdin is a console input handle: ask the console's output buffer */
    h = CreateFileW(L"CONOUT$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                    NULL, OPEN_EXISTING, 0, NULL);
    if (h != INVALID_HANDLE_VALUE) *must_close = 1;
    return h;
}

int rpc_ioctl(int fd, unsigned long request, ...)
{
    va_list ap;
    void *arg;

    va_start(ap, request);
    arg = va_arg(ap, void *);
    va_end(ap);

    if (request == TIOCGWINSZ)
    {
        struct winsize *ws = (struct winsize *)arg;
        CONSOLE_SCREEN_BUFFER_INFO csbi;
        int must_close, ok;
        HANDLE h;

        if (rpc_is_socket(fd)) { errno = ENOTTY; return -1; }
        h = console_output_for(fd, &must_close);
        ok = h != INVALID_HANDLE_VALUE && GetConsoleScreenBufferInfo(h, &csbi);
        if (must_close) CloseHandle(h);
        if (!ok) { errno = ENOTTY; return -1; }
        ws->ws_col = (unsigned short)(csbi.srWindow.Right - csbi.srWindow.Left + 1);
        ws->ws_row = (unsigned short)(csbi.srWindow.Bottom - csbi.srWindow.Top + 1);
        ws->ws_xpixel = ws->ws_ypixel = 0;
        return 0;
    }
    if (request == (unsigned long)FIONBIO)
        return set_nonblock(fd, *(int *)arg != 0);
    if (request == (unsigned long)FIONREAD)
    {
        if (rpc_is_socket(fd))
        {
            u_long avail = 0;
            if (ioctlsocket((SOCKET)fd, FIONREAD, &avail) == SOCKET_ERROR) return fail_wsa();
            *(int *)arg = (int)avail;
            return 0;
        }
        else
        {
            DWORD avail = 0;
            if (!PeekNamedPipe(crt_handle(fd), NULL, 0, NULL, &avail, NULL)) { errno = ENOTTY; return -1; }
            *(int *)arg = (int)avail;
            return 0;
        }
    }
    errno = ENOTTY;
    return -1;
}

int rpc_tcgetattr(int fd, struct termios *t)
{
    HANDLE h = crt_handle(fd);
    DWORD mode, nev;

    if (!t) { errno = EFAULT; return -1; }
    if (h == INVALID_HANDLE_VALUE || !GetConsoleMode(h, &mode)) { errno = ENOTTY; return -1; }

    memset(t, 0, sizeof(*t));
    t->rpc_console_mode = mode;
    t->c_iflag = ICRNL | IXON | BRKINT;
    t->c_oflag = OPOST | ONLCR;
    t->c_cflag = CS8 | CREAD;
    if (GetNumberOfConsoleInputEvents(h, &nev))
    {
        if (mode & ENABLE_LINE_INPUT)      t->c_lflag |= ICANON | IEXTEN;
        if (mode & ENABLE_ECHO_INPUT)      t->c_lflag |= ECHO | ECHOE | ECHOK;
        if (mode & ENABLE_PROCESSED_INPUT) t->c_lflag |= ISIG;
    }
    else
        t->c_lflag = ICANON | IEXTEN | ECHO | ECHOE | ECHOK | ISIG;

    t->c_cc[VINTR] = 3;   t->c_cc[VQUIT] = 28;  t->c_cc[VERASE] = 127;
    t->c_cc[VKILL] = 21;  t->c_cc[VEOF] = 4;    t->c_cc[VMIN] = 1;
    t->c_cc[VTIME] = 0;   t->c_cc[VSTART] = 17; t->c_cc[VSTOP] = 19;
    t->c_cc[VSUSP] = 26;
    t->c_ispeed = t->c_ospeed = B38400;
    return 0;
}

int rpc_tcsetattr(int fd, int action, const struct termios *t)
{
    HANDLE h = crt_handle(fd);
    DWORD mode, nev, m;

    if (!t) { errno = EFAULT; return -1; }
    if (h == INVALID_HANDLE_VALUE || !GetConsoleMode(h, &mode)) { errno = ENOTTY; return -1; }
    if (!GetNumberOfConsoleInputEvents(h, &nev)) return 0;   /* output: nothing to change */

    m = mode;
    if (t->c_lflag & ICANON)
    {
        m |= ENABLE_LINE_INPUT;
        m = (m & ~ENABLE_VIRTUAL_TERMINAL_INPUT) |
            (t->rpc_console_mode & ENABLE_VIRTUAL_TERMINAL_INPUT);
    }
    else
        m = (m & ~ENABLE_LINE_INPUT) | ENABLE_VIRTUAL_TERMINAL_INPUT;

    /* the console only echoes in line-input mode */
    if ((t->c_lflag & ECHO) && (m & ENABLE_LINE_INPUT)) m |= ENABLE_ECHO_INPUT;
    else m &= ~ENABLE_ECHO_INPUT;

    if (t->c_lflag & ISIG) m |= ENABLE_PROCESSED_INPUT;
    else m &= ~ENABLE_PROCESSED_INPUT;

    if (action == TCSAFLUSH) FlushConsoleInputBuffer(h);
    if (!SetConsoleMode(h, m)) return fail_win();
    return 0;
}

void rpc_cfmakeraw(struct termios *t)
{
    t->c_iflag &= ~(IGNBRK | BRKINT | PARMRK | ISTRIP | INLCR | IGNCR | ICRNL | IXON);
    t->c_oflag &= ~OPOST;
    t->c_lflag &= ~(ECHO | ECHONL | ICANON | ISIG | IEXTEN);
    t->c_cflag &= ~(CSIZE | PARENB);
    t->c_cflag |= CS8;
    t->c_cc[VMIN] = 1;
    t->c_cc[VTIME] = 0;
}

int rpc_tcflush(int fd, int queue)
{
    HANDLE h = crt_handle(fd);
    DWORD mode;
    if (h == INVALID_HANDLE_VALUE || !GetConsoleMode(h, &mode)) { errno = ENOTTY; return -1; }
    if (queue == TCIFLUSH || queue == TCIOFLUSH) FlushConsoleInputBuffer(h);
    return 0;
}

speed_t rpc_cfgetospeed(const struct termios *t)       { return t->c_ospeed; }
speed_t rpc_cfgetispeed(const struct termios *t)       { return t->c_ispeed; }
int     rpc_cfsetospeed(struct termios *t, speed_t s)  { t->c_ospeed = s; return 0; }
int     rpc_cfsetispeed(struct termios *t, speed_t s)  { t->c_ispeed = s; return 0; }

/* ======================================================================
 * 5. files, paths, directories
 * ====================================================================== */

int rpc_mkdir(const char *path, mode_t mode)
{
    wchar_t *w = path_to_w(path);
    int r = 0;
    (void)mode;
    if (!w) return -1;
    if (!CreateDirectoryW(w, NULL))
    {
        DWORD e = GetLastError();
        /* a drive or share root ("C:/", "D:") is refused with "access
           denied" rather than "already exists": mkdir -p relies on EEXIST */
        if (e != ERROR_ALREADY_EXISTS && GetFileAttributesW(w) != INVALID_FILE_ATTRIBUTES)
            errno = EEXIST;
        else if (e == ERROR_PATH_NOT_FOUND)
            errno = enoent_or_enotdir(w);
        else
            errno = errno_from_win(e);
        r = -1;
    }
    free(w);
    return r;
}

char *rpc_getcwd(char *buf, size_t size)
{
    wchar_t *w = _wgetcwd(NULL, 0);
    char *u;

    if (!w) return NULL;
    u = w_to_u8(w);
    free(w);
    if (!u) return NULL;
    slashify(u);
    /* the drive letter comes back in the case the directory was entered
       with ("cd c:\\src"); every other path this layer returns has it in
       upper case, and scripts compare the two */
    if (u[0] >= 'a' && u[0] <= 'z' && u[1] == ':') u[0] = (char)(u[0] - 32);
    if (!buf)
    {
        if (size && strlen(u) + 1 > size) { free(u); errno = ERANGE; return NULL; }
        return u;
    }
    if (size == 0) { free(u); errno = EINVAL; return NULL; }
    if (strlen(u) + 1 > size) { free(u); errno = ERANGE; return NULL; }
    strcpy(buf, u);
    free(u);
    return buf;
}

/* Copy a "\\?\" path as returned by GetFinalPathNameByHandleW into
   ordinary form: "\\?\C:\x" -> "C:\x", "\\?\UNC\srv\x" -> "\\srv\x". */
static const wchar_t *strip_verbatim(wchar_t *p)
{
    if (!wcsncmp(p, L"\\\\?\\UNC\\", 8)) { p[6] = L'\\'; return p + 6; }
    if (!wcsncmp(p, L"\\\\?\\", 4)) return p + 4;
    return p;
}

char *rpc_realpath(const char *path, char *resolved)
{
    wchar_t *w, full[32768], *final = NULL;
    const wchar_t *use;
    HANDLE h;
    DWORD n;
    char *u;

    if (!path) { errno = EINVAL; return NULL; }
    if (!(w = path_to_w(path))) return NULL;
    n = GetFullPathNameW(w, 32768, full, NULL);
    free(w);
    if (!n || n >= 32768) { fail_win(); return NULL; }
    if (GetFileAttributesW(full) == INVALID_FILE_ATTRIBUTES) { fail_win(); return NULL; }
    use = full;

    /* resolve symlinks and normalize case, as realpath() does */
    h = CreateFileW(full, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                    OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (h != INVALID_HANDLE_VALUE)
    {
        n = GetFinalPathNameByHandleW(h, NULL, 0, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
        if (n && (final = (wchar_t *)malloc((n + 1) * sizeof(wchar_t))) &&
            GetFinalPathNameByHandleW(h, final, n + 1, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS))
            use = strip_verbatim(final);
        CloseHandle(h);
    }

    u = w_to_u8(use);
    free(final);
    if (!u) return NULL;
    slashify(u);
    if (resolved)
    {
        if (strlen(u) + 1 > PATH_MAX) { free(u); errno = ENAMETOOLONG; return NULL; }
        strcpy(resolved, u);
        free(u);
        return resolved;
    }
    return u;
}

int rpc_symlink(const char *target, const char *linkpath)
{
    wchar_t *wt = path_to_w(target), *wl = path_to_w(linkpath), probe[32768];
    DWORD attr, flags = SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE;
    int r;

    if (!wt || !wl) { free(wt); free(wl); return -1; }
    backslashify(wt);
    backslashify(wl);

    /* a link to a directory must say so; a relative target is relative to
       the link's own directory */
    if (wt[0] == L'\\' || (wt[0] && wt[1] == L':'))
        attr = GetFileAttributesW(wt);
    else
    {
        wchar_t *slash;
        wcsncpy(probe, wl, 32767);
        probe[32767] = 0;
        slash = wcsrchr(probe, L'\\');
        if (slash) slash[1] = 0; else probe[0] = 0;
        if (wcslen(probe) + wcslen(wt) < 32767) wcscat(probe, wt);
        attr = GetFileAttributesW(probe);
    }
    if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY))
        flags |= SYMBOLIC_LINK_FLAG_DIRECTORY;

    r = CreateSymbolicLinkW(wl, wt, flags) ? 0 : fail_win();
    free(wt);
    free(wl);
    return r;
}

/* REPARSE_DATA_BUFFER is in the DDK headers, not the SDK */
typedef struct {
    ULONG  ReparseTag;
    USHORT ReparseDataLength;
    USHORT Reserved;
    USHORT SubstituteNameOffset;
    USHORT SubstituteNameLength;
    USHORT PrintNameOffset;
    USHORT PrintNameLength;
    ULONG  Flags;              /* symlinks only */
    WCHAR  PathBuffer[1];
} rpc_reparse_symlink;

ssize_t rpc_readlink(const char *path, char *buf, size_t size)
{
    wchar_t *w = path_to_w(path), *target;
    union { rpc_reparse_symlink r; char raw[MAXIMUM_REPARSE_DATA_BUFFER_SIZE]; } rb;
    HANDLE h;
    DWORD got;
    USHORT off, len;
    WCHAR *names;
    char *u;
    size_t ulen;

    if (!w) return -1;
    h = CreateFileW(w, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                    FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, NULL);
    free(w);
    if (h == INVALID_HANDLE_VALUE) return fail_win();
    if (!DeviceIoControl(h, FSCTL_GET_REPARSE_POINT, NULL, 0, &rb, sizeof(rb), &got, NULL))
    {
        DWORD e = GetLastError();
        CloseHandle(h);
        errno = e == ERROR_NOT_A_REPARSE_POINT ? EINVAL : errno_from_win(e);
        return -1;
    }
    CloseHandle(h);

    if (rb.r.ReparseTag == IO_REPARSE_TAG_SYMLINK)
        names = rb.r.PathBuffer;
    else if (rb.r.ReparseTag == IO_REPARSE_TAG_MOUNT_POINT)
        names = (WCHAR *)&rb.r.Flags;      /* junctions have no Flags field */
    else { errno = EINVAL; return -1; }

    off = rb.r.PrintNameOffset;
    len = rb.r.PrintNameLength;
    if (!len) { off = rb.r.SubstituteNameOffset; len = rb.r.SubstituteNameLength; }
    target = (wchar_t *)calloc(len / sizeof(WCHAR) + 1, sizeof(WCHAR));
    if (!target) { errno = ENOMEM; return -1; }
    memcpy(target, (char *)names + off, len);
    u = w_to_u8(strip_verbatim(target));
    free(target);
    if (!u) return -1;
    slashify(u);
    ulen = strlen(u);
    if (ulen > size) ulen = size;           /* readlink truncates silently */
    memcpy(buf, u, ulen);
    free(u);
    return (ssize_t)ulen;
}

int rpc_link(const char *oldpath, const char *newpath)
{
    wchar_t *wo = path_to_w(oldpath), *wn = path_to_w(newpath);
    int r;
    if (!wo || !wn) { free(wo); free(wn); return -1; }
    r = CreateHardLinkW(wn, wo, NULL) ? 0 : fail_win();
    free(wo);
    free(wn);
    return r;
}

static HANDLE reopen_for_attributes(HANDLE h);

int rpc_fchmod(int fd, mode_t mode)
{
    HANDLE h = crt_handle(fd);
    FILE_BASIC_INFO bi;

    if (h == INVALID_HANDLE_VALUE) { errno = EBADF; return -1; }
    if (!GetFileInformationByHandleEx(h, FileBasicInfo, &bi, sizeof(bi))) return fail_win();
    if (mode & 0200) bi.FileAttributes &= ~FILE_ATTRIBUTE_READONLY;
    else bi.FileAttributes |= FILE_ATTRIBUTE_READONLY;
    if (!bi.FileAttributes) bi.FileAttributes = FILE_ATTRIBUTE_NORMAL;
    if (!SetFileInformationByHandle(h, FileBasicInfo, &bi, sizeof(bi)))
    {
        DWORD e = GetLastError();
        HANDLE h2 = e == ERROR_ACCESS_DENIED ? reopen_for_attributes(h) : INVALID_HANDLE_VALUE;
        BOOL ok;
        if (h2 == INVALID_HANDLE_VALUE) { errno = errno_from_win(e); return -1; }
        ok = SetFileInformationByHandle(h2, FileBasicInfo, &bi, sizeof(bi));
        e = GetLastError();
        CloseHandle(h2);
        if (!ok) { errno = errno_from_win(e); return -1; }
    }
    return 0;
}

/* Ownership is not modelled: there is one user (see section 11). */
int rpc_chown(const char *path, uid_t uid, gid_t gid)
{
    wchar_t *w = path_to_w(path);
    DWORD attr;
    (void)uid; (void)gid;
    if (!w) return -1;
    attr = GetFileAttributesW(w);
    free(w);
    return attr == INVALID_FILE_ATTRIBUTES ? fail_win() : 0;
}

int rpc_fchown(int fd, uid_t uid, gid_t gid)
{
    (void)uid; (void)gid;
    if (crt_handle(fd) == INVALID_HANDLE_VALUE) { errno = EBADF; return -1; }
    return 0;
}

static FILETIME tv_to_filetime(const struct timeval *tv)
{
    /* 100ns ticks since 1601-01-01 */
    unsigned long long t = ((unsigned long long)tv->tv_sec + 11644473600ULL) * 10000000ULL
                         + (unsigned long long)tv->tv_usec * 10ULL;
    FILETIME ft;
    ft.dwLowDateTime = (DWORD)(t & 0xffffffff);
    ft.dwHighDateTime = (DWORD)(t >> 32);
    return ft;
}

/* SetFileTime(), also for a handle opened without FILE_WRITE_ATTRIBUTES
   (see reopen_for_attributes) */
static int set_file_time(HANDLE h, const FILETIME *at, const FILETIME *mt)
{
    DWORD e;
    HANDLE h2;
    BOOL ok;

    if (SetFileTime(h, NULL, at, mt)) return 0;
    e = GetLastError();
    if (e != ERROR_ACCESS_DENIED || (h2 = reopen_for_attributes(h)) == INVALID_HANDLE_VALUE)
    {
        errno = errno_from_win(e);
        return -1;
    }
    ok = SetFileTime(h2, NULL, at, mt);
    e = GetLastError();
    CloseHandle(h2);
    if (!ok) { errno = errno_from_win(e); return -1; }
    return 0;
}

static int set_times(HANDLE h, const struct timeval tv[2])
{
    FILETIME at, mt;
    if (tv) { at = tv_to_filetime(&tv[0]); mt = tv_to_filetime(&tv[1]); }
    else
    {
        GetSystemTimeAsFileTime(&at);
        mt = at;
    }
    return set_file_time(h, &at, &mt);
}

int rpc_utimes(const char *path, const struct timeval tv[2])
{
    wchar_t *w = path_to_w(path);
    HANDLE h;
    int r;
    if (!w) return -1;
    h = CreateFileW(w, FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    free(w);
    if (h == INVALID_HANDLE_VALUE) return fail_win();
    r = set_times(h, tv);
    CloseHandle(h);
    return r;
}

int rpc_utime(const char *path, const struct utimbuf *times)
{
    struct timespec ts[2];
    if (!times)
        return rpc_utimes(path, NULL);
    /* through timespec: its tv_sec is a 64-bit time_t, timeval's a 32-bit
       long that wraps in 2038 */
    ts[0].tv_sec = times->actime;  ts[0].tv_nsec = 0;
    ts[1].tv_sec = times->modtime; ts[1].tv_nsec = 0;
    return rpc_utimensat(AT_FDCWD, path, ts, 0);
}

int rpc_lutimes(const char *path, const struct timeval tv[2])
{
    wchar_t *w = path_to_w(path);
    HANDLE h;
    int r;
    if (!w) return -1;
    /* FILE_FLAG_OPEN_REPARSE_POINT: a symlink's own times, not its target's */
    h = CreateFileW(w, FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    free(w);
    if (h == INVALID_HANDLE_VALUE) return fail_win();
    r = set_times(h, tv);
    CloseHandle(h);
    return r;
}

int rpc_futimes(int fd, const struct timeval tv[2])
{
    HANDLE h = crt_handle(fd);
    if (h == INVALID_HANDLE_VALUE) { errno = EBADF; return -1; }
    return set_times(h, tv);
}

/* 1 for the POSIX device names rpc_open() maps (see there) */
static int posix_device_name(const char *path)
{
    return !strcmp(path, "/dev/null") || !strcmp(path, "/dev/urandom") ||
           !strcmp(path, "/dev/random") || !strcmp(path, "/dev/tty");
}

/* The *at() functions with a real directory fd: the directory's path joined
   with the relative path.  Newly allocated UTF-8; NULL with errno set. */
static char *at_path(int dirfd, const char *path)
{
    HANDLE h = crt_handle(dirfd);
    wchar_t *wd;
    char *d, *out;
    DWORD n, m;
    size_t dl, pl;

    if (h == INVALID_HANDLE_VALUE) { errno = EBADF; return NULL; }
    n = GetFinalPathNameByHandleW(h, NULL, 0, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (!n) { fail_win(); return NULL; }
    if (!(wd = (wchar_t *)malloc(((size_t)n + 1) * sizeof(wchar_t)))) { errno = ENOMEM; return NULL; }
    m = GetFinalPathNameByHandleW(h, wd, n + 1, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (!m || m > n) { free(wd); errno = EIO; return NULL; }
    d = w_to_u8(wd);            /* keeps the \\?\ form, which path_to_w() passes through */
    free(wd);
    if (!d) return NULL;
    dl = strlen(d);
    pl = strlen(path);
    if (!(out = (char *)malloc(dl + pl + 2))) { free(d); errno = ENOMEM; return NULL; }
    memcpy(out, d, dl);
    out[dl] = '\\';
    memcpy(out + dl + 1, path, pl + 1);
    /* a verbatim path takes no forward slashes */
    { char *q; for (q = out + dl + 1; *q; q++) if (*q == '/') *q = '\\'; }
    free(d);
    return out;
}

/* A handle that may change the attributes and times of the file behind h
   (FILE_WRITE_ATTRIBUTES).  fchmod() and futimens() work on a descriptor
   opened read-only on POSIX; here such a handle lacks the right, so the
   file is reopened through it.  INVALID_HANDLE_VALUE if that fails. */
static HANDLE reopen_for_attributes(HANDLE h)
{
    return ReOpenFile(h, FILE_WRITE_ATTRIBUTES | FILE_READ_ATTRIBUTES,
                      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, FILE_FLAG_BACKUP_SEMANTICS);
}

static int path_is_absolute(const char *p)
{
    return p[0] == '/' || p[0] == '\\' || (p[0] && p[1] == ':');
}

static FILETIME ts_to_filetime(const struct timespec *ts)
{
    unsigned long long t = ((unsigned long long)ts->tv_sec + 11644473600ULL) * 10000000ULL
                         + (unsigned long long)ts->tv_nsec / 100ULL;
    FILETIME ft;
    ft.dwLowDateTime = (DWORD)(t & 0xffffffff);
    ft.dwHighDateTime = (DWORD)(t >> 32);
    return ft;
}

static int set_times_ts(HANDLE h, const struct timespec ts[2])
{
    FILETIME now, ft[2], *p[2] = { NULL, NULL };
    int i;
    GetSystemTimeAsFileTime(&now);
    for (i = 0; i < 2; i++)
    {
        if (!ts || ts[i].tv_nsec == UTIME_NOW) { ft[i] = now; p[i] = &ft[i]; }
        else if (ts[i].tv_nsec != UTIME_OMIT) { ft[i] = ts_to_filetime(&ts[i]); p[i] = &ft[i]; }
    }
    return set_file_time(h, p[0], p[1]);
}

int rpc_utimensat(int dirfd, const char *path, const struct timespec ts[2], int flags)
{
    wchar_t *w;
    HANDLE h;
    int r;

    if (!path) { errno = EFAULT; return -1; }
    if (dirfd != AT_FDCWD && !path_is_absolute(path))
    {
        char *full = at_path(dirfd, path);
        if (!full) return -1;
        w = path_to_w(full);
        free(full);
    }
    else
        w = path_to_w(path);
    if (!w) return -1;
    h = CreateFileW(w, FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                    OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS |
                    ((flags & AT_SYMLINK_NOFOLLOW) ? FILE_FLAG_OPEN_REPARSE_POINT : 0), NULL);
    free(w);
    if (h == INVALID_HANDLE_VALUE) return fail_win();
    r = set_times_ts(h, ts);
    CloseHandle(h);
    return r;
}

int rpc_futimens(int fd, const struct timespec ts[2])
{
    HANDLE h = crt_handle(fd);
    if (h == INVALID_HANDLE_VALUE) { errno = EBADF; return -1; }
    return set_times_ts(h, ts);
}

int rpc_faccessat(int dirfd, const char *path, int mode, int flags)
{
    char *full;
    int r;
    (void)flags;
    if (!path) { errno = EFAULT; return -1; }
    if (dirfd == AT_FDCWD || path_is_absolute(path)) return rpc_access(path, mode);
    if (!(full = at_path(dirfd, path))) return -1;
    r = rpc_access(full, mode);
    free(full);
    return r;
}

int rpc_flock(int fd, int op)
{
    HANDLE h = crt_handle(fd);
    OVERLAPPED ov;
    DWORD flags = 0;

    if (h == INVALID_HANDLE_VALUE || fd >= CRT_FD_MAX) { errno = EBADF; return -1; }
    memset(&ov, 0, sizeof(ov));
    /* one byte at 2^62: far past any real data, so the lock is advisory */
    ov.OffsetHigh = 0x40000000;

    if (crt_flags[fd] & CF_LOCKED)
    {
        UnlockFileEx(h, 0, 1, 0, &ov);
        crt_flags[fd] &= ~CF_LOCKED;
    }
    if (op & LOCK_UN) return 0;

    if (op & LOCK_EX) flags |= LOCKFILE_EXCLUSIVE_LOCK;
    else if (!(op & LOCK_SH)) { errno = EINVAL; return -1; }
    if (op & LOCK_NB) flags |= LOCKFILE_FAIL_IMMEDIATELY;

    if (!LockFileEx(h, flags, 0, 1, 0, &ov))
    {
        DWORD e = GetLastError();
        BY_HANDLE_FILE_INFORMATION bi;
        if (e == ERROR_LOCK_VIOLATION || e == ERROR_IO_PENDING)
        {
            errno = EWOULDBLOCK;
            return -1;
        }
        /* Only disk files take byte-range locks.  flock() succeeds on a pipe,
           a device or a directory on POSIX, and nothing else can be locking
           those here, so report the lock as held. */
        if (GetFileType(h) != FILE_TYPE_DISK ||
            (GetFileInformationByHandle(h, &bi) && (bi.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)))
            return 0;
        errno = errno_from_win(e);
        return -1;
    }
    crt_flags[fd] |= CF_LOCKED;
    return 0;
}

int rpc_mkfifo(const char *path, mode_t mode)
{
    (void)path; (void)mode;
    errno = ENOSYS;
    return -1;
}

/* fopen("/dev/urandom"): rpc_open()'s descriptor only yields random bytes
   through rpc_read(), and a stdio stream reads with the C runtime's own
   _read().  So the stream is the read end of a pipe that a thread keeps
   full of random bytes; the thread ends when the stream is closed. */
static DWORD WINAPI random_feeder(LPVOID arg)
{
    HANDLE w = (HANDLE)arg;
    unsigned char buf[4096];
    DWORD n;

    for (;;)
    {
        if (!BCRYPT_SUCCESS(BCryptGenRandom(NULL, buf, sizeof(buf), BCRYPT_USE_SYSTEM_PREFERRED_RNG))) break;
        if (!WriteFile(w, buf, sizeof(buf), &n, NULL)) break;      /* reader closed */
    }
    CloseHandle(w);
    return 0;
}

static FILE *random_stream(void)
{
    HANDLE r, w, t;
    int fd;
    FILE *fp;

    if (!CreatePipe(&r, &w, NULL, 4096)) { fail_win(); return NULL; }
    if (!(t = CreateThread(NULL, 64 * 1024, random_feeder, w, 0, NULL)))
    {
        fail_win();
        CloseHandle(r);
        CloseHandle(w);
        return NULL;
    }
    CloseHandle(t);
    if ((fd = _open_osfhandle((intptr_t)r, _O_RDONLY | _O_BINARY)) < 0)
    {
        CloseHandle(r);                 /* the feeder's next write fails and it exits */
        errno = EMFILE;
        return NULL;
    }
    if (!(fp = _fdopen(fd, "rb")))
    {
        int e = errno;
        _close(fd);
        errno = e;
        return NULL;
    }
    return fp;
}

FILE *rpc_fopen(const char *path, const char *mode)
{
    int flags, fd;
    char m[8];
    size_t n = 0;
    const char *p;
    FILE *fp;

    if (!path || !mode) { errno = EINVAL; return NULL; }
    if (mode[0] == 'r' && !strchr(mode, '+') &&
        (!strcmp(path, "/dev/urandom") || !strcmp(path, "/dev/random")))
        return random_stream();
    switch (mode[0])
    {
        case 'r': flags = O_RDONLY; break;
        case 'w': flags = O_WRONLY | O_CREAT | O_TRUNC; break;
        case 'a': flags = O_WRONLY | O_CREAT | O_APPEND; break;
        default:  errno = EINVAL; return NULL;
    }
    /* the mode handed to _fdopen(): no 'x' or 'e', always binary */
    m[n++] = mode[0];
    for (p = mode + 1; *p; p++)
    {
        if (*p == '+')
        {
            flags = (flags & ~(O_RDONLY | O_WRONLY)) | O_RDWR;
            if (n < sizeof(m) - 2) m[n++] = '+';
        }
        else if (*p == 'x') flags |= O_EXCL;
        else if (*p == 'e') flags |= O_CLOEXEC;
    }
    m[n++] = 'b';
    m[n] = 0;

    if ((fd = rpc_open(path, flags, 0666)) < 0) return NULL;
    if (fd_is_directory(fd))
    {
        /* a stream reads with the C runtime's _read(), which reports end of
           file for a directory; POSIX reports EISDIR on the first read */
        _close(fd);
        errno = EISDIR;
        return NULL;
    }
    if (!(fp = _fdopen(fd, m)))
    {
        int e = errno;
        _close(fd);
        errno = e;
        return NULL;
    }
    return fp;
}

/* mkstemp()/mkdtemp(): fill the trailing XXXXXX of tmpl (in place, so the
   caller sees the name as it wrote it -- "/tmp/..." stays "/tmp/...") and
   create the file/directory, retrying on a collision */
static int fill_template(char *tmpl, char **x)
{
    static const char chars[] =
        "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    size_t len = tmpl ? strlen(tmpl) : 0;
    unsigned char rnd[6];
    int i;

    if (!*x)
    {
        if (len < 6 || strcmp(tmpl + len - 6, "XXXXXX") != 0) { errno = EINVAL; return -1; }
        *x = tmpl + len - 6;
    }
    if (!BCRYPT_SUCCESS(BCryptGenRandom(NULL, rnd, sizeof(rnd), BCRYPT_USE_SYSTEM_PREFERRED_RNG)))
    {
        errno = EIO;
        return -1;
    }
    for (i = 0; i < 6; i++)
        (*x)[i] = chars[rnd[i] % (sizeof(chars) - 1)];
    return 0;
}

int rpc_mkstemp(char *tmpl)
{
    char *x = NULL;
    int tries, fd;

    for (tries = 0; tries < 100; tries++)
    {
        if (fill_template(tmpl, &x) < 0) return -1;
        fd = rpc_open(tmpl, O_RDWR | O_CREAT | O_EXCL | O_BINARY, 0600);
        if (fd >= 0 || errno != EEXIST) return fd;
    }
    errno = EEXIST;
    return -1;
}

char *rpc_mkdtemp(char *tmpl)
{
    char *x = NULL;
    int tries;

    for (tries = 0; tries < 100; tries++)
    {
        if (fill_template(tmpl, &x) < 0) return NULL;
        if (rpc_mkdir(tmpl, 0700) == 0) return tmpl;
        if (errno != EEXIST) return NULL;
    }
    errno = EEXIST;
    return NULL;
}

int rpc_truncate(const char *path, long long length)
{
    wchar_t *w;
    HANDLE h;
    FILE_END_OF_FILE_INFO eof;
    int r;

    if (length < 0) { errno = EINVAL; return -1; }
    if (!(w = path_to_w(path))) return -1;
    h = CreateFileW(w, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE)
    {
        DWORD attr = GetFileAttributesW(w);
        r = fail_win();
        if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY))
            errno = EISDIR;
        free(w);
        return r;
    }
    free(w);
    eof.EndOfFile.QuadPart = length;
    r = SetFileInformationByHandle(h, FileEndOfFileInfo, &eof, sizeof(eof)) ? 0 : fail_win();
    CloseHandle(h);
    return r;
}

/* Delete with POSIX semantics (Windows 10 1709+, NTFS): the name goes at
   once even while the file is open or memory-mapped, as unlink() does on
   POSIX; the data stays until the last handle and mapping close.  An
   ordinary delete refuses a mapped file and only marks an open one. */
#ifndef FILE_DISPOSITION_FLAG_DELETE
#define FILE_DISPOSITION_FLAG_DELETE          0x00000001
#define FILE_DISPOSITION_FLAG_POSIX_SEMANTICS 0x00000002
#endif
static int posix_delete(const wchar_t *w)
{
    struct { DWORD Flags; } info = { FILE_DISPOSITION_FLAG_DELETE | FILE_DISPOSITION_FLAG_POSIX_SEMANTICS };
    HANDLE h = CreateFileW(w, DELETE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    BOOL ok;
    if (h == INVALID_HANDLE_VALUE) return 0;
    ok = SetFileInformationByHandle(h, (FILE_INFO_BY_HANDLE_CLASS)21 /* FileDispositionInfoEx */,
                                    &info, sizeof(info));
    CloseHandle(h);
    return ok != 0;
}

int rpc_unlink(const char *path)
{
    wchar_t *w = path_to_w(path);
    DWORD attr, e;
    int r = 0;

    if (!w) return -1;
    if (!DeleteFileW(w))
    {
        e = GetLastError();
        attr = GetFileAttributesW(w);
        if (e == ERROR_ACCESS_DENIED && attr != INVALID_FILE_ATTRIBUTES &&
            (attr & FILE_ATTRIBUTE_DIRECTORY) && !(attr & FILE_ATTRIBUTE_REPARSE_POINT))
        {
            errno = EISDIR;                         /* as Linux reports it */
            r = -1;
        }
        else if (e == ERROR_ACCESS_DENIED && attr != INVALID_FILE_ATTRIBUTES &&
                 (attr & FILE_ATTRIBUTE_READONLY))
        {
            /* POSIX lets the directory's owner remove a read-only file */
            SetFileAttributesW(w, attr & ~FILE_ATTRIBUTE_READONLY);
            if (!DeleteFileW(w))
            {
                e = GetLastError();
                SetFileAttributesW(w, attr);
                errno = errno_from_win(e);
                r = -1;
            }
        }
        else if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) &&
                 (attr & FILE_ATTRIBUTE_REPARSE_POINT))
        {
            /* a symlink to a directory is removed as a directory */
            r = RemoveDirectoryW(w) ? 0 : fail_win();
        }
        else if ((e == ERROR_ACCESS_DENIED || e == ERROR_SHARING_VIOLATION ||
                  e == ERROR_USER_MAPPED_FILE) && posix_delete(w))
        {
            r = 0;      /* gone from the directory; the data lives on until closed */
        }
        else
        {
            errno = errno_from_win(e);
            r = -1;
        }
    }
    free(w);
    return r;
}

int rpc_rmdir(const char *path)
{
    wchar_t *w = path_to_w(path);
    int r = 0;
    if (!w) return -1;
    if (!RemoveDirectoryW(w))
    {
        DWORD e = GetLastError(), attr = GetFileAttributesW(w);
        if (e == ERROR_ACCESS_DENIED && attr != INVALID_FILE_ATTRIBUTES &&
            (attr & FILE_ATTRIBUTE_DIRECTORY) && (attr & FILE_ATTRIBUTE_READONLY))
        {
            /* a read-only directory (chmod 0555, or one Explorer customized)
               is removable on POSIX; here the attribute blocks it */
            SetFileAttributesW(w, attr & ~FILE_ATTRIBUTE_READONLY);
            if (!RemoveDirectoryW(w))
            {
                e = GetLastError();
                SetFileAttributesW(w, attr);
                errno = errno_from_win(e);
                r = -1;
            }
        }
        else if (e == ERROR_PATH_NOT_FOUND)
        {
            errno = enoent_or_enotdir(w);
            r = -1;
        }
        else
        {
            errno = errno_from_win(e);
            r = -1;
        }
    }
    free(w);
    return r;
}

int rpc_remove(const char *path)
{
    wchar_t *w = path_to_w(path);
    DWORD attr;
    if (!w) return -1;
    attr = GetFileAttributesW(w);
    free(w);
    if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) &&
        !(attr & FILE_ATTRIBUTE_REPARSE_POINT))
        return rpc_rmdir(path);
    return rpc_unlink(path);
}

static time_t filetime_to_time(const FILETIME *ft)
{
    unsigned long long t = ((unsigned long long)ft->dwHighDateTime << 32) | ft->dwLowDateTime;
    return (time_t)((long long)(t / 10000000ULL) - 11644473600LL);
}

_Static_assert(sizeof(struct stat) == sizeof(struct _stat64), "struct stat must be the _stat64 layout");

/* a path for the CRT's wide functions: translated, no trailing separator
   (which they reject) except on a root such as "C:\" */
static wchar_t *crt_path(const char *path)
{
    wchar_t *w = path_to_w(path);
    size_t n;
    if (!w) return NULL;
    n = wcslen(w);
    while (n > 1 && (w[n - 1] == L'/' || w[n - 1] == L'\\') && !(n == 3 && w[1] == L':'))
        w[--n] = 0;
    return w;
}

/* volume serial, file index and link count of a path (following links) */
static int file_identity(const wchar_t *w, BY_HANDLE_FILE_INFORMATION *bi)
{
    HANDLE h = CreateFileW(w, FILE_READ_ATTRIBUTES,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    BOOL ok;
    if (h == INVALID_HANDLE_VALUE) return 0;
    ok = GetFileInformationByHandle(h, bi);
    CloseHandle(h);
    return ok != 0;
}

/* stat(): the C runtime leaves st_ino 0 and st_nlink 1, and st_dev a drive
   number.  Fill them from the file system: st_dev is the volume serial,
   st_nlink the link count, st_ino the 64-bit file index folded into the C
   runtime's 16-bit field (good for noticing a replaced file; to compare
   two files exactly, rpc_same_file()). */
/* the fields the C runtime's stat gets wrong or leaves out, from the file
   system's own record (see rpc_stat) */
static void stat_from_info(struct stat *st, const BY_HANDLE_FILE_INFORMATION *bi)
{
    uint64_t id = ((uint64_t)bi->nFileIndexHigh << 32) | bi->nFileIndexLow;

    st->st_dev = st->st_rdev = (_dev_t)bi->dwVolumeSerialNumber;
    st->st_nlink = (short)(bi->nNumberOfLinks > 32767 ? 32767 : bi->nNumberOfLinks);
    id ^= id >> 32;
    id ^= id >> 16;
    st->st_ino = (_ino_t)(id & 0xffff);
    /* UTC from the FILETIMEs: the C runtime converts through local time,
       and returns -1 for a time before the epoch in local time (1970-01-01
       00:00 UTC itself, west of Greenwich) */
    st->st_atime = filetime_to_time(&bi->ftLastAccessTime);
    st->st_mtime = filetime_to_time(&bi->ftLastWriteTime);
    st->st_ctime = filetime_to_time(&bi->ftCreationTime);
}

/* stat(): the C runtime leaves st_ino 0 and st_nlink 1, and st_dev a drive
   number.  Fill them from the file system: st_dev is the volume serial,
   st_nlink the link count, st_ino the 64-bit file index folded into the C
   runtime's 16-bit field (good for noticing a replaced file; to compare
   two files exactly, rpc_same_file()). */
int rpc_stat(const char *path, struct stat *st)
{
    wchar_t *w;
    int r;
    BY_HANDLE_FILE_INFORMATION bi;

    if (!path || !st) { errno = EFAULT; return -1; }
    if (posix_device_name(path))
    {
        /* the names rpc_open() accepts: a character device, as on POSIX */
        memset(st, 0, sizeof(*st));
        st->st_mode = S_IFCHR | 0666;
        st->st_nlink = 1;
        return 0;
    }
    if (!(w = crt_path(path))) return -1;
    r = _wstat64(w, (struct _stat64 *)st);
    if (r == 0 && file_identity(w, &bi))
        stat_from_info(st, &bi);
    if (r == 0 && !S_ISDIR(st->st_mode))
    {
        /* "file/" names a directory: POSIX refuses it for anything else */
        size_t n = strlen(path);
        if (n > 1 && (path[n - 1] == '/' || path[n - 1] == '\\')) { errno = ENOTDIR; r = -1; }
    }
    else if (r != 0 && errno == ENOENT)
        errno = enoent_or_enotdir(w);
    free(w);
    return r;
}

int rpc_fstat(int fd, struct stat *st)
{
    BY_HANDLE_FILE_INFORMATION bi;
    HANDLE h;
    int r;

    if (!st) { errno = EFAULT; return -1; }
    if (rpc_is_socket(fd))
    {
        memset(st, 0, sizeof(*st));
        st->st_mode = S_IFSOCK | 0666;
        st->st_nlink = 1;
        return 0;
    }
    r = _fstat64(fd, (struct _stat64 *)st);
    if (r == 0 && (h = (HANDLE)_get_osfhandle(fd)) != INVALID_HANDLE_VALUE &&
        GetFileType(h) == FILE_TYPE_DISK && GetFileInformationByHandle(h, &bi))
        stat_from_info(st, &bi);
    return r;
}

int rpc_same_file(const char *a, const char *b)
{
    wchar_t *wa = crt_path(a), *wb = crt_path(b);
    BY_HANDLE_FILE_INFORMATION ia, ib;
    int same = 0;

    if (wa && wb && file_identity(wa, &ia) && file_identity(wb, &ib))
        same = ia.dwVolumeSerialNumber == ib.dwVolumeSerialNumber &&
               ia.nFileIndexHigh == ib.nFileIndexHigh &&
               ia.nFileIndexLow == ib.nFileIndexLow;
    free(wa);
    free(wb);
    return same;
}

int rpc_chmod(const char *path, mode_t mode)
{
    wchar_t *w;
    int r;
    if (!(w = crt_path(path))) return -1;
    r = _wchmod(w, (mode & 0200) ? (_S_IREAD | _S_IWRITE) : _S_IREAD);
    free(w);
    return r;
}

int rpc_chdir(const char *path)
{
    wchar_t *w;
    int r;
    /* not the extended-length form: the process current directory is limited
       to MAX_PATH - 2 characters (unless the machine sets LongPathsEnabled),
       and a \\?\ current directory breaks relative paths under it */
    if (!(w = path_to_w_short(path))) return -1;
    r = _wchdir(w);
    if (r != 0)
    {
        /* the C runtime reports EINVAL for a file, ENOENT under a file */
        DWORD attr = GetFileAttributesW(w);
        if (attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY)) errno = ENOTDIR;
        else if (GetFullPathNameW(w, 0, NULL, NULL) >= MAX_PATH - 1) errno = ENAMETOOLONG;
        else if (attr == INVALID_FILE_ATTRIBUTES && errno == ENOENT) errno = enoent_or_enotdir(w);
    }
    free(w);
    return r;
}

int rpc_lstat(const char *path, struct stat *st)
{
    wchar_t *w;
    WIN32_FIND_DATAW fd;
    HANDLE h;
    size_t len;
    int islink = 0;

    if (!path || !st) { errno = EFAULT; return -1; }
    if (!(w = path_to_w(path))) return -1;
    /* FindFirstFile names the reparse tag; it does not accept a trailing
       separator, and a path ending in one is followed (as on POSIX) */
    len = wcslen(w);
    if (len && w[len - 1] != L'/' && w[len - 1] != L'\\' && !wcspbrk(w, L"*?"))
    {
        h = FindFirstFileW(w, &fd);
        if (h != INVALID_HANDLE_VALUE)
        {
            FindClose(h);
            islink = (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) &&
                     (fd.dwReserved0 == IO_REPARSE_TAG_SYMLINK || fd.dwReserved0 == IO_REPARSE_TAG_MOUNT_POINT);
        }
    }
    free(w);
    if (!islink) return rpc_stat(path, st);

    memset(st, 0, sizeof(*st));
    st->st_mode = S_IFLNK | 0777;
    st->st_nlink = 1;
    st->st_mtime = filetime_to_time(&fd.ftLastWriteTime);
    st->st_atime = filetime_to_time(&fd.ftLastAccessTime);
    st->st_ctime = filetime_to_time(&fd.ftCreationTime);
    {
        char target[PATH_MAX * 3];
        ssize_t n = rpc_readlink(path, target, sizeof(target));
        st->st_size = n > 0 ? n : 0;
    }
    return 0;
}

int rpc_rename(const char *from, const char *to)
{
    wchar_t *wf = path_to_w(from), *wt = path_to_w(to);
    DWORD af, at, e;
    int r = 0, fdir, tdir;

    if (!wf || !wt) { free(wf); free(wt); return -1; }
    af = GetFileAttributesW(wf);
    at = GetFileAttributesW(wt);
    if (af == INVALID_FILE_ATTRIBUTES)
    {
        e = GetLastError();
        errno = e == ERROR_PATH_NOT_FOUND ? enoent_or_enotdir(wf) : errno_from_win(e);
        r = -1;
        goto done;
    }
    /* a symlink to a directory counts as the link (a non-directory), as on POSIX */
    fdir = (af & FILE_ATTRIBUTE_DIRECTORY) && !(af & FILE_ATTRIBUTE_REPARSE_POINT);
    if (at != INVALID_FILE_ATTRIBUTES)
    {
        tdir = (at & FILE_ATTRIBUTE_DIRECTORY) && !(at & FILE_ATTRIBUTE_REPARSE_POINT);
        /* POSIX: a directory replaces only an empty directory, a file only a
           non-directory.  MoveFileEx would let a directory replace a file. */
        if (fdir && !tdir) { errno = ENOTDIR; r = -1; goto done; }
        if (!fdir && tdir) { errno = EISDIR; r = -1; goto done; }
        if (rpc_same_file_w(wf, wt))
        {
            /* the same entry (perhaps a change of letter case only) or two
               links to one file: a plain move, and nothing gets removed */
            if (!MoveFileExW(wf, wt, MOVEFILE_REPLACE_EXISTING)) r = fail_win();
            goto done;
        }
    }

    /* First choice: rename with POSIX semantics (Windows 10 1809+, NTFS),
       which replaces a target that is open or read-only, as rename() does. */
    if (posix_rename(wf, wt)) goto done;

    if (at != INVALID_FILE_ATTRIBUTES)
    {
        if (fdir)
        {
            /* directory over a directory: allowed when the target is empty */
            if (at & FILE_ATTRIBUTE_READONLY) SetFileAttributesW(wt, at & ~FILE_ATTRIBUTE_READONLY);
            if (!RemoveDirectoryW(wt))
            {
                e = GetLastError();
                if (at & FILE_ATTRIBUTE_READONLY) SetFileAttributesW(wt, at);
                errno = e == ERROR_DIR_NOT_EMPTY ? ENOTEMPTY : errno_from_win(e);
                r = -1;
                goto done;
            }
        }
        else if (at & FILE_ATTRIBUTE_READONLY)
            SetFileAttributesW(wt, at & ~FILE_ATTRIBUTE_READONLY);  /* else "access denied" */
    }
    if (!MoveFileExW(wf, wt, MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED))
    {
        e = GetLastError();
        errno = e == ERROR_PATH_NOT_FOUND ? enoent_or_enotdir(wt) : errno_from_win(e);
        r = -1;
    }
done:
    free(wf);
    free(wt);
    return r;
}

int rpc_access(const char *path, int mode)
{
    wchar_t *w;
    int r;
    if (path && posix_device_name(path)) return 0;
    if (!(w = path_to_w(path))) return -1;
    r = _waccess(w, mode & (R_OK | W_OK));
    if (r != 0 && errno == ENOENT) errno = enoent_or_enotdir(w);
    free(w);
    return r;
}

/* --- directories --- */

struct rpc_dir {
    HANDLE           h;
    WIN32_FIND_DATAW fd;
    int              pending;    /* fd holds an entry not yet returned */
    int              done;
    wchar_t         *pattern;
    struct dirent    ent;
};

static int dir_start(DIR *d)
{
    d->h = FindFirstFileExW(d->pattern, FindExInfoBasic, &d->fd, FindExSearchNameMatch,
                            NULL, FIND_FIRST_EX_LARGE_FETCH);
    if (d->h == INVALID_HANDLE_VALUE)
    {
        if (GetLastError() == ERROR_FILE_NOT_FOUND) { d->done = 1; return 0; }  /* empty */
        return fail_win();
    }
    d->pending = 1;
    d->done = 0;
    return 0;
}

DIR *rpc_opendir(const char *path)
{
    wchar_t *w = path_to_w(path);
    size_t len;
    DWORD attr;
    DIR *d;

    if (!w) return NULL;
    attr = GetFileAttributesW(w);
    if (attr == INVALID_FILE_ATTRIBUTES) { free(w); fail_win(); return NULL; }
    if (!(attr & FILE_ATTRIBUTE_DIRECTORY)) { free(w); errno = ENOTDIR; return NULL; }

    d = (DIR *)calloc(1, sizeof(*d));
    len = wcslen(w);
    if (!d || !(d->pattern = (wchar_t *)malloc((len + 3) * sizeof(wchar_t))))
    {
        free(d);
        free(w);
        errno = ENOMEM;
        return NULL;
    }
    wcscpy(d->pattern, w);
    free(w);
    if (len && d->pattern[len - 1] != L'/' && d->pattern[len - 1] != L'\\')
        d->pattern[len++] = L'\\';
    d->pattern[len++] = L'*';
    d->pattern[len] = 0;
    d->h = INVALID_HANDLE_VALUE;
    if (dir_start(d) != 0)
    {
        free(d->pattern);
        free(d);
        return NULL;
    }
    return d;
}

struct dirent *rpc_readdir(DIR *d)
{
    if (!d) { errno = EBADF; return NULL; }
    for (;;)
    {
        if (d->done) return NULL;
        if (!d->pending)
        {
            if (!FindNextFileW(d->h, &d->fd))
            {
                if (GetLastError() != ERROR_NO_MORE_FILES) fail_win();
                d->done = 1;
                return NULL;
            }
        }
        d->pending = 0;
        if (w_to_u8_buf(d->fd.cFileName, d->ent.d_name, sizeof(d->ent.d_name)) < 0)
            continue;       /* cannot happen for a 255-unit name; skip it if it does */
        d->ent.d_ino = 1;
        d->ent.d_off = 0;
        d->ent.d_reclen = (unsigned short)sizeof(struct dirent);
        if ((d->fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) &&
            (d->fd.dwReserved0 == IO_REPARSE_TAG_SYMLINK || d->fd.dwReserved0 == IO_REPARSE_TAG_MOUNT_POINT))
            d->ent.d_type = DT_LNK;
        else
            d->ent.d_type = (d->fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? DT_DIR : DT_REG;
        return &d->ent;
    }
}

int rpc_readdir_r(DIR *d, struct dirent *entry, struct dirent **result)
{
    struct dirent *e;
    int saved = errno;
    errno = 0;
    e = rpc_readdir(d);
    if (!e && errno) { int r = errno; errno = saved; *result = NULL; return r; }
    errno = saved;
    if (e) { memcpy(entry, e, sizeof(*entry)); *result = entry; }
    else *result = NULL;
    return 0;
}

int rpc_closedir(DIR *d)
{
    if (!d) { errno = EBADF; return -1; }
    if (d->h != INVALID_HANDLE_VALUE) FindClose(d->h);
    free(d->pattern);
    free(d);
    return 0;
}

void rpc_rewinddir(DIR *d)
{
    if (!d) return;
    if (d->h != INVALID_HANDLE_VALUE) FindClose(d->h);
    d->h = INVALID_HANDLE_VALUE;
    dir_start(d);
}

int rpc_dirfd(DIR *d)            { (void)d; errno = ENOTSUP; return -1; }
DIR *rpc_fdopendir(int fd)       { (void)fd; errno = ENOTSUP; return NULL; }

int rpc_alphasort(const struct dirent **a, const struct dirent **b)
{
    return strcmp((*a)->d_name, (*b)->d_name);
}

int rpc_scandir(const char *path, struct dirent ***list,
                int (*filter)(const struct dirent *),
                int (*compar)(const struct dirent **, const struct dirent **))
{
    DIR *d = rpc_opendir(path);
    struct dirent *e, **v = NULL, **nv;
    size_t n = 0, cap = 0;

    if (!d) return -1;
    while ((e = rpc_readdir(d)))
    {
        if (filter && !filter(e)) continue;
        if (n == cap)
        {
            cap = cap ? cap * 2 : 32;
            if (!(nv = (struct dirent **)realloc(v, cap * sizeof(*v)))) goto oom;
            v = nv;
        }
        if (!(v[n] = (struct dirent *)malloc(sizeof(struct dirent)))) goto oom;
        memcpy(v[n++], e, sizeof(struct dirent));
    }
    rpc_closedir(d);
    if (compar && n > 1)
        qsort(v, n, sizeof(*v), (int (*)(const void *, const void *))compar);
    *list = v;
    return (int)n;
oom:
    while (n) free(v[--n]);
    free(v);
    rpc_closedir(d);
    errno = ENOMEM;
    return -1;
}

int rpc_statvfs(const char *path, struct statvfs *s)
{
    wchar_t *w = path_to_w(path), root[MAX_PATH + 1];
    ULARGE_INTEGER avail, total, freeb;
    DWORD spc, bps, fc, tc, maxlen = 255, fsflags = 0;

    if (!w) return -1;
    /* GetVolumePathName answers for paths that do not exist; statvfs fails */
    if (GetFileAttributesW(w) == INVALID_FILE_ATTRIBUTES) { free(w); return fail_win(); }
    if (!GetVolumePathNameW(w, root, MAX_PATH + 1)) { free(w); return fail_win(); }
    free(w);
    if (!GetDiskFreeSpaceExW(root, &avail, &total, &freeb)) return fail_win();
    if (!GetDiskFreeSpaceW(root, &spc, &bps, &fc, &tc)) { spc = 8; bps = 512; }
    GetVolumeInformationW(root, NULL, 0, NULL, &maxlen, &fsflags, NULL, 0);

    memset(s, 0, sizeof(*s));
    s->f_bsize = s->f_frsize = spc * bps;
    if (!s->f_bsize) s->f_bsize = s->f_frsize = 4096;
    s->f_blocks = total.QuadPart / s->f_frsize;
    s->f_bfree = freeb.QuadPart / s->f_frsize;
    s->f_bavail = avail.QuadPart / s->f_frsize;
    s->f_namemax = maxlen;
    s->f_flag = (fsflags & FILE_READ_ONLY_VOLUME) ? ST_RDONLY : 0;
    return 0;
}

/* ======================================================================
 * 6. memory mapping
 * ====================================================================== */

typedef struct mapent { void *addr; void *base; int virtual_alloc; struct mapent *next; } mapent;
static mapent *maps;
static SRWLOCK map_lock = SRWLOCK_INIT;

static DWORD page_protect(int prot, int private_map)
{
    if (prot & PROT_WRITE)
    {
        if (private_map) return (prot & PROT_EXEC) ? PAGE_EXECUTE_WRITECOPY : PAGE_WRITECOPY;
        return (prot & PROT_EXEC) ? PAGE_EXECUTE_READWRITE : PAGE_READWRITE;
    }
    if (prot & PROT_READ) return (prot & PROT_EXEC) ? PAGE_EXECUTE_READ : PAGE_READONLY;
    if (prot & PROT_EXEC) return PAGE_EXECUTE;
    return PAGE_NOACCESS;
}

static void map_add(void *addr, void *base, int va)
{
    mapent *e = (mapent *)malloc(sizeof(*e));
    if (!e) return;
    e->addr = addr;
    e->base = base;
    e->virtual_alloc = va;
    AcquireSRWLockExclusive(&map_lock);
    e->next = maps;
    maps = e;
    ReleaseSRWLockExclusive(&map_lock);
}

void *rpc_mmap(void *addr, size_t len, int prot, int flags, int fd, long long off)
{
    int private_map = (flags & MAP_PRIVATE) != 0;
    void *view = NULL, *result;
    HANDLE map;

    if (!len || off < 0 || (off % sysinfo.dwPageSize)) { errno = EINVAL; return MAP_FAILED; }
    if (!(flags & (MAP_SHARED | MAP_PRIVATE))) { errno = EINVAL; return MAP_FAILED; }
    if (!(flags & MAP_FIXED)) addr = NULL;

    if (flags & MAP_ANONYMOUS)
    {
        if (private_map)
        {
            view = VirtualAlloc(addr, len, MEM_RESERVE | MEM_COMMIT,
                                page_protect(prot & ~PROT_EXEC, 0) == PAGE_NOACCESS ? PAGE_NOACCESS
                                : (prot & PROT_WRITE) ? PAGE_READWRITE : PAGE_READONLY);
            if (!view) { fail_win(); return MAP_FAILED; }
            map_add(view, view, 1);
            return view;
        }
        map = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE,
                                 (DWORD)((unsigned long long)len >> 32), (DWORD)(len & 0xffffffff), NULL);
        if (!map) { fail_win(); return MAP_FAILED; }
        view = MapViewOfFileEx(map, FILE_MAP_WRITE, 0, 0, len, addr);
        CloseHandle(map);
        if (!view) { fail_win(); return MAP_FAILED; }
        result = view;
    }
    else
    {
        HANDLE fh = crt_handle(fd);
        long long aligned = off - (off % (long long)sysinfo.dwAllocationGranularity);
        size_t delta = (size_t)(off - aligned), viewlen = delta + len;
        LARGE_INTEGER fsize;
        DWORD access;

        if (fh == INVALID_HANDLE_VALUE) { errno = EBADF; return MAP_FAILED; }
        if (!GetFileSizeEx(fh, &fsize)) { fail_win(); return MAP_FAILED; }
        if (fsize.QuadPart <= off)
        {
            /* Nothing of the file is in range.  POSIX would map it and
               fault on access; give zeroed read-only memory instead. */
            if ((prot & PROT_WRITE) && !private_map) { errno = ENXIO; return MAP_FAILED; }
            view = VirtualAlloc(NULL, len, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            if (!view) { fail_win(); return MAP_FAILED; }
            map_add(view, view, 1);
            return view;
        }
        /* the view cannot extend past the end of the file */
        if ((long long)viewlen > fsize.QuadPart - aligned)
            viewlen = (size_t)(fsize.QuadPart - aligned);

        map = CreateFileMappingW(fh, NULL, page_protect(prot | PROT_READ, private_map), 0, 0, NULL);
        if (!map) { fail_win(); return MAP_FAILED; }
        access = (prot & PROT_WRITE) ? (private_map ? FILE_MAP_COPY : FILE_MAP_WRITE) : FILE_MAP_READ;
        if (prot & PROT_EXEC) access |= FILE_MAP_EXECUTE;
        view = MapViewOfFileEx(map, access, (DWORD)((unsigned long long)aligned >> 32),
                               (DWORD)(aligned & 0xffffffff), viewlen,
                               addr ? (char *)addr - delta : NULL);
        CloseHandle(map);
        if (!view) { fail_win(); return MAP_FAILED; }
        result = (char *)view + delta;
    }

    if (prot == PROT_NONE)
    {
        DWORD old;
        VirtualProtect(result, len, PAGE_NOACCESS, &old);
    }
    map_add(result, view, 0);
    return result;
}

int rpc_munmap(void *addr, size_t len)
{
    mapent **pp, *e;
    (void)len;
    AcquireSRWLockExclusive(&map_lock);
    for (pp = &maps; (e = *pp); pp = &e->next)
        if (e->addr == addr) { *pp = e->next; break; }
    ReleaseSRWLockExclusive(&map_lock);
    if (!e) { errno = EINVAL; return -1; }
    if (e->virtual_alloc ? !VirtualFree(e->base, 0, MEM_RELEASE) : !UnmapViewOfFile(e->base))
    {
        free(e);
        return fail_win();
    }
    free(e);
    return 0;
}

int rpc_msync(void *addr, size_t len, int flags)
{
    (void)flags;
    return FlushViewOfFile(addr, len) ? 0 : fail_win();
}

int rpc_mprotect(void *addr, size_t len, int prot)
{
    DWORD old;
    return VirtualProtect(addr, len, page_protect(prot, 0), &old) ? 0 : fail_win();
}

int rpc_madvise(void *addr, size_t len, int advice) { (void)addr; (void)len; (void)advice; return 0; }
int rpc_mlock(const void *addr, size_t len)   { return VirtualLock((LPVOID)addr, len) ? 0 : fail_win(); }
int rpc_munlock(const void *addr, size_t len) { return VirtualUnlock((LPVOID)addr, len) ? 0 : fail_win(); }

/* ======================================================================
 * 7. dynamic loading
 * ====================================================================== */

static __thread char dl_error[600];
static __thread int  dl_error_set;

static void dl_fail(const char *what, const char *name)
{
    DWORD e = GetLastError();
    char msg[400];
    DWORD n = FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, NULL, e,
                             MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT), msg, sizeof(msg), NULL);
    while (n && (msg[n - 1] == '\r' || msg[n - 1] == '\n' || msg[n - 1] == '.')) msg[--n] = 0;
    if (!n) snprintf(msg, sizeof(msg), "error %lu", (unsigned long)e);
    snprintf(dl_error, sizeof(dl_error), "%s %s: %s", what, name ? name : "(null)", msg);
    dl_error_set = 1;
}

void *rpc_dlopen(const char *file, int mode)
{
    wchar_t *w;
    HMODULE h;

    if (!file) return GetModuleHandleW(NULL);
    if (!(w = path_to_w(file))) { SetLastError(ERROR_INVALID_NAME); dl_fail("dlopen", file); return NULL; }
    backslashify(w);
    {
        /* A file name with no extension gets ".dll" appended by the loader
           (so a module extracted to a temporary name was never found); a
           trailing dot tells it the name is complete. */
        wchar_t *base = wcsrchr(w, L'\\');
        base = base ? base + 1 : w;
        /* (a full path only: a bare library name still means name.dll) */
        if (*base && !wcschr(base, L'.') && (w[0] == L'\\' || (w[0] && w[1] == L':')))
        {
            size_t n = wcslen(w);
            wchar_t *w2 = (wchar_t *)realloc(w, (n + 2) * sizeof(wchar_t));
            if (w2) { w = w2; w[n] = L'.'; w[n + 1] = 0; }
        }
    }
    if (mode & RTLD_NOLOAD)
        h = GetModuleHandleW(w);
    else if (w[0] == L'\\' || (w[0] && w[1] == L':'))
        /* an absolute path: look for its own dependencies next to it,
           like an $ORIGIN rpath */
    {
        h = LoadLibraryExW(w, NULL, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
        /* Those flags leave PATH out.  A dependency installed separately
           and found through PATH (GraphicsMagick's DLLs for
           rampart-graphicsmagick, as the dynamic linker's search path finds
           them on Linux) needs the standard search; it still looks in the
           module's own directory first. */
        if (!h && GetLastError() == ERROR_MOD_NOT_FOUND)
            h = LoadLibraryExW(w, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
    }
    else
        h = LoadLibraryW(w);
    free(w);
    if (!h) dl_fail("dlopen", file);
    return (void *)h;
}

void *rpc_dlsym(void *handle, const char *name)
{
    FARPROC p = NULL;

    if (handle == RTLD_NEXT)
    {
        SetLastError(ERROR_NOT_SUPPORTED);
        dl_fail("dlsym (RTLD_NEXT)", name);
        return NULL;
    }
    if (handle == RTLD_DEFAULT)
    {
        HMODULE mods[1024];
        DWORD need = 0, i;
        if ((p = GetProcAddress(GetModuleHandleW(NULL), name))) return (void *)p;
        if (EnumProcessModules(GetCurrentProcess(), mods, sizeof(mods), &need))
        {
            if (need > sizeof(mods)) need = sizeof(mods);
            for (i = 0; i < need / sizeof(HMODULE); i++)
                if ((p = GetProcAddress(mods[i], name))) return (void *)p;
        }
        SetLastError(ERROR_PROC_NOT_FOUND);
    }
    else
        p = GetProcAddress((HMODULE)handle, name);
    if (!p) dl_fail("dlsym", name);
    return (void *)p;
}

int rpc_dlclose(void *handle)
{
    if (!handle || handle == (void *)GetModuleHandleW(NULL)) return 0;
    if (!FreeLibrary((HMODULE)handle)) { dl_fail("dlclose", ""); return -1; }
    return 0;
}

char *rpc_dlerror(void)
{
    if (!dl_error_set) return NULL;
    dl_error_set = 0;
    return dl_error;
}

int rpc_dladdr(const void *addr, Dl_info *info)
{
    static __thread char fname[MAX_PATH * 3];
    wchar_t wname[MAX_PATH];
    HMODULE h;

    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                            GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)addr, &h))
        return 0;
    if (!GetModuleFileNameW(h, wname, MAX_PATH) || w_to_u8_buf(wname, fname, sizeof(fname)) < 0)
        return 0;
    slashify(fname);
    info->dli_fname = fname;
    info->dli_fbase = (void *)h;
    info->dli_sname = NULL;
    info->dli_saddr = NULL;
    return 1;
}

/* ======================================================================
 * 8. signals
 * ====================================================================== */

typedef void (*sighandler_fn)(int);

static struct sigaction sig_act[RPC_NSIG];
static SRWLOCK sig_lock = SRWLOCK_INIT;
static sigset_t proc_mask;

static int crt_signal(int sig)
{
    return sig == SIGINT || sig == SIGILL || sig == SIGFPE || sig == SIGSEGV ||
           sig == SIGTERM || sig == SIGBREAK || sig == SIGABRT;
}

/* The CRT resets a handler to SIG_DFL before calling it (SysV
   semantics); re-arm it unless SA_RESETHAND asked for exactly that. */
static void sig_trampoline(int sig)
{
    struct sigaction a;

    AcquireSRWLockShared(&sig_lock);
    a = sig_act[sig];
    ReleaseSRWLockShared(&sig_lock);

    if (!(a.sa_flags & SA_RESETHAND)) (signal)(sig, sig_trampoline);
    else
    {
        AcquireSRWLockExclusive(&sig_lock);
        sig_act[sig].sa_handler = SIG_DFL;
        ReleaseSRWLockExclusive(&sig_lock);
    }

    if (a.sa_flags & SA_SIGINFO)
    {
        siginfo_t si;
        memset(&si, 0, sizeof(si));
        si.si_signo = sig;
        si.si_pid = getpid();
        if (a.sa_sigaction) a.sa_sigaction(sig, &si, NULL);
    }
    else if (a.sa_handler && a.sa_handler != SIG_DFL && a.sa_handler != SIG_IGN)
        a.sa_handler(sig);
}

/* --- signals from another process ---------------------------------------
   Windows has no way to deliver a signal to a process, so kill() can only
   terminate.  Between programs using this layer it can do what POSIX does:
   a process that installs a handler for a signal (or ignores it) owns a
   named event for it, and kill() sets that event when it exists.  A thread
   in the receiver waits on its events and runs the handler -- on that
   thread, as the C runtime runs a Ctrl-C handler.  With no handler there is
   no event, and kill() terminates the process, which is the default action
   of these signals anyway.

   So `kill(pid, SIGUSR1)` reaches a server's log-reopening handler, and
   SIGTERM runs the receiver's own shutdown code instead of ending it
   mid-write.  The event is named for the process and signal; its default
   security lets the same user (and administrators) signal it, as kill()
   permits on POSIX.  It is tried in the Global namespace first, so that a
   service can be signaled from a logon session, then in the session's own. */
static HANDLE sig_event[RPC_NSIG];
static HANDLE sig_wake = NULL, sig_thread = NULL;

static void sig_event_name(wchar_t *buf, size_t n, int global, DWORD pid, int sig)
{
    _snwprintf(buf, n, L"%lsrampart-signal-%lu-%d", global ? L"Global\\" : L"Local\\", (unsigned long)pid, sig);
    buf[n - 1] = 0;
}

static void sig_dispatch(int sig)
{
    struct sigaction a;

    AcquireSRWLockShared(&sig_lock);
    a = sig_act[sig];
    ReleaseSRWLockShared(&sig_lock);
    if (a.sa_flags & SA_RESETHAND)
    {
        AcquireSRWLockExclusive(&sig_lock);
        sig_act[sig].sa_handler = SIG_DFL;
        ReleaseSRWLockExclusive(&sig_lock);
    }
    if (a.sa_flags & SA_SIGINFO)
    {
        siginfo_t si;
        memset(&si, 0, sizeof(si));
        si.si_signo = sig;
        if (a.sa_sigaction) a.sa_sigaction(sig, &si, NULL);
    }
    else if (a.sa_handler == SIG_DFL)
    {
        /* the handler went away after the event was set: the default action */
        if (sig != SIGCHLD && sig != SIGCONT && sig != SIGWINCH && sig != SIGURG)
            ExitProcess(128 + (UINT)sig);
    }
    else if (a.sa_handler && a.sa_handler != SIG_IGN)
        a.sa_handler(sig);
}

static DWORD WINAPI sig_watcher(LPVOID arg)
{
    (void)arg;
    for (;;)
    {
        HANDLE list[RPC_NSIG + 1];
        int sigs[RPC_NSIG + 1], n = 1, i;
        DWORD r;

        list[0] = sig_wake;
        AcquireSRWLockShared(&sig_lock);
        for (i = 1; i < RPC_NSIG && n < MAXIMUM_WAIT_OBJECTS; i++)
            if (sig_event[i]) { list[n] = sig_event[i]; sigs[n] = i; n++; }
        ReleaseSRWLockShared(&sig_lock);

        r = WaitForMultipleObjects((DWORD)n, list, FALSE, INFINITE);
        if (r == WAIT_FAILED) { Sleep(50); continue; }      /* a handle was closed under us: rebuild */
        if (r > WAIT_OBJECT_0 && r < WAIT_OBJECT_0 + (DWORD)n)
            sig_dispatch(sigs[r - WAIT_OBJECT_0]);
        /* r == WAIT_OBJECT_0: the set of events changed */
    }
    return 0;
}

/* called with sig_lock held exclusively: have (or drop) the event for sig */
static void sig_listen(int sig, int on)
{
    wchar_t name[96];

    if (sig <= 0 || sig >= RPC_NSIG || sig == SIGKILL || sig == SIGSTOP) return;
    if (on && !sig_event[sig])
    {
        sig_event_name(name, 96, 1, GetCurrentProcessId(), sig);
        sig_event[sig] = CreateEventW(NULL, FALSE, FALSE, name);
        if (!sig_event[sig])
        {
            sig_event_name(name, 96, 0, GetCurrentProcessId(), sig);
            sig_event[sig] = CreateEventW(NULL, FALSE, FALSE, name);
        }
        if (!sig_event[sig]) return;
        if (!sig_wake) sig_wake = CreateEventW(NULL, FALSE, FALSE, NULL);
        if (sig_wake && !sig_thread) sig_thread = CreateThread(NULL, 0, sig_watcher, NULL, 0, NULL);
        if (sig_wake) SetEvent(sig_wake);
    }
    /* Once made, the event stays for the life of the process: the watcher
       may be waiting on it, and a signal that arrives after the handler is
       reset gets the default action from sig_dispatch(). */
    (void)on;
}

/* kill(): 1 if pid has a handler for sig and it was signaled */
static int sig_send(DWORD pid, int sig)
{
    wchar_t name[96];
    HANDLE h;
    int g;

    if (sig <= 0 || sig >= RPC_NSIG || sig == SIGKILL || sig == SIGSTOP) return 0;
    for (g = 1; g >= 0; g--)
    {
        sig_event_name(name, 96, g, pid, sig);
        if ((h = OpenEventW(EVENT_MODIFY_STATE, FALSE, name)) != NULL)
        {
            BOOL ok = SetEvent(h);
            CloseHandle(h);
            if (ok) return 1;
        }
    }
    return 0;
}

int rpc_sigaction(int sig, const struct sigaction *act, struct sigaction *old)
{
    if (sig <= 0 || sig >= RPC_NSIG || ((sig == SIGKILL || sig == SIGSTOP) && act))
    {
        errno = EINVAL;
        return -1;
    }
    AcquireSRWLockExclusive(&sig_lock);
    if (old) *old = sig_act[sig];
    if (act)
    {
        sig_act[sig] = *act;
        /* reachable from other processes while handled or ignored (see above) */
        sig_listen(sig, (act->sa_flags & SA_SIGINFO) ? act->sa_sigaction != NULL : act->sa_handler != SIG_DFL);
    }
    ReleaseSRWLockExclusive(&sig_lock);

    if (act && crt_signal(sig))
    {
        sighandler_fn h = act->sa_handler;
        if (!(act->sa_flags & SA_SIGINFO) && (h == SIG_DFL || h == SIG_IGN))
            (signal)(sig, h);
        else
            (signal)(sig, sig_trampoline);
    }
    return 0;
}

void (*rpc_signal(int sig, void (*handler)(int)))(int)
{
    struct sigaction a, old;
    memset(&a, 0, sizeof(a));
    a.sa_handler = handler;
    a.sa_flags = SA_RESTART;
    if (rpc_sigaction(sig, &a, &old) != 0) return SIG_ERR;
    return (old.sa_flags & SA_SIGINFO) ? SIG_DFL : old.sa_handler;
}

void (*rpc_signal_disposition(int sig))(int)
{
    sighandler_fn h;
    if (sig <= 0 || sig >= RPC_NSIG) return SIG_DFL;
    AcquireSRWLockShared(&sig_lock);
    h = (sig_act[sig].sa_flags & SA_SIGINFO) ? SIG_DFL : sig_act[sig].sa_handler;
    ReleaseSRWLockShared(&sig_lock);
    return h ? h : SIG_DFL;
}

static int sig_flags(int sig)
{
    int f;
    AcquireSRWLockShared(&sig_lock);
    f = sig_act[sig].sa_flags;
    ReleaseSRWLockShared(&sig_lock);
    return f;
}

int rpc_sigemptyset(sigset_t *set)  { *set = 0; return 0; }
int rpc_sigfillset(sigset_t *set)   { *set = (sigset_t)~(sigset_t)0; return 0; }
int rpc_sigaddset(sigset_t *set, int sig)
{
    if (sig <= 0 || sig >= RPC_NSIG) { errno = EINVAL; return -1; }
    *set |= (sigset_t)1 << sig;
    return 0;
}
int rpc_sigdelset(sigset_t *set, int sig)
{
    if (sig <= 0 || sig >= RPC_NSIG) { errno = EINVAL; return -1; }
    *set &= ~((sigset_t)1 << sig);
    return 0;
}
int rpc_sigismember(const sigset_t *set, int sig)
{
    if (sig <= 0 || sig >= RPC_NSIG) { errno = EINVAL; return -1; }
    return (*set >> sig) & 1;
}

/* Signals are never queued, so a mask has nothing to hold back; it is
   recorded so that the old mask reads back as set. */
int rpc_sigprocmask(int how, const sigset_t *set, sigset_t *old)
{
    if (old) *old = proc_mask;
    if (!set) return 0;
    switch (how)
    {
        case SIG_BLOCK:   proc_mask |= *set; break;
        case SIG_UNBLOCK: proc_mask &= ~*set; break;
        case SIG_SETMASK: proc_mask = *set; break;
        default: errno = EINVAL; return -1;
    }
    return 0;
}

int rpc_pthread_sigmask(int how, const sigset_t *set, sigset_t *old)
{
    return rpc_sigprocmask(how, set, old) == 0 ? 0 : errno;
}

unsigned int rpc_alarm(unsigned int seconds)
{
    (void)seconds;
    return 0;
}

/* ======================================================================
 * 9. processes: spawn, wait, kill
 * ====================================================================== */

/* job: the job object the child was started in (NULL if that failed), so
   that everything it started can be found again: see rpc_kill_tree() */
typedef struct proc { pid_t pid; HANDLE h; HANDLE job; int killsig; struct proc *next; } proc;
static proc *procs;
static SRWLOCK proc_lock = SRWLOCK_INIT;
static SRWLOCK spawn_lock = SRWLOCK_INIT;
static HANDLE proc_added_event;      /* wakes waitpid(-1) when a child is added */
static INIT_ONCE proc_once = INIT_ONCE_STATIC_INIT;

static BOOL CALLBACK proc_init(PINIT_ONCE once, PVOID param, PVOID *ctx)
{
    (void)once; (void)param; (void)ctx;
    proc_added_event = CreateEventW(NULL, FALSE, FALSE, NULL);
    return TRUE;
}

/* With SIGCHLD ignored (or SA_NOCLDWAIT), POSIX reaps children itself:
   drop the ones that have exited. */
static void proc_sweep(void)
{
    proc **pp, *e;
    sighandler_fn h = rpc_signal_disposition(SIGCHLD);
    if (h != SIG_IGN && !(sig_flags(SIGCHLD) & SA_NOCLDWAIT)) return;
    AcquireSRWLockExclusive(&proc_lock);
    for (pp = &procs; (e = *pp);)
    {
        if (WaitForSingleObject(e->h, 0) == WAIT_OBJECT_0)
        {
            *pp = e->next;
            CloseHandle(e->h);
            if (e->job) CloseHandle(e->job);
            free(e);
        }
        else pp = &e->next;
    }
    ReleaseSRWLockExclusive(&proc_lock);
}

static void proc_add(pid_t pid, HANDLE h, HANDLE job)
{
    proc *e = (proc *)calloc(1, sizeof(*e));
    InitOnceExecuteOnce(&proc_once, proc_init, NULL, NULL);
    proc_sweep();
    if (!e) { CloseHandle(h); if (job) CloseHandle(job); return; }
    e->pid = pid;
    e->h = h;
    e->job = job;
    AcquireSRWLockExclusive(&proc_lock);
    e->next = procs;
    procs = e;
    ReleaseSRWLockExclusive(&proc_lock);
    SetEvent(proc_added_event);
}

static int status_from_exit(DWORD code, int killsig)
{
    if (killsig) return killsig & 0x7f;
    switch (code)
    {
        case 0xC0000005: /* STATUS_ACCESS_VIOLATION */
        case 0xC00000FD: /* STATUS_STACK_OVERFLOW */      return SIGSEGV;
        case 0xC000008E: /* STATUS_FLOAT_DIVIDE_BY_ZERO */
        case 0xC0000094: /* STATUS_INTEGER_DIVIDE_BY_ZERO */ return SIGFPE;
        case 0xC000001D: /* STATUS_ILLEGAL_INSTRUCTION */ return SIGILL;
        case 0xC0000409: /* STATUS_STACK_BUFFER_OVERRUN (fail-fast, abort) */ return SIGABRT;
        case 0xC000013A: /* STATUS_CONTROL_C_EXIT */      return SIGINT;
        default:
            /* exit(n) keeps the low byte, as on POSIX.  A Windows program's
               status that is not one (an HRESULT or NTSTATUS such as
               0x80131500) but happens to end in a zero byte would read as
               success: report those as failure. */
            if (code > 0xffff && (code & 0xff) == 0) return 255 << 8;
            return (int)((code & 0xff) << 8);
    }
}

pid_t rpc_waitpid(pid_t pid, int *status, int options)
{
    InitOnceExecuteOnce(&proc_once, proc_init, NULL, NULL);
    if (pid == 0 || pid < -1) pid = -1;     /* no process groups: any child */

    for (;;)
    {
        HANDLE hs[MAXIMUM_WAIT_OBJECTS];
        pid_t pids[MAXIMUM_WAIT_OBJECTS];
        DWORD n = 0, r, i, code;
        proc **pp, *e;
        int more = 0;

        /* wait on duplicates, so a concurrent waitpid() that reaps the
           same child cannot close a handle we are waiting on */
        AcquireSRWLockShared(&proc_lock);
        for (e = procs; e; e = e->next)
        {
            if (pid != -1 && e->pid != pid) continue;
            if (n == MAXIMUM_WAIT_OBJECTS - 1) { more = 1; break; }
            if (DuplicateHandle(GetCurrentProcess(), e->h, GetCurrentProcess(), &hs[n],
                                SYNCHRONIZE, FALSE, 0))
                pids[n++] = e->pid;
        }
        ReleaseSRWLockShared(&proc_lock);
        if (!n) { errno = ECHILD; return -1; }

        if (pid == -1) hs[n] = proc_added_event;     /* a new child: look again */
        r = WaitForMultipleObjects(n + (pid == -1), hs,
                                   FALSE, (options & WNOHANG) ? 0 : (more ? 50 : INFINITE));
        for (i = 0; i < n; i++) CloseHandle(hs[i]);

        if (r == WAIT_TIMEOUT)
        {
            if (options & WNOHANG) return 0;
            continue;
        }
        if (r == WAIT_FAILED) return fail_win();
        if (r - WAIT_OBJECT_0 == n) continue;        /* proc_added_event */
        i = r - WAIT_OBJECT_0;

        AcquireSRWLockExclusive(&proc_lock);
        for (pp = &procs; (e = *pp); pp = &e->next)
            if (e->pid == pids[i]) { *pp = e->next; break; }
        ReleaseSRWLockExclusive(&proc_lock);
        if (!e)
        {
            if (pid != -1) { errno = ECHILD; return -1; }  /* reaped by another thread */
            continue;
        }
        if (!GetExitCodeProcess(e->h, &code)) code = 1;
        if (status) *status = status_from_exit(code, e->killsig);
        CloseHandle(e->h);
        if (e->job) CloseHandle(e->job);
        free(e);
        return pids[i];
    }
}

pid_t rpc_wait(int *status) { return rpc_waitpid(-1, status, 0); }

static int default_ignored(int sig)
{
    return sig == SIGCHLD || sig == SIGWINCH || sig == SIGCONT;
}

int rpc_kill(pid_t pid, int sig)
{
    HANDLE h = NULL;
    proc *e;
    int own = 0, closeh = 0;

    if (sig < 0 || sig >= RPC_NSIG) { errno = EINVAL; return -1; }
    if (pid <= 0) { errno = ENOSYS; return -1; }      /* no process groups */

    if (pid == (pid_t)GetCurrentProcessId())
    {
        sighandler_fn hd;
        if (sig == 0) return 0;
        if (crt_signal(sig)) return raise(sig);
        hd = rpc_signal_disposition(sig);
        if (hd == SIG_IGN || (hd == SIG_DFL && default_ignored(sig))) return 0;
        if (hd != SIG_DFL) { hd(sig); return 0; }
        _exit(128 + sig);
    }

    AcquireSRWLockShared(&proc_lock);
    for (e = procs; e; e = e->next)
        if (e->pid == pid)
        {
            /* a copy made under the lock: waitpid() on another thread may
               close the table's handle at any moment */
            own = 1;
            if (!DuplicateHandle(GetCurrentProcess(), e->h, GetCurrentProcess(), &h, 0, FALSE, DUPLICATE_SAME_ACCESS))
                h = NULL;
            break;
        }
    ReleaseSRWLockShared(&proc_lock);
    if (own && !h) { errno = ESRCH; return -1; }
    closeh = 1;                 /* ours either way: duplicated here or opened below */

    if (!own)
    {
        h = OpenProcess(SYNCHRONIZE | PROCESS_TERMINATE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)pid);
        if (!h)
        {
            DWORD err = GetLastError();
            /* OpenProcess(PROCESS_TERMINATE) can be refused for a process
               that exists; check that it does */
            if (err == ERROR_ACCESS_DENIED && sig == 0 &&
                (h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)pid)))
            {
                CloseHandle(h);
                return 0;
            }
            errno = err == ERROR_INVALID_PARAMETER ? ESRCH : err == ERROR_ACCESS_DENIED ? EPERM : errno_from_win(err);
            return -1;
        }
    }

    if (sig == 0)
    {
        DWORD code;
        int alive = GetExitCodeProcess(h, &code) && code == STILL_ACTIVE;
        if (closeh) CloseHandle(h);
        if (alive) return 0;
        if (own)
        {
            /* an exited child is a zombie until reaped -- unless SIGCHLD is
               ignored, in which case it is already gone */
            proc_sweep();
            AcquireSRWLockShared(&proc_lock);
            for (e = procs; e && e->pid != pid; e = e->next);
            ReleaseSRWLockShared(&proc_lock);
            if (e) return 0;
        }
        errno = ESRCH;
        return -1;
    }

    /* a program using this layer that handles (or ignores) the signal gets
       it delivered (see "signals from another process") */
    if (sig_send((DWORD)pid, sig)) { if (closeh) CloseHandle(h); return 0; }

    if (default_ignored(sig)) { if (closeh) CloseHandle(h); return 0; }
    if (sig == SIGSTOP || sig == SIGTSTP) { if (closeh) CloseHandle(h); errno = ENOSYS; return -1; }

    /* Windows has no way to deliver a signal: every other signal ends the
       process at once, as SIGKILL would. */
    if (!TerminateProcess(h, 128 + (UINT)sig))
    {
        DWORD code;
        int gone = GetExitCodeProcess(h, &code) && code != STILL_ACTIVE;
        if (closeh) CloseHandle(h);
        if (gone) return 0;
        return fail_win();
    }
    if (own)
    {
        AcquireSRWLockExclusive(&proc_lock);
        for (e = procs; e; e = e->next)
            if (e->pid == pid) { e->killsig = sig; break; }
        ReleaseSRWLockExclusive(&proc_lock);
    }
    CloseHandle(h);
    return 0;
}

/* The processes whose chain of parents leads to `root', terminated.  A
   parent id outlives its process and can be reused, so a process counts
   only if it was started after the one it names as its parent. */
static void kill_descendants(DWORD root, const FILETIME *root_start, UINT code)
{
    struct pe { DWORD pid, ppid; FILETIME start; int in; } *all = NULL;
    PROCESSENTRY32W pe;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    size_t n = 0, cap = 0, i, j;
    int grew = 1;
    DWORD self = GetCurrentProcessId();

    if (snap == INVALID_HANDLE_VALUE) return;
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe))
        do
        {
            if (n == cap)
            {
                struct pe *t = (struct pe *)realloc(all, (cap = cap ? cap * 2 : 256) * sizeof(*all));
                if (!t) break;
                all = t;
            }
            all[n].pid = pe.th32ProcessID;
            all[n].ppid = pe.th32ParentProcessID;
            all[n].in = 0;
            memset(&all[n].start, 0, sizeof(FILETIME));
            n++;
        } while (Process32NextW(snap, &pe));
    CloseHandle(snap);

    while (grew)
    {
        grew = 0;
        for (i = 0; i < n; i++)
        {
            const FILETIME *pstart = NULL;
            FILETIME c, x, k, u;
            HANDLE h;

            if (all[i].in || all[i].pid == root || all[i].pid == self || !all[i].pid) continue;
            if (all[i].ppid == root) pstart = root_start;
            else
                for (j = 0; j < n; j++)
                    if (all[j].in && all[j].pid == all[i].ppid) { pstart = &all[j].start; break; }
            if (!pstart) continue;
            if (!(h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, all[i].pid))) continue;
            if (GetProcessTimes(h, &c, &x, &k, &u) && CompareFileTime(&c, pstart) >= 0)
            {
                all[i].start = c;
                all[i].in = 1;
                grew = 1;
            }
            else all[i].ppid = 0;       /* not its child: do not ask again */
            CloseHandle(h);
        }
    }
    for (i = 0; i < n; i++)
    {
        HANDLE h;
        if (!all[i].in || !(h = OpenProcess(PROCESS_TERMINATE, FALSE, all[i].pid))) continue;
        TerminateProcess(h, code);
        CloseHandle(h);
    }
    free(all);
}

/* kill() for a child of ours, and the end of everything that child started.
   What exec()'s timeout needs: the child is often only a wrapper (the shell
   of shell(), cmd.exe for a batch file) that starts the real command and
   waits for it, and a wrapper that is terminated here takes nothing with
   it -- on POSIX the shell usually exec()s the command, so the signal
   reaches the command itself.  The child gets `sig' as rpc_kill() sends it
   (a program using this layer can still handle it); its descendants are
   terminated: the ones still in the job the child was started in, and the
   ones reached through their parents (Git's bash starts its commands
   outside the job). */
int rpc_kill_tree(pid_t pid, int sig)
{
    HANDLE job = NULL;
    proc *e;
    int r, pass, have_start = 0;
    FILETIME start, x, k, u;

    AcquireSRWLockShared(&proc_lock);
    for (e = procs; e; e = e->next)
        if (e->pid == pid)
        {
            have_start = GetProcessTimes(e->h, &start, &x, &k, &u) != 0;
            if (e->job && !DuplicateHandle(GetCurrentProcess(), e->job, GetCurrentProcess(), &job, 0, FALSE, DUPLICATE_SAME_ACCESS))
                job = NULL;
            break;
        }
    ReleaseSRWLockShared(&proc_lock);

    r = rpc_kill(pid, sig);
    if (sig == 0 || default_ignored(sig) || sig == SIGSTOP || sig == SIGTSTP) { if (job) CloseHandle(job); return r; }
    if (have_start) kill_descendants((DWORD)pid, &start, 128 + (UINT)sig);
    if (!job) return r;

    /* a descendant can start another while this runs: look again, a few times */
    for (pass = 0; pass < 4; pass++)
    {
        struct { JOBOBJECT_BASIC_PROCESS_ID_LIST l; ULONG_PTR more[1023]; } ids;
        DWORD i, n, killed = 0;

        memset(&ids, 0, sizeof(ids));
        if (!QueryInformationJobObject(job, JobObjectBasicProcessIdList, &ids, sizeof(ids), NULL) &&
            GetLastError() != ERROR_MORE_DATA)
            break;
        n = ids.l.NumberOfProcessIdsInList;
        if (n > 1024) n = 1024;
        for (i = 0; i < n; i++)
        {
            DWORD id = (DWORD)ids.l.ProcessIdList[i];
            HANDLE h;
            if (id == (DWORD)pid || id == GetCurrentProcessId()) continue;
            if (!(h = OpenProcess(PROCESS_TERMINATE, FALSE, id))) continue;
            if (TerminateProcess(h, 128 + (UINT)sig)) killed++;
            CloseHandle(h);
        }
        if (!killed) break;
    }
    CloseHandle(job);
    return r;
}

/* --- rpc_spawn --- */

static int has_ext(const wchar_t *path)
{
    const wchar_t *base = path, *p;
    for (p = path; *p; p++) if (*p == L'\\' || *p == L'/') base = p + 1;
    return wcschr(base, L'.') != NULL;
}

static int is_batch(const wchar_t *path)
{
    size_t n = wcslen(path);
    return n > 4 && (!_wcsicmp(path + n - 4, L".bat") || !_wcsicmp(path + n - 4, L".cmd"));
}

static int is_file(const wchar_t *p)
{
    DWORD a = GetFileAttributesW(p);
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

/* Try base and base+each PATHEXT extension; return a malloc'd match. */
static wchar_t *try_candidates(const wchar_t *base, const wchar_t *pathext)
{
    size_t blen = wcslen(base);
    wchar_t *buf;
    const wchar_t *e = pathext;

    if (has_ext(base) && is_file(base)) return _wcsdup(base);
    buf = (wchar_t *)malloc((blen + wcslen(pathext) + 2) * sizeof(wchar_t));
    if (!buf) return NULL;
    while (*e)
    {
        const wchar_t *end = wcschr(e, L';');
        size_t elen = end ? (size_t)(end - e) : wcslen(e);
        if (elen)
        {
            wmemcpy(buf, base, blen);
            wmemcpy(buf + blen, e, elen);
            buf[blen + elen] = 0;
            if (is_file(buf)) return buf;
        }
        if (!end) break;
        e = end + 1;
    }
    free(buf);
    return NULL;
}

/* Find what execvp() would run: `file' itself if it has a directory part,
   else the first match on PATH.  PATHEXT supplies the extensions. */
static wchar_t *resolve_program(const char *file);

int rpc_program_exists(const char *file)
{
    wchar_t *w;
    if (!file || !*file) return 0;
    if (!(w = resolve_program(file))) return 0;
    free(w);
    return 1;
}

/* does the name end in an extension Windows runs (.exe .com .bat .cmd)? */
static int has_program_ext(const char *file)
{
    const char *dot = strrchr(file, '.'), *sep = strrchr(file, '/'), *bs = strrchr(file, '\\');
    if (!dot || (sep && sep > dot) || (bs && bs > dot)) return 0;
    return !_stricmp(dot, ".exe") || !_stricmp(dot, ".com") ||
           !_stricmp(dot, ".bat") || !_stricmp(dot, ".cmd");
}

static wchar_t *resolve_program(const char *file)
{
    wchar_t *w = path_to_w(file), *found = NULL, pathext[512];
    DWORD n;

    if (!w) return NULL;
    backslashify(w);
    n = GetEnvironmentVariableW(L"PATHEXT", pathext, 512);
    if (!n || n >= 512) wcscpy(pathext, L".COM;.EXE;.BAT;.CMD");

    if (wcschr(w, L'\\') || wcschr(w, L':'))
    {
        found = try_candidates(w, pathext);
        /* a POSIX path such as /bin/sh or /usr/bin/env that does not exist
           here: run the program of that name from PATH instead */
        if (!found && w[0] == L'\\' && w[1] != L'\\')
        {
            wchar_t *base = wcsrchr(w, L'\\') + 1;
            if (*base)
            {
                char *b8 = w_to_u8(base);
                if (b8)
                {
                    free(w);
                    found = resolve_program(b8);
                    free(b8);
                    return found;
                }
            }
        }
    }
    else
    {
        DWORD plen = GetEnvironmentVariableW(L"PATH", NULL, 0);
        wchar_t *path = plen ? (wchar_t *)malloc(plen * sizeof(wchar_t)) : NULL, *dir, *ctx = NULL;
        if (path && GetEnvironmentVariableW(L"PATH", path, plen))
        {
            for (dir = wcstok(path, L";", &ctx); dir && !found; dir = wcstok(NULL, L";", &ctx))
            {
                size_t dlen = wcslen(dir);
                wchar_t *cand;
                if (dlen && dir[0] == L'"' && dir[dlen - 1] == L'"') { dir++; dlen -= 2; }
                if (!dlen) continue;
                cand = (wchar_t *)malloc((dlen + wcslen(w) + 2) * sizeof(wchar_t));
                if (!cand) break;
                wmemcpy(cand, dir, dlen);
                cand[dlen] = L'\\';
                wcscpy(cand + dlen + 1, w);
                found = try_candidates(cand, pathext);
                free(cand);
            }
        }
        free(path);
    }
    free(w);
    if (!found) errno = ENOENT;
    return found;
}

/* Quote one argument so that the MSVCRT / CommandLineToArgvW parser in
   the child gets it back unchanged. */
static void quote_arg(wbuf *b, const wchar_t *a, int force)
{
    const wchar_t *p;
    if (!force && *a && !wcspbrk(a, L" \t\n\v\""))
    {
        wb_puts(b, a);
        return;
    }
    wb_putc(b, L'"');
    for (p = a;; p++)
    {
        size_t nbs = 0, i;
        while (*p == L'\\') { p++; nbs++; }
        if (!*p)
        {
            for (i = 0; i < nbs * 2; i++) wb_putc(b, L'\\');
            break;
        }
        if (*p == L'"')
        {
            for (i = 0; i < nbs * 2 + 1; i++) wb_putc(b, L'\\');
            wb_putc(b, L'"');
        }
        else
        {
            for (i = 0; i < nbs; i++) wb_putc(b, L'\\');
            wb_putc(b, *p);
        }
    }
    wb_putc(b, L'"');
}

/* Build the command line.  A batch file runs as cmd.exe /c "...": cmd has
   its own parsing, so arguments that cmd would reinterpret even inside
   quotes (", %, newlines) are refused rather than escaped. */
static wchar_t *build_cmdline(const wchar_t *app, char *const argv[], int batch, int verbatim)
{
    wbuf b = { 0 };
    int i;

    if (verbatim)
    {
        /* argv[0] quoted as usual, the rest exactly as given */
        wchar_t *w;
        if (argv && argv[0])
        {
            if (!(w = u8_to_w(argv[0]))) return NULL;
            if (wcschr(w, L'/')) backslashify(w);   /* see below */
            quote_arg(&b, w, 0);
            free(w);
        }
        else
            quote_arg(&b, app, 0);
        for (i = 1; argv && argv[0] && argv[i]; i++)
        {
            if (!(w = u8_to_w(argv[i]))) { free(b.p); return NULL; }
            wb_putc(&b, L' ');
            wb_puts(&b, w);
            free(w);
        }
        if (b.oom) { free(b.p); errno = ENOMEM; return NULL; }
        return b.p;
    }

    if (batch)
    {
        wb_puts(&b, L"cmd.exe /d /e:ON /v:OFF /s /c \"");
        quote_arg(&b, app, 1);
    }
    for (i = 0; argv && argv[i]; i++)
    {
        wchar_t *w;
        if (batch && i == 0) continue;
        if (batch && strpbrk(argv[i], "\"%\r\n")) { free(b.p); errno = EINVAL; return NULL; }
        if (!(w = u8_to_w(argv[i]))) { free(b.p); return NULL; }
        /* argv[0] is a path to the program: written with '\', as Windows
           programs expect (cmd.exe reads "C:/Windows/..." as switches) */
        if (i == 0 && wcschr(w, L'/')) backslashify(w);
        if (i || batch) wb_putc(&b, L' ');
        quote_arg(&b, w, batch);
        free(w);
    }
    if (!argv || !argv[0])
    {
        if (!batch) quote_arg(&b, app, 0);
    }
    if (batch) wb_putc(&b, L'"');
    if (b.oom) { free(b.p); errno = ENOMEM; return NULL; }
    if (!b.p) wb_puts(&b, L"");
    return b.p;
}

/* "K=V" strings -> a CREATE_UNICODE_ENVIRONMENT block.  SystemRoot is
   added if missing: without it Winsock and much else fail in the child. */
static wchar_t *build_env(char *const envp[])
{
    wbuf b = { 0 };
    int i, have_root = 0;

    for (i = 0; envp[i]; i++)
    {
        wchar_t *w;
        if (!_strnicmp(envp[i], "SystemRoot=", 11)) have_root = 1;
        if (!strchr(envp[i], '=')) continue;
        if (!(w = u8_to_w(envp[i]))) { free(b.p); return NULL; }
        wb_puts(&b, w);
        wb_putc(&b, 0);
        free(w);
    }
    if (!have_root)
    {
        wchar_t root[MAX_PATH];
        DWORD n = GetEnvironmentVariableW(L"SystemRoot", root, MAX_PATH);
        if (n && n < MAX_PATH)
        {
            wb_puts(&b, L"SystemRoot=");
            wb_puts(&b, root);
            wb_putc(&b, 0);
        }
    }
    wb_putc(&b, 0);
    wb_putc(&b, 0);
    if (b.oom) { free(b.p); errno = ENOMEM; return NULL; }
    return b.p;
}

/* env (a block from build_env, or NULL for this process's own environment)
   with name=val set; env is freed.  NULL and errno on failure. */
static wchar_t *env_with(wchar_t *env, const wchar_t *name, const char *val)
{
    wbuf b = { 0 };
    wchar_t *src = env ? env : GetEnvironmentStringsW(), *p, *w;
    size_t nl = wcslen(name);

    if (!src) { free(env); errno = ENOMEM; return NULL; }
    for (p = src; *p; p += wcslen(p) + 1)
    {
        if (!_wcsnicmp(p, name, nl) && p[nl] == L'=') continue;    /* replaced */
        wb_puts(&b, p);
        wb_putc(&b, 0);
    }
    if (env) free(env); else FreeEnvironmentStringsW(src);
    if (!(w = u8_to_w(val))) { free(b.p); return NULL; }
    wb_puts(&b, name);
    wb_putc(&b, L'=');
    wb_puts(&b, w);
    wb_putc(&b, 0);
    free(w);
    wb_putc(&b, 0);
    wb_putc(&b, 0);
    if (b.oom) { free(b.p); errno = ENOMEM; return NULL; }
    return b.p;
}

static HANDLE slot_handle(int fd, DWORD std, int detach, HANDLE *opened)
{
    if (fd == RPC_SPAWN_NULL || (fd == RPC_SPAWN_INHERIT && detach))
    {
        SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
        *opened = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                              &sa, OPEN_EXISTING, 0, NULL);
        return *opened;
    }
    if (fd == RPC_SPAWN_INHERIT) return GetStdHandle(std);
    return (HANDLE)rpc_fd_handle(fd);
}

static int valid_handle(HANDLE h) { return h && h != INVALID_HANDLE_VALUE; }

/* --- stdio relays ---
 * A child whose stdin/stdout/stderr is given as a socket (one end of a
 * compat pipe) gets an ordinary anonymous pipe instead, with a thread
 * copying between that pipe and the socket.  Many programs -- everything
 * built on the MSYS/Cygwin runtime, such as Git's sh and cat -- cannot use
 * a socket as a standard handle, while rampart's side must stay a socket
 * so that poll() and libevent can wait on it.  The relay holds its own
 * duplicate of the socket, so the caller closes its copy as on POSIX. */
typedef struct relay { SOCKET s; HANDLE h; int to_child; } relay;

static SOCKET socket_dup(SOCKET s)
{
    WSAPROTOCOL_INFOW pinfo;
    SOCKET d;
    u_long blocking = 0;
    if (WSADuplicateSocketW(s, GetCurrentProcessId(), &pinfo) != 0) return INVALID_SOCKET;
    d = WSASocketW(FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO, &pinfo, 0,
                   WSA_FLAG_NO_HANDLE_INHERIT);
    if (d != INVALID_SOCKET) ioctlsocket(d, FIONBIO, &blocking);   /* the relay blocks */
    return d;
}

static DWORD WINAPI relay_thread(LPVOID arg)
{
    relay *r = (relay *)arg;
    static const DWORD bufsz = 65536;
    char *buf = (char *)malloc(bufsz), *q;
    DWORD done;
    int n;

    if (buf && r->to_child)
    {
        /* socket -> child's stdin; EOF on the socket closes the pipe */
        while ((n = recv(r->s, buf, (int)bufsz, 0)) > 0)
            for (q = buf; n > 0; q += done, n -= (int)done)
                if (!WriteFile(r->h, q, (DWORD)n, &done, NULL)) goto out;   /* child closed it */
    }
    else if (buf)
    {
        /* child's stdout/stderr -> socket; the pipe breaks when every
           writer (the child and anything it passed the handle to) is gone */
        /* (a read of 0 bytes is a writer's zero-length write, not the end:
           that comes as ERROR_BROKEN_PIPE) */
        while (ReadFile(r->h, buf, bufsz, &done, NULL))
        {
            for (q = buf, n = (int)done; n > 0; )
            {
                int s = send(r->s, q, n, 0);
                if (s == SOCKET_ERROR) goto out;                          /* reader went away */
                q += s;
                n -= s;
            }
        }
        shutdown(r->s, SD_SEND);
    }
out:
    free(buf);
    CloseHandle(r->h);
    closesocket(r->s);
    free(r);
    return 0;
}

/* The job for RPC_SPAWN_END_WITH_US children.  Its only handle is held here
   and never closed, so Windows closes it, and ends the processes in it, when
   this process is gone.  Called with spawn_lock held. */
static HANDLE end_with_us_job(void)
{
    static HANDLE job = NULL;

    if (!job && (job = CreateJobObjectW(NULL, NULL)))
    {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li;
        memset(&li, 0, sizeof(li));
        li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof(li)))
        {
            CloseHandle(job);
            job = NULL;
        }
    }
    return job;
}

pid_t rpc_spawn(const char *file, char *const argv[], const rpc_spawn_opts *o)
{
    static const rpc_spawn_opts defaults = RPC_SPAWN_OPTS_INIT;
    wchar_t *app = NULL, *cmd = NULL, *env = NULL, *wcwd = NULL, comspec[MAX_PATH];
    HANDLE hin, hout, herr, nul[3] = { NULL, NULL, NULL };
    HANDLE child_end[3] = { NULL, NULL, NULL };
    relay *rel[3] = { NULL, NULL, NULL };
    HANDLE list[64];
    DWORD oldflags[64], cflags, err = 0;
    HANDLE job = NULL;
    int nlist = 0, i, j, batch, detach;
    STARTUPINFOEXW si;
    PROCESS_INFORMATION pi;
    LPPROC_THREAD_ATTRIBUTE_LIST attrs = NULL;
    SIZE_T asize = 0;
    BOOL ok;
    unsigned char *crt_fds = NULL;      /* lpReserved2: the CRT fds kept */

    if (!o) o = &defaults;
    detach = (o->flags & RPC_SPAWN_DETACH) != 0;
    if (!file || !*file) { errno = ENOENT; return -1; }
    if (o->nkeep < 0 || o->nkeep > 60) { errno = EINVAL; return -1; }

    /* A relative program path with a directory part ("./tool", "bin/x") is
       looked up from the child's directory when one is given: POSIX does
       chdir(cwd) and then exec, so that is where it resolves there. */
    if (o->cwd && *o->cwd && (strchr(file, '/') || strchr(file, '\\')) &&
        !(file[0] == '/' || file[0] == '\\' || (file[0] && file[1] == ':')))
    {
        size_t a = strlen(o->cwd), b = strlen(file);
        char *joined = (char *)malloc(a + b + 2);
        if (!joined) { errno = ENOMEM; return -1; }
        memcpy(joined, o->cwd, a);
        joined[a] = '/';
        memcpy(joined + a + 1, file, b + 1);
        app = resolve_program(joined);
        free(joined);
        if (app)
        {
            /* absolute, since the child starts in another directory */
            DWORD fn = GetFullPathNameW(app, 0, NULL, NULL);
            wchar_t *full = fn ? (wchar_t *)malloc(((size_t)fn + 1) * sizeof(wchar_t)) : NULL;
            if (full && GetFullPathNameW(app, fn + 1, full, NULL)) { free(app); app = full; }
            else free(full);
        }
    }
    else
        app = resolve_program(file);
    if (!app)
    {
        /* a directory is "permission denied" to exec(), not "not found" */
        wchar_t *wf = errno == ENOENT ? path_to_w(file) : NULL;
        if (wf)
        {
            DWORD attr = GetFileAttributesW(wf);
            free(wf);
            errno = (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)) ? EACCES : ENOENT;
        }
        return -1;
    }
    batch = is_batch(app) && !(o->flags & RPC_SPAWN_VERBATIM);
    if (!(cmd = build_cmdline(app, argv, batch, (o->flags & RPC_SPAWN_VERBATIM) != 0))) goto fail_errno;
    if (o->envp && !(env = build_env(o->envp))) goto fail_errno;
    /* kept sockets that are rpc_pipe() ends: the child learns which they are
       from RPC_PIPE_FDS (see inherited_pipes()), so it reads the writer's
       exit as EOF there too */
    {
        char pv[16 + 60 * 12];
        size_t pl = 0;
        int pflags;
        for (i = 0; i < o->nkeep; i++)
            if (rpc_is_socket(o->keep_fds[i]) && sock_get((SOCKET)o->keep_fds[i], &pflags) &&
                (pflags & SF_PIPE))
            {
                int w = snprintf(pv + pl, sizeof(pv) - pl, "%s%d", pl ? "," : "", o->keep_fds[i]);
                if (w < 0 || (size_t)w >= sizeof(pv) - pl) { pv[pl] = 0; break; }   /* full: never past the end */
                pl += (size_t)w;
            }
        if (pl && !(env = env_with(env, L"RPC_PIPE_FDS", pv))) goto fail_errno;
    }
    if (o->cwd && !(wcwd = path_to_w_short(o->cwd))) goto fail_errno;
    if (wcwd) backslashify(wcwd);
    if (batch)
    {
        DWORD n = GetEnvironmentVariableW(L"ComSpec", comspec, MAX_PATH);
        if (!n || n >= MAX_PATH) GetSystemDirectoryW(comspec, MAX_PATH - 8), wcscat(comspec, L"\\cmd.exe");
    }

    if (o->pseudo_console)
        hin = hout = herr = NULL;       /* its stdio is the pseudo console */
    else
    {
        hin = slot_handle(o->stdin_fd, STD_INPUT_HANDLE, detach, &nul[0]);
        hout = slot_handle(o->stdout_fd, STD_OUTPUT_HANDLE, detach, &nul[1]);
        herr = slot_handle(o->stderr_fd, STD_ERROR_HANDLE, detach, &nul[2]);
    }

    /* sockets as stdio: give the child a pipe and relay (see relay_thread) */
    if (!o->pseudo_console)
    {
        int slotfd[3] = { o->stdin_fd, o->stdout_fd, o->stderr_fd };
        HANDLE *slot[3] = { &hin, &hout, &herr };
        for (i = 0; i < 3; i++)
        {
            HANDLE rd, wr;
            if (slotfd[i] < 0 || !rpc_is_socket(slotfd[i])) continue;
            if (!(rel[i] = (relay *)calloc(1, sizeof(relay))) || !CreatePipe(&rd, &wr, NULL, 0))
            {
                err = rel[i] ? GetLastError() : ERROR_NOT_ENOUGH_MEMORY;
                goto fail_relays;
            }
            rel[i]->to_child = (i == 0);
            rel[i]->h = i == 0 ? wr : rd;
            child_end[i] = i == 0 ? rd : wr;
            *slot[i] = child_end[i];
            if ((rel[i]->s = socket_dup((SOCKET)slotfd[i])) == INVALID_SOCKET)
            {
                err = (DWORD)WSAGetLastError();
                goto fail_relays;
            }
        }
    }

    /* the handles the child may inherit: its stdio and keep_fds, once each */
    {
        HANDLE cand[64];
        int nc = 0;
        cand[nc++] = hin;
        cand[nc++] = hout;
        cand[nc++] = herr;
        for (i = 0; i < o->nkeep; i++) cand[nc++] = (HANDLE)rpc_fd_handle(o->keep_fds[i]);
        for (i = 0; i < nc; i++)
        {
            if (!valid_handle(cand[i])) continue;
            for (j = 0; j < nlist && list[j] != cand[i]; j++);
            if (j == nlist) list[nlist++] = cand[i];
        }
    }

    memset(&si, 0, sizeof(si));
    si.StartupInfo.cb = sizeof(si);
    /* With a pseudo console all three are NULL: the flag is still needed,
       or a child copies this process's standard handles when they are
       redirected (a pipe or file) and writes there instead of its console */
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = valid_handle(hin) ? hin : NULL;
    si.StartupInfo.hStdOutput = valid_handle(hout) ? hout : NULL;
    si.StartupInfo.hStdError = valid_handle(herr) ? herr : NULL;

    /* keep_fds that are C runtime fds (files, not sockets): the child's CRT
       learns them from lpReserved2, as with the CRT's own spawn() -- an int
       count, then a flag byte and a HANDLE for each fd from 0, unaligned.
       fds 0-2 are left unset there, so the CRT takes them from the std
       handles above. */
    {
        int maxfd = -1;
        for (i = 0; i < o->nkeep; i++)
            if (o->keep_fds[i] > 2 && o->keep_fds[i] < 2048 && !rpc_is_socket(o->keep_fds[i]) &&
                _get_osfhandle(o->keep_fds[i]) != (intptr_t)INVALID_HANDLE_VALUE &&
                o->keep_fds[i] > maxfd)
                maxfd = o->keep_fds[i];
        if (maxfd > 2)
        {
            int count = maxfd + 1;
            size_t sz = sizeof(int) + (size_t)count * (1 + sizeof(HANDLE));
            unsigned char *flagp;
            if ((crt_fds = (unsigned char *)calloc(1, sz)))
            {
                memcpy(crt_fds, &count, sizeof(int));
                flagp = crt_fds + sizeof(int);
                for (i = 0; i < count; i++)
                {
                    HANDLE none = INVALID_HANDLE_VALUE;
                    memcpy(flagp + count + (size_t)i * sizeof(HANDLE), &none, sizeof(HANDLE));
                }
                for (i = 0; i < o->nkeep; i++)
                {
                    int fd = o->keep_fds[i];
                    HANDLE fh;
                    if (fd <= 2 || fd > maxfd || rpc_is_socket(fd)) continue;
                    fh = (HANDLE)_get_osfhandle(fd);
                    if (fh == INVALID_HANDLE_VALUE) continue;
                    flagp[fd] = 0x01 /* FOPEN */ |
                                (GetFileType(fh) == FILE_TYPE_PIPE ? 0x08 /* FPIPE */ :
                                 GetFileType(fh) == FILE_TYPE_CHAR ? 0x40 /* FDEV */ : 0);
                    memcpy(flagp + count + (size_t)fd * sizeof(HANDLE), &fh, sizeof(HANDLE));
                }
                si.StartupInfo.cbReserved2 = (WORD)sz;
                si.StartupInfo.lpReserved2 = crt_fds;
            }
        }
    }

    cflags = CREATE_UNICODE_ENVIRONMENT;
    /* A detached child gets a console of its own with no window
       (CREATE_NO_WINDOW), not none at all (DETACHED_PROCESS): with none,
       every console program it starts in turn opens a visible window.  The
       same when this process has no console window (a daemon, a GUI host)
       and the child would otherwise be given a new visible one. */
    if (detach) cflags |= CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP;
    else if (!o->pseudo_console && !GetConsoleWindow()) cflags |= CREATE_NO_WINDOW;
    if (o->flags & RPC_SPAWN_NEW_GROUP) cflags |= CREATE_NEW_PROCESS_GROUP;

    /* Only the listed handles reach the child.  They must be inheritable
       while CreateProcess runs; the lock keeps concurrent spawns from
       resetting a flag another one still needs. */
    AcquireSRWLockExclusive(&spawn_lock);
    for (i = 0; i < nlist; i++)
    {
        if (!GetHandleInformation(list[i], &oldflags[i])) oldflags[i] = 0;
        if (!(oldflags[i] & HANDLE_FLAG_INHERIT) &&
            !SetHandleInformation(list[i], HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT))
        {
            /* cannot be inherited (e.g. a pseudo console handle): drop it */
            for (j = i; j < nlist - 1; j++) list[j] = list[j + 1];
            nlist--;
            i--;
        }
    }
    if (nlist || o->pseudo_console)
    {
        DWORD nattr = (nlist ? 1 : 0) + (o->pseudo_console ? 1 : 0);
        InitializeProcThreadAttributeList(NULL, nattr, 0, &asize);
        attrs = (LPPROC_THREAD_ATTRIBUTE_LIST)malloc(asize);
        if (!attrs || !InitializeProcThreadAttributeList(attrs, nattr, 0, &asize) ||
            (nlist && !UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                                 list, nlist * sizeof(HANDLE), NULL, NULL)) ||
            (o->pseudo_console &&
             !UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE,
                                        o->pseudo_console, sizeof(HPCON), NULL, NULL)))
        {
            err = attrs ? GetLastError() : ERROR_NOT_ENOUGH_MEMORY;
            ok = FALSE;
            goto restore;
        }
        si.lpAttributeList = attrs;
        cflags |= EXTENDED_STARTUPINFO_PRESENT;
    }
    /* a child we keep is started suspended, so that it is in its job (see
       rpc_kill_tree) before it can start anything itself */
    if (!detach || (o->flags & RPC_SPAWN_END_WITH_US)) cflags |= CREATE_SUSPENDED;
    ok = CreateProcessW(batch ? comspec : app, cmd, NULL, NULL, nlist > 0, cflags,
                        env, wcwd, &si.StartupInfo, &pi);
    if (!ok) err = GetLastError();
    else if (cflags & CREATE_SUSPENDED)
    {
        /* first, so that the job made below is nested in this one */
        if (o->flags & RPC_SPAWN_END_WITH_US)
        {
            HANDLE ours = end_with_us_job();
            if (ours) AssignProcessToJobObject(ours, pi.hProcess);
        }
        if (!detach && (job = CreateJobObjectW(NULL, NULL)))
        {
            /* no limits, and none of ours inherited as a surprise: a
               program that asks to leave the job (browsers, launchers)
               may; closing the job ends nothing */
            JOBOBJECT_EXTENDED_LIMIT_INFORMATION li;
            memset(&li, 0, sizeof(li));
            li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_BREAKAWAY_OK;
            SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof(li));
            if (!AssignProcessToJobObject(job, pi.hProcess)) { CloseHandle(job); job = NULL; }
        }
        ResumeThread(pi.hThread);
    }
restore:
    for (i = 0; i < nlist; i++)
        if (!(oldflags[i] & HANDLE_FLAG_INHERIT))
            SetHandleInformation(list[i], HANDLE_FLAG_INHERIT, 0);
    ReleaseSRWLockExclusive(&spawn_lock);

    if (attrs) { DeleteProcThreadAttributeList(attrs); free(attrs); }
    free(crt_fds);
    for (i = 0; i < 3; i++) if (valid_handle(nul[i])) CloseHandle(nul[i]);
    free(app);
    free(cmd);
    free(env);
    free(wcwd);

    /* the child has its ends of the relay pipes now (or failed to start) */
    for (i = 0; i < 3; i++)
    {
        if (valid_handle(child_end[i])) CloseHandle(child_end[i]);
        if (!rel[i]) continue;
        if (ok)
        {
            HANDLE th = CreateThread(NULL, 64 * 1024, relay_thread, rel[i], 0, NULL);
            if (th) { CloseHandle(th); continue; }
        }
        CloseHandle(rel[i]->h);
        closesocket(rel[i]->s);
        free(rel[i]);
    }
    if (!ok)
    {
        errno = errno_from_win(err);
        /* a file that is not a program at all (no .exe/.com/.bat/.cmd):
           what execve() reports for a file without execute permission */
        if (err == ERROR_BAD_EXE_FORMAT && !has_program_ext(file))
            errno = EACCES;
        return -1;
    }

    CloseHandle(pi.hThread);
    if (detach) CloseHandle(pi.hProcess);   /* not our child to wait for */
    else proc_add((pid_t)pi.dwProcessId, pi.hProcess, job);
    return (pid_t)pi.dwProcessId;

fail_relays:
    for (i = 0; i < 3; i++)
    {
        if (valid_handle(nul[i])) CloseHandle(nul[i]);
        if (valid_handle(child_end[i])) CloseHandle(child_end[i]);
        if (!rel[i]) continue;
        if (valid_handle(rel[i]->h)) CloseHandle(rel[i]->h);
        if (rel[i]->s && rel[i]->s != INVALID_SOCKET) closesocket(rel[i]->s);
        free(rel[i]);
    }
    errno = errno_from_win(err);
    /* fall through */
fail_errno:
    {
        int e = errno;
        free(app);
        free(cmd);
        free(env);
        free(wcwd);
        errno = e;
        return -1;
    }
}

/* --- Windows certificate store -> PEM bundle --- */

/* append every certificate in one system store; returns how many, or -1
   when a write failed (disk full): the bundle would be cut short */
static int write_store_certs(HANDLE h, const wchar_t *storename)
{
    HCERTSTORE store = CertOpenSystemStoreW(0, storename);
    PCCERT_CONTEXT cert = NULL;
    int n = 0, failed = 0;

    if (!store) return 0;
    while ((cert = CertEnumCertificatesInStore(store, cert)))
    {
        DWORD len = 0, done;
        char *pem;
        if (!CryptBinaryToStringA(cert->pbCertEncoded, cert->cbCertEncoded,
                                  CRYPT_STRING_BASE64HEADER | CRYPT_STRING_NOCR, NULL, &len))
            continue;
        if (!(pem = (char *)malloc(len))) continue;
        if (CryptBinaryToStringA(cert->pbCertEncoded, cert->cbCertEncoded,
                                 CRYPT_STRING_BASE64HEADER | CRYPT_STRING_NOCR, pem, &len))
        {
            if (!WriteFile(h, pem, len, &done, NULL) || done != len) failed = 1;
            n++;
        }
        free(pem);
    }
    CertCloseStore(store, 0);
    return failed ? -1 : n;
}

static int write_ca_bundle(const wchar_t *path)
{
    wchar_t tmp[MAX_PATH + 16];
    HANDLE h;
    int n, n2;

    swprintf(tmp, MAX_PATH + 16, L"%ls.%lu", path, (unsigned long)GetCurrentProcessId());
    h = CreateFileW(tmp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return -1;
    /* ROOT: Microsoft's own and administrator-added roots.  AuthRoot: the
       third-party roots Windows has downloaded so far (it fetches them on
       first use, so a root no program on this machine has needed yet may
       be missing; <rampart>/etc/ca-bundle.crt overrides all of this). */
    n = write_store_certs(h, L"ROOT");
    n2 = write_store_certs(h, L"AuthRoot");
    n = (n < 0 || n2 < 0) ? 0 : n + n2;     /* an incomplete bundle is not installed */
    CloseHandle(h);
    /* replace the old bundle in one step, so readers never see half a file */
    if (!n || !MoveFileExW(tmp, path, MOVEFILE_REPLACE_EXISTING))
    {
        DeleteFileW(tmp);
        return -1;
    }
    return 0;
}

const char *rpc_windows_ca_bundle(void)
{
    static char result[MAX_PATH * 3];
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    BOOL pending;

    if (InitOnceBeginInitialize(&once, 0, &pending, NULL) && pending)
    {
        wchar_t dir[MAX_PATH], path[MAX_PATH + 32];
        WIN32_FILE_ATTRIBUTE_DATA fa;
        DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", dir, MAX_PATH);
        int ok = 0;

        if (n && n < MAX_PATH - 32)
        {
            swprintf(path, MAX_PATH + 32, L"%ls\\rampart", dir);
            CreateDirectoryW(path, NULL);
            wcscat(path, L"\\ca-bundle.crt");
            if (GetFileAttributesExW(path, GetFileExInfoStandard, &fa))
            {
                FILETIME now;
                ULARGE_INTEGER a, b;
                GetSystemTimeAsFileTime(&now);
                a.LowPart = now.dwLowDateTime;  a.HighPart = now.dwHighDateTime;
                b.LowPart = fa.ftLastWriteTime.dwLowDateTime;  b.HighPart = fa.ftLastWriteTime.dwHighDateTime;
                /* fresh enough: under a day old.  Otherwise write it again;
                   if that fails the old bundle is still the one to use */
                if (a.QuadPart - b.QuadPart >= 864000000000ULL) (void)write_ca_bundle(path);
                ok = 1;
            }
            else
                ok = write_ca_bundle(path) == 0;
            if (ok && w_to_u8_buf(path, result, sizeof(result)) >= 0)
                slashify(result);
            else
                result[0] = 0;
        }
        InitOnceComplete(&once, 0, NULL);
    }
    return result[0] ? result : NULL;
}

const char *rpc_exe_path(void)
{
    static char path[MAX_PATH * 3];
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    BOOL pending;
    if (InitOnceBeginInitialize(&once, 0, &pending, NULL) && pending)
    {
        wchar_t w[MAX_PATH];
        if (GetModuleFileNameW(NULL, w, MAX_PATH) && w_to_u8_buf(w, path, sizeof(path)) >= 0)
            slashify(path);
        InitOnceComplete(&once, 0, NULL);
    }
    return path;
}

pid_t rpc_fork(void)                                     { errno = ENOSYS; return -1; }
int rpc_execvp(const char *f, char *const a[])           { (void)f; (void)a; errno = ENOSYS; return -1; }
int rpc_execvpe(const char *f, char *const a[], char *const e[]) { (void)f; (void)a; (void)e; errno = ENOSYS; return -1; }
int rpc_execv(const char *p, char *const a[])            { (void)p; (void)a; errno = ENOSYS; return -1; }
int rpc_execve(const char *p, char *const a[], char *const e[])  { (void)p; (void)a; (void)e; errno = ENOSYS; return -1; }
int rpc_execl(const char *p, const char *a, ...)         { (void)p; (void)a; errno = ENOSYS; return -1; }
int rpc_execlp(const char *f, const char *a, ...)        { (void)f; (void)a; errno = ENOSYS; return -1; }
pid_t rpc_setsid(void)                                   { return (pid_t)GetCurrentProcessId(); }

pid_t rpc_forkpty(int *amaster, char *name, const struct termios *t, const struct winsize *ws)
{
    (void)amaster; (void)name; (void)t; (void)ws;
    errno = ENOSYS;
    return -1;
}

int rpc_openpty(int *amaster, int *aslave, char *name, const struct termios *t, const struct winsize *ws)
{
    (void)amaster; (void)aslave; (void)name; (void)t; (void)ws;
    errno = ENOSYS;
    return -1;
}

/* --- pseudo consoles: rpc_pty_spawn() ---------------------------------

   A ConPTY reads keyboard input from one pipe and writes the rendered
   screen, as VT sequences, to another.  The caller gets one socket (the
   "master", so libevent can watch it); three threads per pty join them:
     pty_out   console output pipe -> socket; at its EOF, shuts the socket's
               sending side, so the master reads EOF
     pty_in    socket -> console input pipe, until the master is closed
     pty_wait  when the program exits, closes the pseudo console: only that
               ends the output pipe (the console outlives its last client)
   The last of the three to finish frees the entry.  The ConPTY functions
   are looked up at run time: Windows 10 1809 and later have them. */

typedef HRESULT (WINAPI *pty_create_fn)(COORD, HANDLE, HANDLE, DWORD, HPCON *);
typedef HRESULT (WINAPI *pty_resize_fn)(HPCON, COORD);
typedef void    (WINAPI *pty_close_fn)(HPCON);
static pty_create_fn pty_create;
static pty_resize_fn pty_resizefn;
static pty_close_fn  pty_closefn;
static INIT_ONCE pty_once = INIT_ONCE_STATIC_INIT;

static BOOL CALLBACK pty_load(PINIT_ONCE once, PVOID arg, PVOID *ctx)
{
    HMODULE k = GetModuleHandleW(L"kernel32.dll");
    (void)once; (void)arg; (void)ctx;
    if (k)
    {
        pty_create = (pty_create_fn)(void *)GetProcAddress(k, "CreatePseudoConsole");
        pty_resizefn = (pty_resize_fn)(void *)GetProcAddress(k, "ResizePseudoConsole");
        pty_closefn = (pty_close_fn)(void *)GetProcAddress(k, "ClosePseudoConsole");
    }
    return TRUE;
}

typedef struct ptyent {
    int master;         /* the caller's end of the socket pair */
    int s;              /* ours */
    HPCON pc;           /* NULL once closed (under pty_lock) */
    HANDLE in_wr, out_rd, proc;
    LONG refs;          /* one per thread still running */
    struct ptyent *next;
} ptyent;

static ptyent *pty_list;
static SRWLOCK pty_lock = SRWLOCK_INIT;

static void pty_unref(ptyent *p)
{
    ptyent **pp;
    if (InterlockedDecrement(&p->refs)) return;
    AcquireSRWLockExclusive(&pty_lock);
    for (pp = &pty_list; *pp; pp = &(*pp)->next)
        if (*pp == p) { *pp = p->next; break; }
    ReleaseSRWLockExclusive(&pty_lock);
    rpc_close(p->s);
    CloseHandle(p->in_wr);
    CloseHandle(p->out_rd);
    if (p->proc) CloseHandle(p->proc);
    free(p);
}

static DWORD WINAPI pty_out(LPVOID arg)
{
    ptyent *p = (ptyent *)arg;
    char buf[8192];
    DWORD n;
    int sending = 1;

    while (ReadFile(p->out_rd, buf, sizeof(buf), &n, NULL) && n)
    {
        char *q = buf;
        /* keep draining after the reader is gone: a console whose output
           backs up stalls its program (and ClosePseudoConsole) */
        while (sending && n > 0)
        {
            int r = send((SOCKET)p->s, q, (int)n, 0);
            if (r == SOCKET_ERROR) { sending = 0; break; }
            q += r;
            n -= (DWORD)r;
        }
    }
    shutdown((SOCKET)p->s, SD_SEND);
    pty_unref(p);
    return 0;
}

static DWORD WINAPI pty_in(LPVOID arg)
{
    ptyent *p = (ptyent *)arg;
    char buf[4096];
    int r, writing = 1;

    while ((r = recv((SOCKET)p->s, buf, sizeof(buf), 0)) > 0)
    {
        char *q = buf;
        DWORD w;
        while (writing && r > 0)
        {
            if (!WriteFile(p->in_wr, q, (DWORD)r, &w, NULL)) { writing = 0; break; }
            q += w;
            r -= (int)w;
        }
    }
    pty_unref(p);
    return 0;
}

static DWORD WINAPI pty_wait(LPVOID arg)
{
    ptyent *p = (ptyent *)arg;
    HPCON pc;

    WaitForSingleObject(p->proc, INFINITE);
    AcquireSRWLockExclusive(&pty_lock);
    pc = p->pc;
    p->pc = NULL;
    ReleaseSRWLockExclusive(&pty_lock);
    if (pc) pty_closefn(pc);
    pty_unref(p);
    return 0;
}

static SHORT pty_dim(int v, SHORT dflt) { return v <= 0 ? dflt : v > 32767 ? 32767 : (SHORT)v; }

pid_t rpc_pty_spawn(const char *file, char *const argv[], char *const envp[],
                    int cols, int rows, int *amaster)
{
    HANDLE in_rd = NULL, in_wr = NULL, out_rd = NULL, out_wr = NULL;
    HPCON pc = NULL;
    COORD size;
    HRESULT hr;
    int sv[2] = { -1, -1 }, e;
    pid_t pid;
    ptyent *p;
    rpc_spawn_opts so = RPC_SPAWN_OPTS_INIT;
    LPTHREAD_START_ROUTINE fn[3] = { pty_out, pty_in, pty_wait };
    int i;

    InitOnceExecuteOnce(&pty_once, pty_load, NULL, NULL);
    if (!pty_create || !pty_closefn) { errno = ENOSYS; return -1; }
    if (!amaster) { errno = EFAULT; return -1; }

    size.X = pty_dim(cols, 80);
    size.Y = pty_dim(rows, 24);
    if (!CreatePipe(&in_rd, &in_wr, NULL, 0) || !CreatePipe(&out_rd, &out_wr, NULL, 0))
    {
        e = errno_from_win(GetLastError());
        goto fail;
    }
    hr = pty_create(size, in_rd, out_wr, 0, &pc);
    if (FAILED(hr)) { pc = NULL; e = errno_from_win(HRESULT_CODE(hr)); goto fail; }
    if (!(p = (ptyent *)calloc(1, sizeof(*p)))) { e = ENOMEM; goto fail; }
    if (socketpair_tcp(sv) == -1) { e = errno; free(p); goto fail; }

    so.envp = envp;
    so.pseudo_console = pc;
    pid = rpc_spawn(file, argv, &so);
    e = errno;
    /* the console has its own copies of these now */
    CloseHandle(in_rd);
    CloseHandle(out_wr);
    in_rd = out_wr = NULL;
    if (pid == -1) { free(p); goto fail; }

    p->master = sv[0];
    p->s = sv[1];
    p->pc = pc;
    p->in_wr = in_wr;
    p->out_rd = out_rd;
    p->proc = OpenProcess(SYNCHRONIZE, FALSE, (DWORD)pid);
    p->refs = 3;
    AcquireSRWLockExclusive(&pty_lock);
    p->next = pty_list;
    pty_list = p;
    ReleaseSRWLockExclusive(&pty_lock);

    for (i = 0; i < 3; i++)
    {
        HANDLE th = (i == 2 && !p->proc) ? NULL : CreateThread(NULL, 64 * 1024, fn[i], p, 0, NULL);
        if (th) { CloseHandle(th); continue; }
        /* cannot run it: end the program, so the others finish; the waiter's
           part (closing the console) is done here if it is the one missing */
        rpc_kill(pid, SIGKILL);
        if (i == 2)
        {
            if (p->proc) WaitForSingleObject(p->proc, 5000);
            AcquireSRWLockExclusive(&pty_lock);
            pc = p->pc;
            p->pc = NULL;
            ReleaseSRWLockExclusive(&pty_lock);
            if (pc) pty_closefn(pc);
        }
        else if (i == 0)
            shutdown((SOCKET)p->s, SD_SEND);
        pty_unref(p);
    }
    *amaster = sv[0];
    return pid;

fail:
    if (pc) pty_closefn(pc);
    if (in_rd) CloseHandle(in_rd);
    if (in_wr) CloseHandle(in_wr);
    if (out_rd) CloseHandle(out_rd);
    if (out_wr) CloseHandle(out_wr);
    if (sv[0] != -1) { rpc_close(sv[0]); rpc_close(sv[1]); }
    errno = e;
    return -1;
}

int rpc_pty_resize(int master, int cols, int rows)
{
    ptyent *p;
    HRESULT hr = E_HANDLE;
    COORD size;

    if (!pty_resizefn) { errno = ENOSYS; return -1; }
    size.X = pty_dim(cols, 80);
    size.Y = pty_dim(rows, 24);
    AcquireSRWLockShared(&pty_lock);
    for (p = pty_list; p; p = p->next)
        if (p->master == master && p->pc) { hr = pty_resizefn(p->pc, size); break; }
    ReleaseSRWLockShared(&pty_lock);
    if (hr == E_HANDLE) { errno = ENOTTY; return -1; }
    if (FAILED(hr)) { errno = EINVAL; return -1; }
    return 0;
}
int rpc_daemon(int nochdir, int noclose)                 { (void)nochdir; (void)noclose; errno = ENOSYS; return -1; }

/* There is no fork(), so there is nothing for atfork handlers to do. */
int rpc_pthread_atfork(void (*prepare)(void), void (*parent)(void), void (*child)(void))
{
    (void)prepare; (void)parent; (void)child;
    return 0;
}

pid_t rpc_getppid(void)
{
    static pid_t ppid = -1;
    if (ppid == -1)
    {
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        PROCESSENTRY32W pe;
        DWORD me = GetCurrentProcessId();
        pid_t found = 0;
        if (snap != INVALID_HANDLE_VALUE)
        {
            pe.dwSize = sizeof(pe);
            if (Process32FirstW(snap, &pe))
                do
                    if (pe.th32ProcessID == me) { found = (pid_t)pe.th32ParentProcessID; break; }
                while (Process32NextW(snap, &pe));
            CloseHandle(snap);
        }
        ppid = found;
    }
    return ppid;
}

/* ======================================================================
 * 10. strings, time, environment
 * ====================================================================== */

char *rpc_strcasestr(const char *hay, const char *needle)
{
    size_t n = strlen(needle);
    if (!n) return (char *)hay;
    for (; *hay; hay++)
        if (tolower((unsigned char)*hay) == tolower((unsigned char)*needle) &&
            !_strnicmp(hay, needle, n))
            return (char *)hay;
    return NULL;
}

/* random()/srandom(): splitmix64, one shared state like POSIX's.  As with
   POSIX random(), not for cryptographic use. */
static volatile LONG64 random_state = 1;

void rpc_srandom(unsigned int seed)
{
    InterlockedExchange64(&random_state, (LONG64)seed);
}

long rpc_random(void)
{
    unsigned long long z = (unsigned long long)InterlockedAdd64(&random_state, (LONG64)0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    z ^= z >> 31;
    return (long)(z >> 33);       /* 31 bits */
}

void *rpc_memmem(const void *hay, size_t hlen, const void *needle, size_t nlen)
{
    const unsigned char *h = (const unsigned char *)hay, *n = (const unsigned char *)needle, *end;
    if (!nlen) return (void *)hay;
    if (hlen < nlen) return NULL;
    end = h + hlen - nlen;
    for (; h <= end; h++)
    {
        h = (const unsigned char *)memchr(h, n[0], (size_t)(end - h) + 1);
        if (!h) return NULL;
        if (!memcmp(h, n, nlen)) return (void *)h;
    }
    return NULL;
}

char *rpc_strsep(char **sp, const char *delim)
{
    char *s = *sp, *e;
    if (!s) return NULL;
    e = s + strcspn(s, delim);
    if (*e) { *e = 0; *sp = e + 1; }
    else *sp = NULL;
    return s;
}

ssize_t rpc_getdelim(char **line, size_t *cap, int delim, FILE *fp)
{
    size_t len = 0;
    int c;

    if (!line || !cap || !fp) { errno = EINVAL; return -1; }
    if (!*line || !*cap)
    {
        /* realloc: a buffer handed in with a zero capacity is still the caller's */
        char *n = (char *)realloc(*line, 128);
        if (!n) { errno = ENOMEM; return -1; }
        *line = n;
        *cap = 128;
    }
    /* one lock for the line, not one for each character */
    _lock_file(fp);
    while ((c = _getc_nolock(fp)) != EOF)
    {
        if (len + 2 > *cap)
        {
            size_t ncap = *cap * 2;
            char *n = (char *)realloc(*line, ncap);
            if (!n) { ungetc(c, fp); (*line)[len] = 0; _unlock_file(fp); errno = ENOMEM; return -1; }
            *line = n;
            *cap = ncap;
        }
        (*line)[len++] = (char)c;
        if (c == delim) break;
    }
    _unlock_file(fp);
    (*line)[len] = 0;
    return (len == 0 && c == EOF) ? -1 : (ssize_t)len;
}

ssize_t rpc_getline(char **line, size_t *cap, FILE *fp) { return rpc_getdelim(line, cap, '\n', fp); }

/* days since 1970-01-01 for a proleptic Gregorian date (Howard Hinnant) */
static long long days_from_civil(long long y, unsigned m, unsigned d)
{
    long long era;
    unsigned yoe, doy, doe;
    y -= m <= 2;
    era = (y >= 0 ? y : y - 399) / 400;
    yoe = (unsigned)(y - era * 400);
    doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (long long)doe - 719468;
}

/* inverse of days_from_civil */
static void civil_from_days(long long z, long long *y, unsigned *m, unsigned *d)
{
    long long era;
    unsigned doe, yoe, doy, mp;
    z += 719468;
    era = (z >= 0 ? z : z - 146096) / 146097;
    doe = (unsigned)(z - era * 146097);
    yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    mp = (5 * doy + 2) / 153;
    *d = doy - (153 * mp + 2) / 5 + 1;
    *m = mp < 10 ? mp + 3 : mp - 9;
    *y = (long long)yoe + era * 400 + (*m <= 2);
}

/* the broken-down fields as seconds since the epoch, read as UTC; out of
   range fields are carried over, as timegm() does */
static long long tm_fields_to_secs(const struct tm *tm)
{
    long long y = (long long)tm->tm_year + 1900, mon = tm->tm_mon;
    y += mon / 12;
    mon %= 12;
    if (mon < 0) { mon += 12; y--; }
    return days_from_civil(y, (unsigned)mon + 1, 1) * 86400LL
         + (long long)(tm->tm_mday - 1) * 86400LL
         + (long long)tm->tm_hour * 3600LL + (long long)tm->tm_min * 60LL + tm->tm_sec;
}

struct tm *rpc_gmtime_r(const time_t *tp, struct tm *out)
{
    long long t = (long long)*tp, days = t / 86400, secs = t % 86400, y;
    unsigned m, d;

    if (secs < 0) { secs += 86400; days--; }
    civil_from_days(days, &y, &m, &d);
    if (y - 1900 > INT_MAX || y - 1900 < INT_MIN) { errno = EOVERFLOW; return NULL; }
    out->tm_year = (int)(y - 1900);
    out->tm_mon = (int)m - 1;
    out->tm_mday = (int)d;
    out->tm_hour = (int)(secs / 3600);
    out->tm_min = (int)(secs / 60 % 60);
    out->tm_sec = (int)(secs % 60);
    out->tm_wday = (int)(((days % 7) + 11) % 7);        /* 1970-01-01 was a Thursday */
    out->tm_yday = (int)(days - days_from_civil(y, 1, 1));
    out->tm_isdst = 0;
    out->tm_gmtoff = 0;
    out->tm_zone = "GMT";
    return out;
}

/* The CRT's zone names are long ("Pacific Standard Time"); abbreviate
   them by initials, as most systems print them ("PST"). */
static const char *zone_abbrev(int dst)
{
    static __thread char names[2][16];
    char full[128], *p, *o;
    size_t len = 0;
    int i = dst ? 1 : 0;

    o = names[i];
    if (_get_tzname(&len, full, sizeof(full), i) != 0) full[0] = 0;
    if (!strchr(full, ' ')) snprintf(names[i], sizeof(names[i]), "%s", full);
    else
    {
        for (p = full; *p && o < names[i] + sizeof(names[i]) - 1; p++)
            if ((p == full || p[-1] == ' ') && isalpha((unsigned char)*p)) *o++ = (char)toupper((unsigned char)*p);
        *o = 0;
    }
    return names[i];
}

/* rampart supplies local time from the tz database it ships (rp_tz.c):
   offset, daylight flag and abbreviation at a UTC time, 0 on success. */
static rpc_localtime_provider local_provider = NULL;

void rpc_set_localtime_provider(rpc_localtime_provider fn)
{
    local_provider = fn;
}

/* What Windows itself knows about local time at t: SystemTimeToTz-
   SpecificLocalTimeEx() applies the rule in force in t's year (the C
   runtime applies today's rule to every year).  0 on success. */
static int windows_local(time_t t, long *gmtoff, int *isdst)
{
    unsigned long long ft64;
    FILETIME ft;
    SYSTEMTIME utc, loc;
    TIME_ZONE_INFORMATION tzi;
    long long lsecs;

    if (t < -11644473600LL || t > 910692730085LL) return -1;       /* FILETIME/SYSTEMTIME range */
    ft64 = ((unsigned long long)(t + 11644473600LL)) * 10000000ULL;
    ft.dwLowDateTime = (DWORD)(ft64 & 0xffffffff);
    ft.dwHighDateTime = (DWORD)(ft64 >> 32);
    if (!FileTimeToSystemTime(&ft, &utc)) return -1;
    if (!SystemTimeToTzSpecificLocalTimeEx(NULL, &utc, &loc)) return -1;
    lsecs = days_from_civil(loc.wYear, loc.wMonth, loc.wDay) * 86400LL +
            loc.wHour * 3600LL + loc.wMinute * 60LL + loc.wSecond;
    *gmtoff = (long)(lsecs - (long long)t);
    *isdst = 0;
    if (GetTimeZoneInformationForYear(loc.wYear, NULL, &tzi))
        *isdst = *gmtoff != -(long)(tzi.Bias + tzi.StandardBias) * 60;
    return 0;
}

struct tm *rpc_localtime_r(const time_t *tp, struct tm *out)
{
    long off = 0;
    int dst = 0;
    const char *abbr = NULL;
    time_t shifted;

    if (local_provider && local_provider(*tp, &off, &dst, &abbr) == 0)
        ;                               /* from the tz database */
    else if (windows_local(*tp, &off, &dst) == 0)
        abbr = zone_abbrev(dst);
    else
    {
        /* outside what Windows converts: the zone's standard offset */
        long west = 0;
        _tzset();
        _get_timezone(&west);
        off = -west;
        dst = 0;
        abbr = zone_abbrev(0);
    }
    shifted = *tp + off;
    if (!rpc_gmtime_r(&shifted, out)) return NULL;
    out->tm_isdst = dst;
    out->tm_gmtoff = off;
    out->tm_zone = abbr;
    return out;
}

struct tm *rpc_gmtime(const time_t *t)
{
    static __thread struct tm buf;
    return rpc_gmtime_r(t, &buf);
}

struct tm *rpc_localtime(const time_t *t)
{
    static __thread struct tm buf;
    return rpc_localtime_r(t, &buf);
}

time_t rpc_timegm(struct tm *tm)
{
    time_t t = (time_t)tm_fields_to_secs(tm);
    struct tm out;
    /* normalize the caller's struct, as timegm() does */
    if (rpc_gmtime_r(&t, &out)) *tm = out;
    return t;
}

time_t rpc_mktime(struct tm *tm)
{
    /* The inverse of rpc_localtime_r(): find t whose local fields are the
       given ones.  Start from the fields read as UTC, correct by the zone
       offset found there, and repeat (two rounds settle it except inside a
       daylight-saving gap, where the result is the time just past it, as
       with glibc). */
    long long want = tm_fields_to_secs(tm);
    int hint = tm->tm_isdst, i;
    struct tm x;
    time_t t = (time_t)want;

    for (i = 0; i < 3; i++)
    {
        if (!rpc_localtime_r(&t, &x)) return (time_t)-1;
        if (tm_fields_to_secs(&x) == want) break;
        t += (time_t)(want - tm_fields_to_secs(&x));
    }
    /* a local time that occurs twice (clocks set back): tm_isdst chooses */
    if (hint >= 0 && rpc_localtime_r(&t, &x) && (x.tm_isdst > 0) != (hint > 0))
    {
        time_t alt[2];
        alt[0] = t - 3600;
        alt[1] = t + 3600;
        for (i = 0; i < 2; i++)
        {
            struct tm y;
            if (rpc_localtime_r(&alt[i], &y) && tm_fields_to_secs(&y) == want && (y.tm_isdst > 0) == (hint > 0))
            {
                t = alt[i];
                break;
            }
        }
    }
    if (!rpc_localtime_r(&t, tm)) return (time_t)-1;
    return t;
}

char *rpc_asctime(const struct tm *tm)
{
    rpc_crt_tm c;
    memcpy(&c, tm, sizeof(c));
    return asctime(&c);
}

static const char *const sf_wday[] = { "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday" };
static const char *const sf_mon[] = { "January", "February", "March", "April", "May", "June", "July",
                                      "August", "September", "October", "November", "December" };

/* ISO 8601 week number (1-53) and the year it belongs to */
static int iso_weeks_in(long long y)
{
    long long p = (y + y / 4 - y / 100 + y / 400) % 7, q;
    y--;
    q = (y + y / 4 - y / 100 + y / 400) % 7;
    return (p == 4 || q == 3) ? 53 : 52;
}

static int iso_week(const struct tm *tm, long long *isoyear)
{
    long long y = (long long)tm->tm_year + 1900;
    int wd = (tm->tm_wday + 6) % 7;                 /* Monday = 0 */
    int w = (tm->tm_yday - wd + 10) / 7;

    if (w < 1) { y--; w = iso_weeks_in(y); }
    else if (w == 53 && iso_weeks_in(y) < 53) { y++; w = 1; }
    *isoyear = y;
    return w;
}

/* strftime() as glibc does it in the "C" locale, written out here rather
   than passed to UCRT's: that one takes %c %x %X and the names from the
   Windows user locale ("1/1/1970 4:00:00 PM"), which rpc_strptime() and
   nl_langinfo() do not read back; rejects a year past 9999 or an unknown
   conversion by failing the whole call; and takes %z %Z from the current
   zone, not the struct.  The GNU conversions %k %l %P %s, the - _ 0 ^ #
   flags and a field width work; %E and %O are accepted and ignored; an
   unknown conversion is copied as is. */
size_t rpc_strftime(char *buf, size_t max, const char *fmt, const struct tm *tm)
{
    size_t len = 0;
    const char *f = fmt;

    while (*f)
    {
        char tmp[256], flag = 0, conv;
        const char *start = f;
        int width = 0, numeric = 0, n = 0;

        if (*f != '%')
        {
            if (len + 1 >= max) return 0;
            buf[len++] = *f++;
            continue;
        }
        f++;
        if (*f == '-' || *f == '_' || *f == '0' || *f == '^' || *f == '#') flag = *f++;
        while (isdigit((unsigned char)*f)) width = width * 10 + (*f++ - '0');
        if (*f == 'E' || *f == 'O') f++;
        if (!(conv = *f))
        {
            /* an unfinished conversion at the end is copied as written */
            size_t rest = strlen(start);
            if (len + rest >= max) return 0;
            memcpy(buf + len, start, rest);
            len += rest;
            break;
        }
        f++;

        switch (conv)
        {
            case 'z':
            {
                long off = tm->tm_gmtoff, a = off < 0 ? -off : off;
                n = snprintf(tmp, sizeof(tmp), "%c%02ld%02ld", off < 0 ? '-' : '+', a / 3600, a / 60 % 60);
                break;
            }
            case 'Z': n = snprintf(tmp, sizeof(tmp), "%s", tm->tm_zone ? tm->tm_zone : ""); break;
            case 's': n = snprintf(tmp, sizeof(tmp), "%lld", tm_fields_to_secs(tm) - (long long)tm->tm_gmtoff); break;
            case 'k': n = snprintf(tmp, sizeof(tmp), "%2d", tm->tm_hour); numeric = 1; break;
            case 'l': n = snprintf(tmp, sizeof(tmp), "%2d", tm->tm_hour % 12 ? tm->tm_hour % 12 : 12); numeric = 1; break;
            case 'e': n = snprintf(tmp, sizeof(tmp), "%2d", tm->tm_mday); numeric = 1; break;
            case 'P': n = snprintf(tmp, sizeof(tmp), "%s", tm->tm_hour < 12 ? "am" : "pm"); break;
            case '%': tmp[0] = '%'; n = 1; break;
            case 'a': n = snprintf(tmp, sizeof(tmp), "%.3s", sf_wday[((tm->tm_wday % 7) + 7) % 7]); break;
            case 'A': n = snprintf(tmp, sizeof(tmp), "%s", sf_wday[((tm->tm_wday % 7) + 7) % 7]); break;
            case 'b':
            case 'h': n = snprintf(tmp, sizeof(tmp), "%.3s", sf_mon[((tm->tm_mon % 12) + 12) % 12]); break;
            case 'B': n = snprintf(tmp, sizeof(tmp), "%s", sf_mon[((tm->tm_mon % 12) + 12) % 12]); break;
            case 'p': n = snprintf(tmp, sizeof(tmp), "%s", tm->tm_hour < 12 ? "AM" : "PM"); break;
            case 'c': n = (int)rpc_strftime(tmp, sizeof(tmp), "%a %b %e %H:%M:%S %Y", tm); break;
            case 'D':
            case 'x': n = (int)rpc_strftime(tmp, sizeof(tmp), "%m/%d/%y", tm); break;
            case 'F': n = (int)rpc_strftime(tmp, sizeof(tmp), "%Y-%m-%d", tm); break;
            case 'r': n = (int)rpc_strftime(tmp, sizeof(tmp), "%I:%M:%S %p", tm); break;
            case 'R': n = (int)rpc_strftime(tmp, sizeof(tmp), "%H:%M", tm); break;
            case 'T':
            case 'X': n = (int)rpc_strftime(tmp, sizeof(tmp), "%H:%M:%S", tm); break;
            case 'n': tmp[0] = '\n'; n = 1; break;
            case 't': tmp[0] = '\t'; n = 1; break;
            case 'Y': n = snprintf(tmp, sizeof(tmp), "%lld", (long long)tm->tm_year + 1900); numeric = 1; break;
            case 'C':
            {
                long long y = (long long)tm->tm_year + 1900, c = y / 100;
                if (y < 0 && y % 100) c--;                      /* floor */
                n = snprintf(tmp, sizeof(tmp), "%02lld", c);
                numeric = 1;
                break;
            }
            case 'y':
            {
                long long y = ((long long)tm->tm_year + 1900) % 100;
                if (y < 0) y += 100;
                n = snprintf(tmp, sizeof(tmp), "%02lld", y);
                numeric = 1;
                break;
            }
            case 'd': n = snprintf(tmp, sizeof(tmp), "%02d", tm->tm_mday); numeric = 1; break;
            case 'H': n = snprintf(tmp, sizeof(tmp), "%02d", tm->tm_hour); numeric = 1; break;
            case 'I': n = snprintf(tmp, sizeof(tmp), "%02d", tm->tm_hour % 12 ? tm->tm_hour % 12 : 12); numeric = 1; break;
            case 'j': n = snprintf(tmp, sizeof(tmp), "%03d", tm->tm_yday + 1); numeric = 1; break;
            case 'm': n = snprintf(tmp, sizeof(tmp), "%02d", tm->tm_mon + 1); numeric = 1; break;
            case 'M': n = snprintf(tmp, sizeof(tmp), "%02d", tm->tm_min); numeric = 1; break;
            case 'S': n = snprintf(tmp, sizeof(tmp), "%02d", tm->tm_sec); numeric = 1; break;
            case 'u': n = snprintf(tmp, sizeof(tmp), "%d", tm->tm_wday == 0 ? 7 : tm->tm_wday); numeric = 1; break;
            case 'w': n = snprintf(tmp, sizeof(tmp), "%d", tm->tm_wday); numeric = 1; break;
            case 'U': n = snprintf(tmp, sizeof(tmp), "%02d", (tm->tm_yday + 7 - tm->tm_wday) / 7); numeric = 1; break;
            case 'W': n = snprintf(tmp, sizeof(tmp), "%02d", (tm->tm_yday + 7 - (tm->tm_wday + 6) % 7) / 7); numeric = 1; break;
            case 'V':
            case 'G':
            case 'g':
            {
                long long iy;
                int w = iso_week(tm, &iy);
                if (conv == 'V') n = snprintf(tmp, sizeof(tmp), "%02d", w);
                else if (conv == 'G') n = snprintf(tmp, sizeof(tmp), "%lld", iy);
                else n = snprintf(tmp, sizeof(tmp), "%02lld", ((iy % 100) + 100) % 100);
                numeric = 1;
                break;
            }
            default:
                /* not a conversion: copy it as written */
                n = (int)(f - start);
                if (n >= (int)sizeof(tmp)) n = (int)sizeof(tmp) - 1;
                memcpy(tmp, start, (size_t)n);
                flag = 0;
                width = 0;
        }
        if (n < 0) n = 0;
        if (n >= (int)sizeof(tmp)) n = (int)sizeof(tmp) - 1;
        tmp[n] = 0;

        if (numeric && (flag == '-' || flag == '_' || flag == '0'))
        {
            int i = 0;
            while (i < n - 1 && (tmp[i] == '0' || tmp[i] == ' ')) i++;
            if (flag == '-') { memmove(tmp, tmp + i, (size_t)(n - i + 1)); n -= i; }
            else
            {
                int j;
                for (j = 0; j < i; j++) tmp[j] = flag == '_' ? ' ' : '0';
            }
        }
        if (flag == '^' || flag == '#')
        {
            int i;
            for (i = 0; i < n; i++) tmp[i] = (char)toupper((unsigned char)tmp[i]);
        }
        if (width > n && width < (int)sizeof(tmp) && flag != '-')
        {
            char pad = (numeric && flag != '_') ? '0' : ' ';
            memmove(tmp + (width - n), tmp, (size_t)n + 1);
            memset(tmp, pad, (size_t)(width - n));
            n = width;
        }
        if (len + (size_t)n >= max) return 0;
        memcpy(buf + len, tmp, (size_t)n);
        len += (size_t)n;
    }
    if (len >= max) return 0;
    buf[len] = 0;
    return len;
}

static const char *const wday_names[] = { "sunday", "monday", "tuesday", "wednesday", "thursday", "friday", "saturday" };
static const char *const mon_names[] = { "january", "february", "march", "april", "may", "june", "july",
                                         "august", "september", "october", "november", "december" };

/* match a full or 3-letter name, case-insensitively */
static int match_name(const char **sp, const char *const *names, int n)
{
    int i;
    for (i = 0; i < n; i++)
    {
        size_t full = strlen(names[i]);
        if (!_strnicmp(*sp, names[i], full)) { *sp += full; return i; }
    }
    for (i = 0; i < n; i++)
        if (!_strnicmp(*sp, names[i], 3)) { *sp += 3; return i; }
    return -1;
}

static int read_num(const char **sp, int maxdigits, int lo, int hi, int *out)
{
    const char *s = *sp;
    int v = 0, n = 0, neg = 0;
    while (isspace((unsigned char)*s)) s++;
    if (*s == '-' || *s == '+') { neg = *s == '-'; s++; }
    while (n < maxdigits && isdigit((unsigned char)*s)) { v = v * 10 + (*s++ - '0'); n++; }
    if (!n) return 0;
    if (neg) v = -v;
    if (v < lo || v > hi) return 0;
    *sp = s;
    *out = v;
    return 1;
}

/* the conversions; rpc_strptime() below completes the struct */
#define SP_MON  1
#define SP_MDAY 2
#define SP_YDAY 4
#define SP_YEAR 8
static char *strptime_inner(const char *s, const char *fmt, struct tm *tm, unsigned *have)
{
    int v, century = -1, yy = -1, pm = -1;

    while (*fmt)
    {
        if (isspace((unsigned char)*fmt))
        {
            while (isspace((unsigned char)*s)) s++;
            fmt++;
            continue;
        }
        if (*fmt != '%')
        {
            if (*s++ != *fmt++) return NULL;
            continue;
        }
        fmt++;
        if (*fmt == 'E' || *fmt == 'O') fmt++;
        switch (*fmt++)
        {
            case '%': if (*s++ != '%') return NULL; break;
            case 'n':
            case 't': while (isspace((unsigned char)*s)) s++; break;
            case 'a':
            case 'A':
                while (isspace((unsigned char)*s)) s++;
                if ((v = match_name(&s, wday_names, 7)) < 0) return NULL;
                tm->tm_wday = v;
                break;
            case 'b':
            case 'B':
            case 'h':
                while (isspace((unsigned char)*s)) s++;
                if ((v = match_name(&s, mon_names, 12)) < 0) return NULL;
                tm->tm_mon = v;
                *have |= SP_MON;
                break;
            case 'c': if (!(s = strptime_inner(s, "%a %b %e %H:%M:%S %Y", tm, have))) return NULL; break;
            case 'D': if (!(s = strptime_inner(s, "%m/%d/%y", tm, have))) return NULL; break;
            case 'F': if (!(s = strptime_inner(s, "%Y-%m-%d", tm, have))) return NULL; break;
            case 'r': if (!(s = strptime_inner(s, "%I:%M:%S %p", tm, have))) return NULL; break;
            case 'R': if (!(s = strptime_inner(s, "%H:%M", tm, have))) return NULL; break;
            case 'T': if (!(s = strptime_inner(s, "%H:%M:%S", tm, have))) return NULL; break;
            case 'x': if (!(s = strptime_inner(s, "%m/%d/%y", tm, have))) return NULL; break;
            case 'X': if (!(s = strptime_inner(s, "%H:%M:%S", tm, have))) return NULL; break;
            case 'C': if (!read_num(&s, 2, 0, 99, &century)) return NULL; break;
            case 'd':
            case 'e': if (!read_num(&s, 2, 1, 31, &tm->tm_mday)) return NULL; *have |= SP_MDAY; break;
            case 'H':
            case 'k': if (!read_num(&s, 2, 0, 23, &tm->tm_hour)) return NULL; break;
            case 'I':
            case 'l': if (!read_num(&s, 2, 1, 12, &tm->tm_hour)) return NULL; if (tm->tm_hour == 12) tm->tm_hour = 0; if (pm == 1) tm->tm_hour += 12; break;
            case 'j': if (!read_num(&s, 3, 1, 366, &v)) return NULL; tm->tm_yday = v - 1; *have |= SP_YDAY; break;
            case 'm': if (!read_num(&s, 2, 1, 12, &v)) return NULL; tm->tm_mon = v - 1; *have |= SP_MON; break;
            case 'M': if (!read_num(&s, 2, 0, 59, &tm->tm_min)) return NULL; break;
            case 'S': if (!read_num(&s, 2, 0, 61, &tm->tm_sec)) return NULL; break;
            case 'p':
            case 'P':
                while (isspace((unsigned char)*s)) s++;
                if (!_strnicmp(s, "am", 2)) pm = 0;
                else if (!_strnicmp(s, "pm", 2)) pm = 1;
                else return NULL;
                s += 2;
                if (pm && tm->tm_hour < 12) tm->tm_hour += 12;
                break;
            case 's':
            {
                long long secs = 0;
                int neg = 0, n = 0;
                time_t t;
                while (isspace((unsigned char)*s)) s++;
                if (*s == '-') { neg = 1; s++; }
                while (isdigit((unsigned char)*s)) { secs = secs * 10 + (*s++ - '0'); n++; }
                if (!n) return NULL;
                t = (time_t)(neg ? -secs : secs);
                if (!rpc_localtime_r(&t, tm)) return NULL;
                break;
            }
            case 'u': if (!read_num(&s, 1, 1, 7, &v)) return NULL; tm->tm_wday = v % 7; break;
            case 'w': if (!read_num(&s, 1, 0, 6, &tm->tm_wday)) return NULL; break;
            case 'U':
            case 'W':
            case 'V': if (!read_num(&s, 2, 0, 53, &v)) return NULL; break;
            case 'g': if (!read_num(&s, 2, 0, 99, &v)) return NULL; break;
            case 'G': if (!read_num(&s, 4, 0, 9999, &v)) return NULL; break;
            case 'y': if (!read_num(&s, 2, 0, 99, &yy)) return NULL; break;
            case 'Y': if (!read_num(&s, 4, -9999, 9999, &v)) return NULL; tm->tm_year = v - 1900; yy = -1; century = -1; *have |= SP_YEAR; break;
            case 'z':
            {
                int sign, hh, mm = 0;
                while (isspace((unsigned char)*s)) s++;
                if (*s == 'Z' || *s == 'z') { s++; tm->tm_gmtoff = 0; break; }
                if (*s != '+' && *s != '-') return NULL;
                sign = *s++ == '-' ? -1 : 1;
                if (!isdigit((unsigned char)s[0]) || !isdigit((unsigned char)s[1])) return NULL;
                hh = (s[0] - '0') * 10 + (s[1] - '0');
                s += 2;
                if (*s == ':') s++;
                if (isdigit((unsigned char)s[0]) && isdigit((unsigned char)s[1]))
                {
                    mm = (s[0] - '0') * 10 + (s[1] - '0');
                    s += 2;
                }
                tm->tm_gmtoff = sign * (hh * 3600L + mm * 60L);
                break;
            }
            case 'Z': while (isalpha((unsigned char)*s)) s++; break;
            default: return NULL;
        }
    }
    if (yy >= 0 || century >= 0) *have |= SP_YEAR;
    if (yy >= 0)
        tm->tm_year = century >= 0 ? century * 100 + yy - 1900 : (yy < 69 ? yy + 100 : yy);
    else if (century >= 0)
        tm->tm_year = century * 100 - 1900;
    return (char *)s;
}

/* strptime() for the C locale, covering the conversions glibc documents.
   %z stores the offset in tm_gmtoff, as glibc does.  As glibc also does,
   the fields the input implies are filled in: month and day of month from
   a day of the year (%j), and the weekday and day of the year from a date. */
char *rpc_strptime(const char *s, const char *fmt, struct tm *tm)
{
    static const int cum[2][13] = { { 0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334, 365 },
                                    { 0, 31, 60, 91, 121, 152, 182, 213, 244, 274, 305, 335, 366 } };
    unsigned have = 0;
    char *end = strptime_inner(s, fmt, tm, &have);
    long long y;
    int leap;

    if (!end) return NULL;
    y = (long long)tm->tm_year + 1900;
    leap = (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
    if ((have & SP_YDAY) && !(have & (SP_MON | SP_MDAY)))
    {
        int m = 0;
        if (tm->tm_yday >= 0 && tm->tm_yday < cum[leap][12])
        {
            while (m < 11 && tm->tm_yday >= cum[leap][m + 1]) m++;
            tm->tm_mon = m;
            tm->tm_mday = tm->tm_yday - cum[leap][m] + 1;
            have |= SP_MON | SP_MDAY;
        }
    }
    if ((have & (SP_MON | SP_MDAY)) == (SP_MON | SP_MDAY) && tm->tm_mon >= 0 && tm->tm_mon < 12)
    {
        long long days = days_from_civil(y, (unsigned)tm->tm_mon + 1, (unsigned)tm->tm_mday);
        tm->tm_wday = (int)(((days % 7) + 11) % 7);         /* 1970-01-01 was a Thursday */
        if (!(have & SP_YDAY))
            tm->tm_yday = cum[leap][tm->tm_mon] + tm->tm_mday - 1;
    }
    return end;
}

void rpc_setproctitle(const char *fmt, ...)
{
    (void)fmt;
}

/* pthread_delay_np() is winpthreads' cancellable sleep */
int rpc_usleep(useconds_t usec)
{
    struct timespec ts;
    ts.tv_sec = (time_t)(usec / 1000000);
    ts.tv_nsec = (long)(usec % 1000000) * 1000L;
    if (usec < 50000)
    {
        rpc_timer_short_begin();
        pthread_delay_np(&ts);
        rpc_timer_short_end();
        return 0;
    }
    pthread_delay_np(&ts);
    return 0;
}

unsigned int rpc_sleep(unsigned int seconds)
{
    struct timespec ts;
    ts.tv_sec = (time_t)seconds;
    ts.tv_nsec = 0;
    pthread_delay_np(&ts);
    return 0;
}

/* strerror() in glibc's words.  The C runtime here says the same thing
   differently ("Filename too long", "connection refused", "Not enough
   space"), and a script that tests an error message -- or a test that
   compares one -- should not have to know the platform. */
char *rpc_strerror(int err)
{
    switch (err)
    {
        case EPERM:           return "Operation not permitted";
        case ENOENT:          return "No such file or directory";
        case ESRCH:           return "No such process";
        case EINTR:           return "Interrupted system call";
        case EIO:             return "Input/output error";
        case ENXIO:           return "No such device or address";
        case E2BIG:           return "Argument list too long";
        case ENOEXEC:         return "Exec format error";
        case EBADF:           return "Bad file descriptor";
        case ECHILD:          return "No child processes";
        case EAGAIN:          return "Resource temporarily unavailable";
        case ENOMEM:          return "Cannot allocate memory";
        case EACCES:          return "Permission denied";
        case EFAULT:          return "Bad address";
        case EBUSY:           return "Device or resource busy";
        case EEXIST:          return "File exists";
        case EXDEV:           return "Invalid cross-device link";
        case ENODEV:          return "No such device";
        case ENOTDIR:         return "Not a directory";
        case EISDIR:          return "Is a directory";
        case EINVAL:          return "Invalid argument";
        case ENFILE:          return "Too many open files in system";
        case EMFILE:          return "Too many open files";
        case ENOTTY:          return "Inappropriate ioctl for device";
        case EFBIG:           return "File too large";
        case ENOSPC:          return "No space left on device";
        case ESPIPE:          return "Illegal seek";
        case EROFS:           return "Read-only file system";
        case EMLINK:          return "Too many links";
        case EPIPE:           return "Broken pipe";
        case EDOM:            return "Numerical argument out of domain";
        case ERANGE:          return "Numerical result out of range";
        case EDEADLK:         return "Resource deadlock avoided";
        case ENAMETOOLONG:    return "File name too long";
        case ENOLCK:          return "No locks available";
        case ENOSYS:          return "Function not implemented";
        case ENOTEMPTY:       return "Directory not empty";
        case EILSEQ:          return "Invalid or incomplete multibyte or wide character";
        case EADDRINUSE:      return "Address already in use";
        case EADDRNOTAVAIL:   return "Cannot assign requested address";
        case EAFNOSUPPORT:    return "Address family not supported by protocol";
        case EALREADY:        return "Operation already in progress";
        case EBADMSG:         return "Bad message";
        case ECANCELED:       return "Operation canceled";
        case ECONNABORTED:    return "Software caused connection abort";
        case ECONNREFUSED:    return "Connection refused";
        case ECONNRESET:      return "Connection reset by peer";
        case EDESTADDRREQ:    return "Destination address required";
        case EHOSTUNREACH:    return "No route to host";
        case EINPROGRESS:     return "Operation now in progress";
        case EISCONN:         return "Transport endpoint is already connected";
        case ELOOP:           return "Too many levels of symbolic links";
        case EMSGSIZE:        return "Message too long";
        case ENETDOWN:        return "Network is down";
        case ENETRESET:       return "Network dropped connection on reset";
        case ENETUNREACH:     return "Network is unreachable";
        case ENOBUFS:         return "No buffer space available";
        case ENOPROTOOPT:     return "Protocol not available";
        case ENOTCONN:        return "Transport endpoint is not connected";
        case ENOTSOCK:        return "Socket operation on non-socket";
        case ENOTSUP:         return "Operation not supported";
#if defined(EOPNOTSUPP) && EOPNOTSUPP != ENOTSUP
        case EOPNOTSUPP:      return "Operation not supported";
#endif
        case EOVERFLOW:       return "Value too large for defined data type";
        case EPROTO:          return "Protocol error";
        case EPROTONOSUPPORT: return "Protocol not supported";
        case EPROTOTYPE:      return "Protocol wrong type for socket";
        case ETIMEDOUT:       return "Connection timed out";
#if defined(EWOULDBLOCK) && EWOULDBLOCK != EAGAIN
        case EWOULDBLOCK:     return "Resource temporarily unavailable";
#endif
        default:              return (strerror)(err);
    }
}

int rpc_strerror_r(int err, char *buf, size_t len)
{
    const char *s = rpc_strerror(err);
    size_t n = strlen(s);
    if (!buf || !len) return ERANGE;
    if (n >= len) { memcpy(buf, s, len - 1); buf[len - 1] = 0; return ERANGE; }
    memcpy(buf, s, n + 1);
    return 0;
}

int rpc_setenv(const char *name, const char *value, int overwrite)
{
    if (!name || !*name || strchr(name, '=')) { errno = EINVAL; return -1; }
    if (!overwrite && getenv(name)) return 0;
    if (!value || !*value)
    {
        /* The C runtime (and SetEnvironmentVariable through it) treats an
           empty value as "remove", but POSIX keeps NAME= as a variable
           that is set and empty.  Set a one-character value, then cut it
           short in the runtime's table, and give the process environment
           block (what child processes inherit) the empty value itself. */
        char *v;
        wchar_t *wn;
        if (_putenv_s(name, " ") != 0) { errno = EINVAL; return -1; }
        if ((v = getenv(name)) != NULL) *v = 0;
        if ((wn = u8_to_w(name)) != NULL)
        {
            SetEnvironmentVariableW(wn, L"");
            free(wn);
        }
        return 0;
    }
    if (_putenv_s(name, value) != 0) { errno = EINVAL; return -1; }
    return 0;
}

int rpc_unsetenv(const char *name)
{
    if (!name || !*name || strchr(name, '=')) { errno = EINVAL; return -1; }
    /* an empty value removes the variable */
    if (_putenv_s(name, "") != 0) { errno = EINVAL; return -1; }
    return 0;
}

/* a temporary file in %TEMP%, deleted when its last handle closes */
static HANDLE temp_file_handle(void)
{
    wchar_t dir[MAX_PATH + 1], path[MAX_PATH + 1];
    HANDLE h;

    if (!GetTempPathW(MAX_PATH + 1, dir) || !GetTempFileNameW(dir, L"rpc", 0, path))
    {
        fail_win();
        return INVALID_HANDLE_VALUE;
    }
    h = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, NULL);
    if (h == INVALID_HANDLE_VALUE) { fail_win(); DeleteFileW(path); }
    return h;
}

static FILE *temp_stream(HANDLE h, int crtflags, const char *mode)
{
    int fd = _open_osfhandle((intptr_t)h, crtflags | _O_BINARY);
    FILE *fp;
    if (fd < 0) { CloseHandle(h); return NULL; }
    if (!(fp = _fdopen(fd, mode))) { _close(fd); return NULL; }
    return fp;
}

/* shm_open()/shm_unlink(), for the one use rampart makes of them: a fresh
   object (O_CREAT), unlinked at once and shared only by inheriting its fd
   (rampart-sql's helper processes, which mmap it).  The object is a
   temporary file deleted when its last handle closes -- in every process,
   so also after a crash -- and opening an existing one by name is not
   supported. */
int rpc_shm_open(const char *name, int oflag, mode_t mode)
{
    HANDLE h;
    int fd;

    (void)name; (void)mode;
    if (!(oflag & O_CREAT)) { errno = ENOSYS; return -1; }
    if ((h = temp_file_handle()) == INVALID_HANDLE_VALUE) return -1;
    fd = _open_osfhandle((intptr_t)h, _O_RDWR | _O_BINARY);
    if (fd < 0) { CloseHandle(h); errno = EMFILE; return -1; }
    return fd;
}

int rpc_shm_unlink(const char *name)
{
    (void)name;   /* nothing to remove: the object has no name to find */
    return 0;
}

FILE *rpc_tmpfile(void)
{
    HANDLE h = temp_file_handle();
    if (h == INVALID_HANDLE_VALUE) return NULL;
    return temp_stream(h, _O_RDWR, "w+b");
}

/* fmemopen(): the CRT's FILE cannot be backed by memory, so the stream is a
   temporary file (deleted on close) holding the buffer's contents.

   Read-only streams are a copy and need nothing more.  For a stream that
   writes, the buffer is brought up to date whenever the stream is flushed
   (fflush(fp), not fflush(NULL), and fclose() -- through rpc_fflush()
   and rpc_fclose()): the bytes before the current position are copied into
   it, followed by a NUL if it fits, as glibc's fmemopen() leaves it.  So
   code that, as is usual, flushes before it looks at the buffer sees what
   was written -- also when the buffer is memory shared with another
   process. */

#define MEMSTREAMS_MAX 256
static struct memstream { FILE *fp; char *buf; size_t size; } memstreams[MEMSTREAMS_MAX];
static int nmemstreams = 0;              /* entries in use, for a fast check */
static SRWLOCK memstreams_lock = SRWLOCK_INIT;

static void memstream_sync(struct memstream *m)
{
    HANDLE h = (HANDLE)_get_osfhandle(_fileno(m->fp));
    LARGE_INTEGER cur, zero;
    long long pos = _ftelli64(m->fp);
    size_t n, off = 0;

    if (pos < 0 || h == INVALID_HANDLE_VALUE)
        return;
    n = (size_t)pos < m->size ? (size_t)pos : m->size;
    zero.QuadPart = 0;
    /* read from the start without disturbing the stream's position */
    if (!SetFilePointerEx(h, zero, &cur, FILE_CURRENT))
        return;
    SetFilePointerEx(h, zero, NULL, FILE_BEGIN);
    while (off < n)
    {
        DWORD got = 0, want = n - off > 0x40000000 ? 0x40000000 : (DWORD)(n - off);
        if (!ReadFile(h, m->buf + off, want, &got, NULL) || !got)
            break;
        off += got;
    }
    SetFilePointerEx(h, cur, NULL, FILE_BEGIN);
    if (n < m->size)
        m->buf[n] = '\0';
}

FILE *rpc_fmemopen(void *buf, size_t size, const char *mode)
{
    HANDLE h;
    DWORD done;
    size_t off = 0, start = 0, len = 0;
    int writes, i;
    FILE *fp;

    if (!mode || !strchr("rwa", mode[0]) || !buf || !size) { errno = EINVAL; return NULL; }
    writes = mode[0] != 'r' || strchr(mode, '+') != NULL;
    if (mode[0] == 'r')
        len = size;                          /* the whole buffer */
    else if (mode[0] == 'a')
        len = start = strnlen((char *)buf, size);  /* up to its first NUL */
    else
        ((char *)buf)[0] = '\0';             /* "w": starts empty */
    if ((h = temp_file_handle()) == INVALID_HANDLE_VALUE) return NULL;
    while (off < len)
    {
        DWORD chunk = len - off > 0x40000000 ? 0x40000000 : (DWORD)(len - off);
        if (!WriteFile(h, (char *)buf + off, chunk, &done, NULL)) { fail_win(); CloseHandle(h); return NULL; }
        off += done;
    }
    {
        LARGE_INTEGER p;
        p.QuadPart = (LONGLONG)(mode[0] == 'r' ? 0 : start);
        SetFilePointerEx(h, p, NULL, FILE_BEGIN);
    }
    if (!writes)
        return temp_stream(h, _O_RDONLY, "rb");
    if (!(fp = temp_stream(h, _O_RDWR, "r+b")))
        return NULL;

    AcquireSRWLockExclusive(&memstreams_lock);
    for (i = 0; i < MEMSTREAMS_MAX && memstreams[i].fp; i++)
        ;
    if (i == MEMSTREAMS_MAX)
    {
        ReleaseSRWLockExclusive(&memstreams_lock);
        fclose(fp);
        errno = EMFILE;
        return NULL;
    }
    memstreams[i].fp = fp;
    memstreams[i].buf = (char *)buf;
    memstreams[i].size = size;
    nmemstreams++;
    ReleaseSRWLockExclusive(&memstreams_lock);
    return fp;
}

int rpc_fflush(FILE *fp)
{
    int r = (fflush)(fp), i;

    /* fflush(NULL) leaves memory streams alone: they belong to threads that
       may be writing to them right now (texis's message streams are
       per-thread) */
    if (!nmemstreams || !fp)
        return r;
    AcquireSRWLockShared(&memstreams_lock);
    for (i = 0; i < MEMSTREAMS_MAX; i++)
        if (memstreams[i].fp == fp)
        {
            memstream_sync(&memstreams[i]);
            break;
        }
    ReleaseSRWLockShared(&memstreams_lock);
    return r;
}

int rpc_fclose(FILE *fp)
{
    int i;

    if (nmemstreams && fp)
    {
        AcquireSRWLockExclusive(&memstreams_lock);
        for (i = 0; i < MEMSTREAMS_MAX; i++)
            if (memstreams[i].fp == fp)
            {
                (fflush)(fp);
                memstream_sync(&memstreams[i]);
                memstreams[i].fp = NULL;
                nmemstreams--;
                break;
            }
        ReleaseSRWLockExclusive(&memstreams_lock);
    }
    return (fclose)(fp);
}

/* --- assignable standard streams --- */

static FILE *std_slots[3];

FILE **rpc_std_slot(int which)
{
    if (which < 0 || which > 2) which = 2;
    if (!std_slots[which]) std_slots[which] = __acrt_iob_func((unsigned)which);
    return &std_slots[which];
}

int rpc_puts(const char *s)
{
    FILE *out = *rpc_std_slot(1);
    if (fputs(s, out) == EOF || fputc('\n', out) == EOF) return EOF;
    return 1;
}

/* --- iconv, to UTF-8 only, on the Windows code page converters --- */

enum { IC_SBCS, IC_DBCS, IC_GB18030, IC_EUCJP, IC_STATEFUL, IC_UTF16LE, IC_UTF16BE, IC_UTF8 };

struct rpc_iconv { UINT cp; int kind; };

static const struct { const char *name; UINT cp; int kind; } iconv_names[] = {
    { "UTF-8", 65001, IC_UTF8 },           { "UTF8", 65001, IC_UTF8 },
    { "UTF-16LE", 1200, IC_UTF16LE },      { "UTF-16BE", 1201, IC_UTF16BE },
    { "WINDOWS-1250", 1250, IC_SBCS },     { "CP1250", 1250, IC_SBCS },
    { "WINDOWS-1251", 1251, IC_SBCS },     { "CP1251", 1251, IC_SBCS },
    { "WINDOWS-1252", 1252, IC_SBCS },     { "CP1252", 1252, IC_SBCS },
    { "WINDOWS-1253", 1253, IC_SBCS },     { "WINDOWS-1254", 1254, IC_SBCS },
    { "WINDOWS-1255", 1255, IC_SBCS },     { "WINDOWS-1256", 1256, IC_SBCS },
    { "WINDOWS-1257", 1257, IC_SBCS },     { "WINDOWS-1258", 1258, IC_SBCS },
    { "ISO-8859-1", 28591, IC_SBCS },      { "ISO-8859-2", 28592, IC_SBCS },
    { "ISO-8859-3", 28593, IC_SBCS },      { "ISO-8859-4", 28594, IC_SBCS },
    { "ISO-8859-5", 28595, IC_SBCS },      { "ISO-8859-6", 28596, IC_SBCS },
    { "ISO-8859-7", 28597, IC_SBCS },      { "ISO-8859-8", 28598, IC_SBCS },
    { "ISO-8859-9", 28599, IC_SBCS },      { "ISO-8859-13", 28603, IC_SBCS },
    { "ISO-8859-15", 28605, IC_SBCS },
    { "KOI8-R", 20866, IC_SBCS },          { "KOI8-U", 21866, IC_SBCS },
    { "MACINTOSH", 10000, IC_SBCS },       { "MAC-CYRILLIC", 10007, IC_SBCS },
    { "SHIFT_JIS", 932, IC_DBCS },         { "CP932", 932, IC_DBCS },
    { "EUC-JP", 20932, IC_EUCJP },         { "ISO-2022-JP", 50220, IC_STATEFUL },
    { "EUC-KR", 949, IC_DBCS },            { "CP949", 949, IC_DBCS },
    { "GBK", 936, IC_DBCS },               { "GB2312", 936, IC_DBCS },
    { "CP936", 936, IC_DBCS },             { "GB18030", 54936, IC_GB18030 },
    { "BIG5", 950, IC_DBCS },              { "BIG5-HKSCS", 950, IC_DBCS },
    { NULL, 0, 0 }
};

iconv_t rpc_iconv_open(const char *tocode, const char *fromcode)
{
    struct rpc_iconv *cd;
    int i;

    if (!tocode || !fromcode || (_stricmp(tocode, "UTF-8") && _stricmp(tocode, "UTF8")))
    {
        errno = EINVAL;
        return (iconv_t)-1;
    }
    for (i = 0; iconv_names[i].name; i++)
        if (!_stricmp(fromcode, iconv_names[i].name)) break;
    if (!iconv_names[i].name ||
        (iconv_names[i].kind != IC_UTF16LE && iconv_names[i].kind != IC_UTF16BE &&
         !IsValidCodePage(iconv_names[i].cp)))
    {
        errno = EINVAL;
        return (iconv_t)-1;
    }
    if (!(cd = (struct rpc_iconv *)malloc(sizeof(*cd)))) { errno = ENOMEM; return (iconv_t)-1; }
    cd->cp = iconv_names[i].cp;
    cd->kind = iconv_names[i].kind;
    return cd;
}

int rpc_iconv_close(iconv_t cd)
{
    if (!cd || cd == (iconv_t)-1) { errno = EBADF; return -1; }
    free(cd);
    return 0;
}

/* Length of the character starting at p: >0 bytes, 0 if it is cut off by
   the end of the input, -1 if p cannot start a character. */
static int ic_char_len(const struct rpc_iconv *cd, const unsigned char *p, size_t left)
{
    unsigned b = p[0], u;
    int need;

    switch (cd->kind)
    {
        case IC_SBCS:
            return 1;
        case IC_UTF8:
            need = b < 0x80 ? 1 : (b >= 0xC2 && b <= 0xDF) ? 2 : (b >= 0xE0 && b <= 0xEF) ? 3
                 : (b >= 0xF0 && b <= 0xF4) ? 4 : -1;
            if (need < 0) return -1;
            if (left < (size_t)need)
            {
                size_t i;
                for (i = 1; i < left; i++) if ((p[i] & 0xC0) != 0x80) return -1;
                return 0;
            }
            return need;
        case IC_DBCS:
            if (!IsDBCSLeadByteEx(cd->cp, (BYTE)b)) return 1;
            return left < 2 ? 0 : 2;
        case IC_GB18030:
            if (b < 0x80) return 1;
            if (b == 0x80 || b == 0xFF) return -1;
            if (left < 2) return 0;
            if (p[1] >= 0x30 && p[1] <= 0x39) return left < 4 ? 0 : 4;
            return 2;
        case IC_EUCJP:
            if (b < 0x80) return 1;
            need = b == 0x8E ? 2 : b == 0x8F ? 3 : (b >= 0xA1 && b <= 0xFE) ? 2 : -1;
            if (need < 0) return -1;
            return left < (size_t)need ? 0 : need;
        case IC_UTF16LE:
        case IC_UTF16BE:
            if (left < 2) return 0;
            u = cd->kind == IC_UTF16LE ? (unsigned)(p[0] | (p[1] << 8)) : (unsigned)((p[0] << 8) | p[1]);
            if (u >= 0xDC00 && u <= 0xDFFF) return -1;
            if (u < 0xD800 || u > 0xDBFF) return 2;
            if (left < 4) return 0;
            u = cd->kind == IC_UTF16LE ? (unsigned)(p[2] | (p[3] << 8)) : (unsigned)((p[2] << 8) | p[3]);
            return (u >= 0xDC00 && u <= 0xDFFF) ? 4 : -1;
        default:
            return (int)(left > INT_MAX ? INT_MAX : left);
    }
}

/* Convert exactly the complete characters in p[0..len) and write UTF-8.
   Returns 0, EILSEQ (something in the run is invalid) or E2BIG. */
static int ic_convert(const struct rpc_iconv *cd, const unsigned char *p, size_t len,
                      char *out, size_t outleft, size_t *written)
{
    wchar_t stackw[512], *w = stackw;
    int n, m, st = 0;

    if (len > INT_MAX) len = INT_MAX;
    if (cd->kind == IC_UTF16LE || cd->kind == IC_UTF16BE)
    {
        size_t i;
        n = (int)(len / 2);
        if (n > 512 && !(w = (wchar_t *)malloc((size_t)n * sizeof(wchar_t)))) return ENOMEM;
        for (i = 0; i < (size_t)n; i++)
            w[i] = cd->kind == IC_UTF16LE ? (wchar_t)(p[2 * i] | (p[2 * i + 1] << 8))
                                          : (wchar_t)((p[2 * i] << 8) | p[2 * i + 1]);
    }
    else
    {
        DWORD flags = (cd->kind == IC_SBCS || cd->kind == IC_STATEFUL) ? 0 : MB_ERR_INVALID_CHARS;
        n = MultiByteToWideChar(cd->cp, flags, (const char *)p, (int)len, NULL, 0);
        if (n <= 0) return EILSEQ;
        if (n > 512 && !(w = (wchar_t *)malloc((size_t)n * sizeof(wchar_t)))) return ENOMEM;
        MultiByteToWideChar(cd->cp, flags, (const char *)p, (int)len, w, n);
    }
    m = WideCharToMultiByte(CP_UTF8, 0, w, n, NULL, 0, NULL, NULL);
    if (n && m <= 0) st = EILSEQ;
    else if ((size_t)m > outleft) st = E2BIG;
    else
    {
        WideCharToMultiByte(CP_UTF8, 0, w, n, out, m, NULL, NULL);
        *written = (size_t)m;
    }
    if (w != stackw) free(w);
    return st;
}

size_t rpc_iconv(iconv_t cd, char **inbuf, size_t *inleft, char **outbuf, size_t *outleft)
{
    if (!cd || cd == (iconv_t)-1) { errno = EBADF; return (size_t)-1; }
    if (!inbuf || !*inbuf) return 0;      /* reset: no state is kept between calls */

    while (*inleft)
    {
        const unsigned char *p = (const unsigned char *)*inbuf;
        size_t run = 0, written = 0, off;
        int stop = 0, l, st;

        /* the longest run of whole characters, up to 64K */
        if (cd->kind == IC_STATEFUL) run = *inleft;
        else
            while (run < *inleft && run < 65536)
            {
                l = ic_char_len(cd, p + run, *inleft - run);
                if (l <= 0) { stop = l == 0 ? EINVAL : EILSEQ; break; }
                run += (size_t)l;
            }

        if (run)
        {
            st = ic_convert(cd, p, run, *outbuf, *outleft, &written);
            if (st == 0)
            {
                *outbuf += written;
                *outleft -= written;
                *inbuf += run;
                *inleft -= run;
            }
            else if (cd->kind == IC_STATEFUL)
            {
                errno = st;
                return (size_t)-1;
            }
            else
            {
                /* one character at a time, to stop exactly at the bad
                   character or where the output runs out */
                for (off = 0; off < run; off += (size_t)l)
                {
                    l = ic_char_len(cd, p + off, run - off);
                    written = 0;
                    st = ic_convert(cd, p + off, (size_t)l, *outbuf, *outleft, &written);
                    if (st) break;
                    *outbuf += written;
                    *outleft -= written;
                }
                *inbuf += off;
                *inleft -= off;
                if (st) { errno = st; return (size_t)-1; }
            }
        }
        if (stop) { errno = stop; return (size_t)-1; }
    }
    return 0;
}

/* ======================================================================
 * 11. system information, users
 * ====================================================================== */

#define RPC_UID 1000
#define RPC_GID 1000

long rpc_sysconf(int name)
{
    MEMORYSTATUSEX ms;
    switch (name)
    {
        case _SC_ARG_MAX:          return 32767;
        case _SC_CHILD_MAX:        return 999;
        case _SC_CLK_TCK:          return 100;
        case _SC_OPEN_MAX:         return CRT_FD_MAX;
        case _SC_PAGESIZE:         return (long)sysinfo.dwPageSize;
        case _SC_NPROCESSORS_CONF:
        case _SC_NPROCESSORS_ONLN: return (long)GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
        case _SC_PHYS_PAGES:
        case _SC_AVPHYS_PAGES:
            ms.dwLength = sizeof(ms);
            if (!GlobalMemoryStatusEx(&ms)) return fail_win();
            return (long)((name == _SC_PHYS_PAGES ? ms.ullTotalPhys : ms.ullAvailPhys) / sysinfo.dwPageSize);
        case _SC_HOST_NAME_MAX:    return HOST_NAME_MAX;
        case _SC_GETPW_R_SIZE_MAX:
        case _SC_GETGR_R_SIZE_MAX: return 4096;
        default:                   errno = EINVAL; return -1;
    }
}

int rpc_getpagesize(void) { return (int)sysinfo.dwPageSize; }

int rpc_gethostname(char *name, size_t len)
{
    wchar_t w[256];
    DWORD n = 256;
    if (!GetComputerNameExW(ComputerNameDnsHostname, w, &n)) return fail_win();
    if (w_to_u8_buf(w, name, len) < 0) { errno = ENAMETOOLONG; return -1; }
    return 0;
}

uid_t rpc_getuid(void) { return RPC_UID; }
gid_t rpc_getgid(void) { return RPC_GID; }
int rpc_setuid(uid_t uid)  { if (uid == RPC_UID) return 0; errno = EPERM; return -1; }
int rpc_setgid(gid_t gid)  { if (gid == RPC_GID) return 0; errno = EPERM; return -1; }
int rpc_initgroups(const char *user, gid_t group) { (void)user; (void)group; errno = EPERM; return -1; }
int rpc_setgroups(size_t n, const gid_t *list)    { (void)n; (void)list; errno = EPERM; return -1; }

static char user_name[256 * 3], user_home[MAX_PATH * 3], user_shell[MAX_PATH * 3];
static INIT_ONCE user_once = INIT_ONCE_STATIC_INIT;

static BOOL CALLBACK user_init(PINIT_ONCE once, PVOID param, PVOID *ctx)
{
    wchar_t w[MAX_PATH];
    DWORD n = 256;
    (void)once; (void)param; (void)ctx;
    if (!GetUserNameW(w, &n) || w_to_u8_buf(w, user_name, sizeof(user_name)) < 0)
        strcpy(user_name, "user");
    n = GetEnvironmentVariableW(L"USERPROFILE", w, MAX_PATH);
    if (!n || n >= MAX_PATH || w_to_u8_buf(w, user_home, sizeof(user_home)) < 0)
        strcpy(user_home, "C:/");
    slashify(user_home);
    n = GetEnvironmentVariableW(L"ComSpec", w, MAX_PATH);
    if (!n || n >= MAX_PATH || w_to_u8_buf(w, user_shell, sizeof(user_shell)) < 0)
        strcpy(user_shell, "C:/Windows/System32/cmd.exe");
    slashify(user_shell);
    return TRUE;
}

static void fill_passwd(struct passwd *pw)
{
    static char empty[] = "";
    InitOnceExecuteOnce(&user_once, user_init, NULL, NULL);
    pw->pw_name = user_name;
    pw->pw_passwd = empty;
    pw->pw_uid = RPC_UID;
    pw->pw_gid = RPC_GID;
    pw->pw_gecos = user_name;
    pw->pw_dir = user_home;
    pw->pw_shell = user_shell;
}

struct passwd *rpc_getpwuid(uid_t uid)
{
    static struct passwd pw;
    if (uid != RPC_UID) return NULL;
    fill_passwd(&pw);
    return &pw;
}

struct passwd *rpc_getpwnam(const char *name)
{
    static struct passwd pw;
    InitOnceExecuteOnce(&user_once, user_init, NULL, NULL);
    if (!name || _stricmp(name, user_name)) return NULL;
    fill_passwd(&pw);
    return &pw;
}

/* copy the static entry's strings into the caller's buffer */
static int passwd_r(struct passwd *src, struct passwd *pw, char *buf, size_t len, struct passwd **res)
{
    char **fields[] = { &pw->pw_name, &pw->pw_passwd, &pw->pw_gecos, &pw->pw_dir, &pw->pw_shell };
    size_t i, used = 0;
    *res = NULL;
    if (!src) return 0;
    *pw = *src;
    for (i = 0; i < sizeof(fields) / sizeof(fields[0]); i++)
    {
        size_t l = strlen(*fields[i]) + 1;
        if (used + l > len) return ERANGE;
        memcpy(buf + used, *fields[i], l);
        *fields[i] = buf + used;
        used += l;
    }
    *res = pw;
    return 0;
}

int rpc_getpwuid_r(uid_t uid, struct passwd *pw, char *buf, size_t len, struct passwd **res)
{
    return passwd_r(rpc_getpwuid(uid), pw, buf, len, res);
}

int rpc_getpwnam_r(const char *name, struct passwd *pw, char *buf, size_t len, struct passwd **res)
{
    return passwd_r(rpc_getpwnam(name), pw, buf, len, res);
}

static struct group *users_group(void)
{
    static struct group g;
    static char gname[] = "users", empty[] = "";
    static char *members[2];
    InitOnceExecuteOnce(&user_once, user_init, NULL, NULL);
    members[0] = user_name;
    members[1] = NULL;
    g.gr_name = gname;
    g.gr_passwd = empty;
    g.gr_gid = RPC_GID;
    g.gr_mem = members;
    return &g;
}

struct group *rpc_getgrgid(gid_t gid)        { return gid == RPC_GID ? users_group() : NULL; }
struct group *rpc_getgrnam(const char *name) { return name && !strcmp(name, "users") ? users_group() : NULL; }

char *rpc_getlogin(void)
{
    InitOnceExecuteOnce(&user_once, user_init, NULL, NULL);
    return user_name;
}

int rpc_uname(struct utsname *u)
{
    typedef LONG (WINAPI *rtl_get_version_fn)(PRTL_OSVERSIONINFOW);
    RTL_OSVERSIONINFOW vi;
    SYSTEM_INFO si;
    rtl_get_version_fn rgv;
    char host[256];

    memset(u, 0, sizeof(*u));
    strcpy(u->sysname, "Windows_NT");
    if (rpc_gethostname(host, sizeof(host)) == 0)
        snprintf(u->nodename, sizeof(u->nodename), "%s", host);

    /* GetVersionEx lies to unmanifested programs; RtlGetVersion does not */
    memset(&vi, 0, sizeof(vi));
    vi.dwOSVersionInfoSize = sizeof(vi);
    rgv = (rtl_get_version_fn)(void *)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion");
    if (rgv && rgv(&vi) == 0)
        snprintf(u->release, sizeof(u->release), "%lu.%lu.%lu", (unsigned long)vi.dwMajorVersion,
                 (unsigned long)vi.dwMinorVersion, (unsigned long)vi.dwBuildNumber);
    else
        strcpy(u->release, "10.0");
    snprintf(u->version, sizeof(u->version), "%s", u->release);

    GetNativeSystemInfo(&si);
    switch (si.wProcessorArchitecture)
    {
        case PROCESSOR_ARCHITECTURE_AMD64: strcpy(u->machine, "x86_64"); break;
        case PROCESSOR_ARCHITECTURE_ARM64: strcpy(u->machine, "aarch64"); break;
        case PROCESSOR_ARCHITECTURE_INTEL: strcpy(u->machine, "i686"); break;
        case PROCESSOR_ARCHITECTURE_ARM:   strcpy(u->machine, "armv7l"); break;
        default:                           strcpy(u->machine, "unknown"); break;
    }
    return 0;
}

char *rpc_nl_langinfo(nl_item item)
{
    switch (item)
    {
        case CODESET:    return (char *)"UTF-8";
        case D_T_FMT:    return (char *)"%a %b %e %H:%M:%S %Y";
        case D_FMT:      return (char *)"%m/%d/%y";
        case T_FMT:      return (char *)"%H:%M:%S";
        case T_FMT_AMPM: return (char *)"%I:%M:%S %p";
        case AM_STR:     return (char *)"AM";
        case PM_STR:     return (char *)"PM";
        case RADIXCHAR:  return (char *)".";
        case THOUSEP:    return (char *)"";
        case YESEXPR:    return (char *)"^[yY]";
        case NOEXPR:     return (char *)"^[nN]";
        default:         return (char *)"";
    }
}

int rpc_getrlimit(int resource, struct rlimit *rl)
{
    if (!rl) { errno = EFAULT; return -1; }
    if (resource == RLIMIT_NOFILE)
    {
        rl->rlim_cur = (rlim_t)_getmaxstdio();
        rl->rlim_max = CRT_FD_MAX;
        return 0;
    }
    if (resource < 0 || resource > RLIMIT_AS) { errno = EINVAL; return -1; }
    rl->rlim_cur = rl->rlim_max = RLIM_INFINITY;
    return 0;
}

int rpc_setrlimit(int resource, const struct rlimit *rl)
{
    if (!rl) { errno = EFAULT; return -1; }
    if (resource == RLIMIT_NOFILE)
    {
        rlim_t want = rl->rlim_cur > CRT_FD_MAX ? CRT_FD_MAX : rl->rlim_cur;
        if (want < 512) want = 512;
#if defined(__has_feature)
#  if __has_feature(address_sanitizer)
#    define RPC_ASAN_BUILD 1
#  endif
#endif
#ifndef RPC_ASAN_BUILD
        /* (not under AddressSanitizer: the C runtime grows a table it
           allocated before ASan took over the heap, which ASan reports as
           a free of memory it does not own) */
        if (_setmaxstdio((int)want) == -1) { errno = EINVAL; return -1; }
#endif
        return 0;
    }
    if (resource < 0 || resource > RLIMIT_AS) { errno = EINVAL; return -1; }
    return 0;
}

static void filetime_to_tv(const FILETIME *ft, struct timeval *tv)
{
    unsigned long long t = ((unsigned long long)ft->dwHighDateTime << 32) | ft->dwLowDateTime;
    tv->tv_sec = (long)(t / 10000000ULL);
    tv->tv_usec = (long)((t % 10000000ULL) / 10);
}

int rpc_getrusage(int who, struct rusage *ru)
{
    FILETIME c, e, k, u;
    PROCESS_MEMORY_COUNTERS pmc;

    if (!ru) { errno = EFAULT; return -1; }
    memset(ru, 0, sizeof(*ru));
    if (who == RUSAGE_CHILDREN) return 0;
    if (who == RUSAGE_THREAD)
    {
        if (!GetThreadTimes(GetCurrentThread(), &c, &e, &k, &u)) return fail_win();
    }
    else if (who == RUSAGE_SELF)
    {
        if (!GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u)) return fail_win();
    }
    else { errno = EINVAL; return -1; }
    filetime_to_tv(&u, &ru->ru_utime);
    filetime_to_tv(&k, &ru->ru_stime);
    pmc.cb = sizeof(pmc);
    if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc)))
    {
        ru->ru_maxrss = (long)(pmc.PeakWorkingSetSize / 1024);
        ru->ru_majflt = (long)pmc.PageFaultCount;
    }
    return 0;
}

/* nice values <-> priority classes */
int rpc_getpriority(int which, id_t who)
{
    HANDLE h;
    DWORD cls;
    if (which != PRIO_PROCESS) { errno = EINVAL; return -1; }
    h = who ? OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, who) : GetCurrentProcess();
    if (!h) { errno = ESRCH; return -1; }
    cls = GetPriorityClass(h);
    if (who) CloseHandle(h);
    errno = 0;
    switch (cls)
    {
        case IDLE_PRIORITY_CLASS:         return 19;
        case BELOW_NORMAL_PRIORITY_CLASS: return 10;
        case ABOVE_NORMAL_PRIORITY_CLASS: return -5;
        case HIGH_PRIORITY_CLASS:         return -10;
        case REALTIME_PRIORITY_CLASS:     return -20;
        default:                          return 0;
    }
}

int rpc_setpriority(int which, id_t who, int prio)
{
    HANDLE h;
    DWORD cls;
    BOOL ok;
    if (which != PRIO_PROCESS) { errno = EINVAL; return -1; }
    cls = prio >= 15 ? IDLE_PRIORITY_CLASS : prio > 0 ? BELOW_NORMAL_PRIORITY_CLASS
        : prio == 0 ? NORMAL_PRIORITY_CLASS : prio > -10 ? ABOVE_NORMAL_PRIORITY_CLASS
        : HIGH_PRIORITY_CLASS;
    h = who ? OpenProcess(PROCESS_SET_INFORMATION, FALSE, who) : GetCurrentProcess();
    if (!h) { errno = ESRCH; return -1; }
    ok = SetPriorityClass(h, cls);
    if (who) CloseHandle(h);
    return ok ? 0 : fail_win();
}

int rpc_getloadavg(double loadavg[], int nelem)
{
    (void)loadavg; (void)nelem;
    errno = ENOSYS;
    return -1;
}

char *rpc_getpass(const char *prompt)
{
    static char buf[512];
    wchar_t w[sizeof(buf) / 3];
    size_t n = 0;
    wint_t c;

    if (prompt) { fputs(prompt, stderr); fflush(stderr); }
    while ((c = _getwch()) != L'\r' && c != L'\n' && c != WEOF)
    {
        if (c == 3) { w[0] = 0; n = 0; break; }           /* Ctrl-C */
        if (c == L'\b') { if (n) n--; continue; }
        if (c == 0 || c == 0xE0) { _getwch(); continue; } /* function/arrow keys */
        if (n < sizeof(w) / sizeof(w[0]) - 1) w[n++] = (wchar_t)c;
    }
    w[n] = 0;
    fputs("\n", stderr);
    if (!WideCharToMultiByte(CP_UTF8, 0, w, -1, buf, sizeof(buf), NULL, NULL))
        buf[0] = '\0';
    SecureZeroMemory(w, sizeof(w));
    return buf;
}

int rpc_getdtablesize(void)
{
    return (int)rpc_sysconf(_SC_OPEN_MAX);
}

int rpc_setitimer(int which, const struct itimerval *nv, struct itimerval *ov)
{
    (void)which; (void)nv;
    if (ov) memset(ov, 0, sizeof(*ov));
    errno = ENOSYS;
    return -1;
}

int rpc_getitimer(int which, struct itimerval *cur)
{
    (void)which;
    if (cur) memset(cur, 0, sizeof(*cur));
    errno = ENOSYS;
    return -1;
}

/* --- getifaddrs --- */

/* one allocation per entry: the struct, its two addresses and its name */
struct rpc_ifaddr_block {
    struct ifaddrs ifa;
    struct sockaddr_storage addr, mask;
    char name[];
};

int rpc_getifaddrs(struct ifaddrs **ifap)
{
    ULONG size = 16384, r;
    IP_ADAPTER_ADDRESSES *list = NULL, *ad;
    struct ifaddrs *head = NULL, **tail = &head;
    int tries;

    if (!ifap) { errno = EINVAL; return -1; }
    *ifap = NULL;
    for (tries = 0; tries < 4; tries++)
    {
        free(list);
        if (!(list = (IP_ADAPTER_ADDRESSES *)malloc(size))) { errno = ENOMEM; return -1; }
        r = GetAdaptersAddresses(AF_UNSPEC,
                GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
                NULL, list, &size);
        if (r != ERROR_BUFFER_OVERFLOW) break;
    }
    if (r != NO_ERROR)
    {
        free(list);
        if (r == ERROR_NO_DATA) return 0;     /* no adapters: an empty list */
        errno = EIO;
        return -1;
    }

    for (ad = list; ad; ad = ad->Next)
    {
        IP_ADAPTER_UNICAST_ADDRESS *ua;
        unsigned int flags;
        int nlen;

        if (ad->OperStatus != IfOperStatusUp) continue;
        flags = IFF_UP | IFF_RUNNING;
        if (ad->IfType == IF_TYPE_SOFTWARE_LOOPBACK) flags |= IFF_LOOPBACK;
        if (!(ad->Flags & IP_ADAPTER_NO_MULTICAST)) flags |= IFF_MULTICAST;
        nlen = WideCharToMultiByte(CP_UTF8, 0, ad->FriendlyName, -1, NULL, 0, NULL, NULL);
        if (nlen <= 0) nlen = 1;

        for (ua = ad->FirstUnicastAddress; ua; ua = ua->Next)
        {
            struct sockaddr *sa = ua->Address.lpSockaddr;
            struct rpc_ifaddr_block *b;
            unsigned int plen = ua->OnLinkPrefixLength, i;

            if (!sa || (sa->sa_family != AF_INET && sa->sa_family != AF_INET6)) continue;
            if (!(b = (struct rpc_ifaddr_block *)calloc(1, sizeof(*b) + (size_t)nlen)))
            {
                rpc_freeifaddrs(head);
                free(list);
                errno = ENOMEM;
                return -1;
            }
            if (!WideCharToMultiByte(CP_UTF8, 0, ad->FriendlyName, -1, b->name, nlen, NULL, NULL))
                b->name[0] = '\0';
            memcpy(&b->addr, sa, (size_t)ua->Address.iSockaddrLength < sizeof(b->addr)
                                     ? (size_t)ua->Address.iSockaddrLength : sizeof(b->addr));
            /* the netmask, from the prefix length */
            if (sa->sa_family == AF_INET)
            {
                struct sockaddr_in *m = (struct sockaddr_in *)&b->mask;
                m->sin_family = AF_INET;
                if (plen > 32) plen = 32;
                m->sin_addr.s_addr = plen ? htonl(0xFFFFFFFFu << (32 - plen)) : 0;
            }
            else
            {
                struct sockaddr_in6 *m = (struct sockaddr_in6 *)&b->mask;
                m->sin6_family = AF_INET6;
                if (plen > 128) plen = 128;
                for (i = 0; i < 16; i++, plen = plen > 8 ? plen - 8 : 0)
                    m->sin6_addr.s6_addr[i] = plen >= 8 ? 0xFF : (unsigned char)(0xFF00 >> plen);
            }
            b->ifa.ifa_name = b->name;
            b->ifa.ifa_flags = flags;
            b->ifa.ifa_addr = (struct sockaddr *)&b->addr;
            b->ifa.ifa_netmask = (struct sockaddr *)&b->mask;
            *tail = &b->ifa;
            tail = &b->ifa.ifa_next;
        }
    }
    free(list);
    *ifap = head;
    return 0;
}

void rpc_freeifaddrs(struct ifaddrs *ifa)
{
    while (ifa)
    {
        struct ifaddrs *next = ifa->ifa_next;
        free(ifa);     /* the struct is the start of its block */
        ifa = next;
    }
}

#endif /* _WIN32 */

/* --- exact file name spelling ------------------------------------------
   1 if every component of `path` from byte offset `from` on is spelled as
   the directory lists it -- same letter case, and the long name rather than
   an 8.3 short name ("LONGNA~1.HTM").  The file system itself would accept
   the other spellings; a web server must not (see rampart-server.c).  A
   component that does not exist ends the check with 1: there is nothing to
   alias, and the caller's own lookup reports it missing. */
int rpc_path_spelled_exactly(const char *path, size_t from)
{
    size_t len, i, start;
    char *copy;
    int ok = 1;

    if (!path) return 0;
    len = strlen(path);
    if (from > len) return 0;
    if (!(copy = (char *)malloc(len + 1))) return 0;
    memcpy(copy, path, len + 1);

    i = from;
    while (ok && i < len)
    {
        char save;
        wchar_t *wpre, *wname;
        WIN32_FIND_DATAW fd;
        HANDLE h;

        while (i < len && (copy[i] == '/' || copy[i] == '\\')) i++;
        if (i >= len) break;
        start = i;
        while (i < len && copy[i] != '/' && copy[i] != '\\') i++;
        save = copy[i];
        copy[i] = 0;
        /* "." and ".." are not names in the directory */
        if (!strcmp(copy + start, ".") || !strcmp(copy + start, "..")) { copy[i] = save; continue; }
        /* a wildcard would make FindFirstFile match something else */
        if (strpbrk(copy + start, "*?<>\"")) { ok = 0; break; }
        wpre = path_to_w(copy);                 /* the path up to and including this component */
        wname = u8_to_w(copy + start);
        if (!wpre || !wname) { free(wpre); free(wname); ok = 0; break; }
        h = FindFirstFileW(wpre, &fd);
        if (h == INVALID_HANDLE_VALUE)
        {
            free(wpre);
            free(wname);
            break;                              /* not there: nothing to alias */
        }
        FindClose(h);
        if (wcscmp(fd.cFileName, wname) != 0) ok = 0;
        free(wpre);
        free(wname);
        copy[i] = save;
    }
    free(copy);
    return ok;
}

/* The same for a module named without its extension ("dir/hello" for
   dir/hello.js or the directory dir/hello): the directories on the way are
   checked as above, and the last name must be spelled as some entry
   "name" or "name.<ext>" is. */
int rpc_module_spelled_exactly(const char *path, size_t from)
{
    size_t len, stem;
    char *pat;
    wchar_t *wpat, *wstem;
    WIN32_FIND_DATAW fd;
    HANDLE h;
    int found = 0, exact = 0;
    size_t slen;

    if (!path) return 0;
    len = strlen(path);
    if (from > len) return 0;
    while (len > from && (path[len - 1] == '/' || path[len - 1] == '\\')) len--;
    for (stem = len; stem > from && path[stem - 1] != '/' && path[stem - 1] != '\\'; stem--) ;
    if (stem >= len) return 1;                              /* nothing named */

    /* the directories leading to it */
    if (stem > from)
    {
        char *dir = (char *)malloc(stem + 1);
        int ok;
        if (!dir) return 0;
        memcpy(dir, path, stem);
        dir[stem] = 0;
        ok = rpc_path_spelled_exactly(dir, from);
        free(dir);
        if (!ok) return 0;
    }
    if (memchr(path + stem, '*', len - stem) || memchr(path + stem, '?', len - stem)) return 0;

    /* entries "name" and "name.*" */
    if (!(pat = (char *)malloc(len + 3))) return 0;
    memcpy(pat, path, len);
    memcpy(pat + len, "*", 2);
    wpat = path_to_w(pat);
    pat[len] = 0;
    wstem = u8_to_w(pat + stem);
    free(pat);
    if (!wpat || !wstem) { free(wpat); free(wstem); return 0; }
    slen = wcslen(wstem);
    h = FindFirstFileW(wpat, &fd);
    if (h != INVALID_HANDLE_VALUE)
    {
        do
        {
            size_t n = wcslen(fd.cFileName);
            if (n < slen || _wcsnicmp(fd.cFileName, wstem, slen) != 0) continue;
            if (n > slen && fd.cFileName[slen] != L'.') continue;      /* "hello2.js" */
            found = 1;
            if (wcsncmp(fd.cFileName, wstem, slen) == 0) { exact = 1; break; }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    free(wpat);
    free(wstem);
    return !found || exact;
}

/* errno for the last Winsock error (WSAGetLastError()), for code that
   reports a failed socket call made outside this layer -- by libevent, say
   -- with strerror(errno).  The current errno if there is no Winsock error. */
int rpc_wsa_errno(void)
{
    int e = WSAGetLastError();
    return e ? errno_from_wsa(e) : errno;
}

/* ------------------------------------------------------------------ *
 * timer resolution
 * ------------------------------------------------------------------ *
 * Waits on Windows end on the system timer tick, which is 15.6 ms by
 * default: setTimeout(fn, 1) ran after about 17 ms and setTimeout(fn, 20)
 * after 33.  While a timer shorter than 50 ms is pending, the tick is set to 1 ms
 * (timeBeginPeriod), and it is put back when the last one is due.
 *
 * rpc_timer_need(seconds)  a timer of that length was just scheduled
 * rpc_timer_check()        called when any timer runs
 *
 * rpc_timer_check() also runs every 100 ms from a system timer while the
 * 1 ms tick is on, so a timer that is cleared before it runs does not
 * leave the tick at 1 ms.  winmm is loaded on first use, so nothing
 * links against it.
 */
static volatile LONG     rpc_tick_on = 0;
static volatile LONGLONG rpc_tick_until = 0;      /* GetTickCount64() value */
static UINT (WINAPI *rpc_time_begin)(UINT) = NULL;
static UINT (WINAPI *rpc_time_end)(UINT) = NULL;
static volatile LONG     rpc_tick_loaded = 0;
static SRWLOCK           rpc_tick_lock = SRWLOCK_INIT;
static HANDLE            rpc_tick_watch = NULL;   /* ends the 1 ms tick when it is no longer needed */

static int rpc_tick_load(void)
{
    if (!rpc_tick_loaded)
    {
        HMODULE h = LoadLibraryA("winmm.dll");
        if (h)
        {
            rpc_time_begin = (UINT (WINAPI *)(UINT))(void *)GetProcAddress(h, "timeBeginPeriod");
            rpc_time_end   = (UINT (WINAPI *)(UINT))(void *)GetProcAddress(h, "timeEndPeriod");
        }
        InterlockedExchange(&rpc_tick_loaded, 1);
    }
    return rpc_time_begin && rpc_time_end;
}

/* runs on a system timer thread every 100 ms while the 1 ms tick is on */
static VOID CALLBACK rpc_tick_watch_cb(PVOID arg, BOOLEAN fired)
{
    (void)arg; (void)fired;
    rpc_timer_check();
}

void rpc_timer_need(double seconds)
{
    LONGLONG until;

    if (!(seconds < 0.05) || !rpc_tick_load())
        return;
    if (seconds < 0) seconds = 0;
    until = (LONGLONG)GetTickCount64() + (LONGLONG)(seconds * 1000.0) + 1;
    AcquireSRWLockExclusive(&rpc_tick_lock);
    if (until > rpc_tick_until)
        rpc_tick_until = until;          /* the latest time a pending short timer is due */
    if (!rpc_tick_on)
    {
        rpc_tick_on = 1;
        rpc_time_begin(1);
        /* a timer that is cleared never runs, so its running cannot be
           what ends the 1 ms tick: this watch does, within 100 ms */
        if (!rpc_tick_watch)
            CreateTimerQueueTimer(&rpc_tick_watch, NULL, rpc_tick_watch_cb, NULL, 100, 100, WT_EXECUTEDEFAULT);
    }
    ReleaseSRWLockExclusive(&rpc_tick_lock);
}

void rpc_timer_check(void)
{
    HANDLE watch = NULL;

    if (!rpc_tick_on)
        return;
    AcquireSRWLockExclusive(&rpc_tick_lock);
    if (rpc_tick_on && (LONGLONG)GetTickCount64() >= rpc_tick_until)
    {
        rpc_tick_on = 0;
        rpc_time_end(1);
        watch = rpc_tick_watch;
        rpc_tick_watch = NULL;
    }
    ReleaseSRWLockExclusive(&rpc_tick_lock);
    if (watch)
        DeleteTimerQueueTimer(NULL, watch, NULL);    /* does not wait: may be called from the watch itself */
}

/* A sleep shorter than 50 ms: 1 ms tick for its duration, so sleep(0.001)
 * is about 1 ms and not one 15.6 ms tick.  The calls nest (the system
 * counts them), so they are independent of the pending-timer state above. */
void rpc_timer_short_begin(void)
{
    if (rpc_tick_load()) rpc_time_begin(1);
}

void rpc_timer_short_end(void)
{
    if (rpc_tick_load()) rpc_time_end(1);
}
