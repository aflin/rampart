/* Copyright (C) 2026 Aaron Flin - All Rights Reserved
 *
 * Bundles on native Windows.
 *
 * A bundle is the rampart executable with a zip appended ("cat app.zip >>
 * rampart").  Elsewhere the payload is used where it is: scripts and data
 * are read out of the archive, and a C module is written to a temporary
 * file for dlopen().  That does not carry over to Windows:
 *
 *   - a module is linked against its host by file name ("rampart.exe"), so
 *     it does not load into an executable called anything else;
 *   - a module may ship DLLs of its own (python311.dll, onnxruntime.dll, a
 *     GPU engine), which the loader looks for beside the module.
 *
 * So here a bundle is a launcher.  On its first run it writes its payload,
 * and a rampart.exe, to a directory named after itself -- myapp.exe makes
 * myapp\ beside it -- and from then on it only starts myapp\rampart.exe
 * with its own command line and waits for it.  In that directory the
 * program is called rampart.exe and every module is an ordinary file.
 *
 * The started rampart.exe finds the stamp file the launcher left beside it
 * and treats its directory as its payload: ":zip:/x" is <dir>/x, read only,
 * and require() looks there, exactly as it would in the archive
 * (rp_zip_open_dir() in rp_zip.c).  A script written for a bundle on
 * another platform runs unchanged.
 *
 * The directory is replaced when the bundle changes (the stamp records the
 * bundle's size and time).  Where the bundle's own directory cannot be
 * written (Program Files, a read-only share) the payload goes under
 * %LOCALAPPDATA%\rampart\bundles instead.
 */
#ifdef _WIN32

#include "rampart.h"
#include "rp_zip.h"

#include <windows.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <utime.h>

#ifndef O_BINARY
#define O_BINARY 0
#endif

extern char rampart_exec[];
extern int  rp_has_zip_payload;

#define BFAIL(...) do { fprintf(stderr, "rampart bundle: " __VA_ARGS__); fputc('\n', stderr); exit(1); } while (0)

static int is_file(const char *p) { struct stat st; return stat(p, &st) == 0 && S_ISREG(st.st_mode); }
static int is_dir(const char *p)  { struct stat st; return stat(p, &st) == 0 && S_ISDIR(st.st_mode); }

/* Called first thing: is this the rampart.exe of an extracted bundle?  If
   so its directory is the payload. */
void rp_bundle_detect_dir(void)
{
    char path[PATH_MAX];
    const char *slash = strrchr(rampart_exec, '/');
    size_t dl;

    if (!slash || strcasecmp(slash + 1, RP_BUNDLE_EXE) != 0) return;
    dl = (size_t)(slash - rampart_exec);
    if (dl + 1 + sizeof(RP_BUNDLE_STAMP) > sizeof(path)) return;
    memcpy(path, rampart_exec, dl);
    snprintf(path + dl, sizeof(path) - dl, "/%s", RP_BUNDLE_STAMP);
    if (!is_file(path)) return;
    memcpy(rp_bundle_dir, rampart_exec, dl);
    rp_bundle_dir[dl] = 0;
    rp_has_zip_payload = 1;
}

/* ---- the launcher ----------------------------------------------------- */

static void stamp_text(char *out, size_t sz)
{
    struct stat st;
    if (stat(rampart_exec, &st) != 0) BFAIL("cannot stat %s: %s", rampart_exec, strerror(errno));
    snprintf(out, sz, "rampart-bundle 1\nsize %lld\nmtime %lld\n", (long long)st.st_size, (long long)st.st_mtime);
}

/* is dir a complete extraction of this bundle as it is now? */
static int dir_is_current(const char *dir, const char *want)
{
    char path[PATH_MAX], have[256];
    FILE *f;
    size_t n;

    if (snprintf(path, sizeof(path), "%s/%s", dir, RP_BUNDLE_EXE) >= (int)sizeof(path) || !is_file(path)) return 0;
    snprintf(path, sizeof(path), "%s/%s", dir, RP_BUNDLE_STAMP);
    if (!(f = fopen(path, "rb"))) return 0;
    n = fread(have, 1, sizeof(have) - 1, f);
    fclose(f);
    have[n] = 0;
    return strcmp(have, want) == 0;
}

/* did a launcher make dir?  Only such a directory is ever replaced or
   removed here: a folder that merely has the bundle's name is the user's. */
static int dir_is_ours(const char *dir)
{
    char path[PATH_MAX];
    return snprintf(path, sizeof(path), "%s/%s", dir, RP_BUNDLE_STAMP) < (int)sizeof(path) && is_file(path);
}

static int exists(const char *p) { struct stat st; return stat(p, &st) == 0; }

static void rm_tree(const char *path)
{
    DIR *d = opendir(path);
    struct dirent *de;

    if (d)
    {
        while ((de = readdir(d)))
        {
            char child[PATH_MAX];
            if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
            if (snprintf(child, sizeof(child), "%s/%s", path, de->d_name) >= (int)sizeof(child)) continue;
            if (is_dir(child)) rm_tree(child);
            else unlink(child);
        }
        closedir(d);
    }
    rmdir(path);
}

/* mkdir -p for the directory part of path (or all of it when whole) */
static int mkdirs(char *path, int whole)
{
    char *p;
    for (p = path + 1; *p; p++)
    {
        if (*p != '/') continue;
        if (p[-1] == ':') continue;                 /* "C:/" */
        *p = 0;
        if (mkdir(path, 0755) != 0 && errno != EEXIST && !is_dir(path)) { *p = '/'; return -1; }
        *p = '/';
    }
    if (whole && mkdir(path, 0755) != 0 && errno != EEXIST && !is_dir(path)) return -1;
    return 0;
}

static int write_all(int fd, const unsigned char *buf, size_t len)
{
    while (len)
    {
        size_t chunk = len > (1u << 26) ? (1u << 26) : len;
        ssize_t w = write(fd, buf, chunk);
        if (w <= 0) return -1;
        buf += w; len -= (size_t)w;
    }
    return 0;
}

/* the executable without its payload -> dst */
static void write_bare_exe(const char *dst)
{
    off_t left = rp_zip_payload_offset();
    int in, out;
    unsigned char *buf;

    if (left <= 0) BFAIL("cannot find where the payload starts in %s", rampart_exec);
    if ((in = open(rampart_exec, O_RDONLY | O_BINARY)) < 0) BFAIL("cannot read %s: %s", rampart_exec, strerror(errno));
    if ((out = open(dst, O_WRONLY | O_CREAT | O_TRUNC | O_BINARY, 0755)) < 0) BFAIL("cannot write %s: %s", dst, strerror(errno));
    if (!(buf = (unsigned char *)malloc(1 << 20))) BFAIL("out of memory");
    while (left > 0)
    {
        ssize_t r = read(in, buf, left > (1 << 20) ? (1 << 20) : (size_t)left);
        if (r <= 0 || write_all(out, buf, (size_t)r) != 0) BFAIL("cannot write %s: %s", dst, strerror(errno));
        left -= r;
    }
    free(buf);
    close(in);
    if (close(out) != 0) BFAIL("cannot write %s: %s", dst, strerror(errno));
}

/* Write the whole payload under tmp (which exists and is empty), then the
   stamp.  Any failure is fatal. */
static void extract_payload(const char *tmp, const char *stamp)
{
    char path[PATH_MAX], norm[PATH_MAX];
    size_t i, n = rp_zip_count();
    FILE *f;

    snprintf(path, sizeof(path), "%s/%s", tmp, RP_BUNDLE_EXE);
    write_bare_exe(path);

    for (i = 0; i < n; i++)
    {
        const rp_zip_entry *e = rp_zip_at(i), *src;
        char name[PATH_MAX];
        unsigned char *buf = NULL;
        size_t len = 0;
        int fd, isdir;

        if (!e || !e->name_len || e->name_len >= sizeof(name)) continue;
        memcpy(name, e->name, e->name_len);
        name[e->name_len] = 0;
        isdir = name[e->name_len - 1] == '/';
        /* nothing may land outside the directory, whatever the archive says */
        if (strchr(name, '\\') || strchr(name, ':') || rp_zip_normalize("", name, norm, sizeof(norm)) != 0 || !norm[0])
        {
            fprintf(stderr, "rampart bundle: skipping payload entry with an unsafe name: %s\n", name);
            continue;
        }
        if (!strcasecmp(norm, RP_BUNDLE_EXE) || !strcasecmp(norm, RP_BUNDLE_STAMP))
        {
            fprintf(stderr, "rampart bundle: skipping payload entry %s: the name is reserved\n", name);
            continue;
        }
        if (snprintf(path, sizeof(path), "%s/%s", tmp, norm) >= (int)sizeof(path)) BFAIL("path too long: %s", name);
        if (isdir)
        {
            if (mkdirs(path, 1) != 0) BFAIL("cannot create %s: %s", path, strerror(errno));
            continue;
        }
        /* a symbolic link in the archive becomes a copy of what it points to */
        src = S_ISLNK(e->mode) ? rp_zip_resolve(name) : e;
        if (!src)
        {
            fprintf(stderr, "rampart bundle: skipping %s: its link target is not in the payload\n", name);
            continue;
        }
        if (rp_zip_read(src, &buf, &len) != 0) BFAIL("cannot read %s from the payload", name);
        if (mkdirs(path, 0) != 0) BFAIL("cannot create the directory for %s: %s", path, strerror(errno));
        if ((fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_BINARY, 0644)) < 0) BFAIL("cannot write %s: %s", path, strerror(errno));
        if (write_all(fd, buf, len) != 0 || close(fd) != 0) BFAIL("cannot write %s: %s", path, strerror(errno));
        free(buf);
        if (src->mtime)
        {
            struct utimbuf ut;
            ut.actime = ut.modtime = src->mtime;
            utime(path, &ut);
        }
    }

    /* last: its presence says the directory is complete */
    snprintf(path, sizeof(path), "%s/%s", tmp, RP_BUNDLE_STAMP);
    if (!(f = fopen(path, "wb")) || fputs(stamp, f) < 0 || fclose(f) != 0) BFAIL("cannot write %s: %s", path, strerror(errno));
}

/* Make final a current extraction.  Returns 0, or -1 if nothing can be
   written beside it (the caller falls back to another place). */
static int prepare_dir(const char *final, const char *stamp)
{
    char tmp[PATH_MAX], old[PATH_MAX];
    unsigned long pid = (unsigned long)GetCurrentProcessId();

    if (dir_is_current(final, stamp)) return 0;
    /* something else has that name: leave it alone and use another place */
    if (exists(final) && !dir_is_ours(final)) return -1;

    /* build it under another name; it gets its name when it is whole, so
       a second copy starting meanwhile never sees half of it */
    if (snprintf(tmp, sizeof(tmp), "%s.tmp%lu", final, pid) >= (int)sizeof(tmp)) return -1;
    if (exists(tmp)) { if (!dir_is_ours(tmp) && !is_dir(tmp)) return -1; rm_tree(tmp); }
    if (mkdirs(tmp, 1) != 0 || !is_dir(tmp)) return -1;
    extract_payload(tmp, stamp);

    if (exists(final))
    {
        if (dir_is_current(final, stamp)) { rm_tree(tmp); return 0; }   /* another copy got there first */
        if (!dir_is_ours(final)) { rm_tree(tmp); return -1; }            /* appeared meanwhile, not ours */
        snprintf(old, sizeof(old), "%s.old%lu", final, pid);
        rm_tree(old);
        if (rename(final, old) != 0)
        {
            int e = errno;
            rm_tree(tmp);
            BFAIL("%s is out of date and cannot be replaced (%s).\n"
                  "Is an older copy of this program still running?  Close it, or delete that directory.",
                  final, strerror(e));
        }
        if (rename(tmp, final) != 0)
        {
            int e = errno;
            rename(old, final);
            rm_tree(tmp);
            BFAIL("cannot create %s: %s", final, strerror(e));
        }
        rm_tree(old);
        return 0;
    }
    if (rename(tmp, final) != 0)
    {
        int e = errno;
        if (dir_is_current(final, stamp)) { rm_tree(tmp); return 0; }
        rm_tree(tmp);
        BFAIL("cannot create %s: %s", final, strerror(e));
    }
    return 0;
}

/* A bundle that has no further use for its folder -- an installer, once it
   has copied itself somewhere -- says so by leaving a file named
   .rampart-bundle-remove in it, and the folder is removed when the script
   has finished.  The script cannot do this itself: the rampart.exe that
   runs it is in the folder.  Only a folder this launcher made goes. */
static void remove_if_asked(const char *dir, HANDLE child, HANDLE job)
{
    char mark[PATH_MAX];
    int i;

    snprintf(mark, sizeof(mark), "%s/.rampart-bundle-remove", dir);
    if (!exists(mark) || !dir_is_ours(dir)) return;
    CloseHandle(child);
    if (job) CloseHandle(job);          /* ends whatever the script left running */
    /* the program's file stays locked for a moment after it has ended */
    for (i = 0; i < 30 && exists(dir); i++)
    {
        if (i) Sleep(100);
        rm_tree(dir);
    }
}

/* Run <dir>/rampart.exe with this process's own command line, wait, and
   exit with its exit code. */
static void run_extracted(const char *dir)
{
    char exe[PATH_MAX];
    wchar_t *wexe, *cmd;
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    HANDLE job;
    DWORD code = 1;

    snprintf(exe, sizeof(exe), "%s/%s", dir, RP_BUNDLE_EXE);
    if (!(wexe = rpc_wide_path(exe))) BFAIL("bad path: %s", exe);
    { wchar_t *p; for (p = wexe; *p; p++) if (*p == L'/') *p = L'\\'; }
    if (!(cmd = _wcsdup(GetCommandLineW()))) BFAIL("out of memory");

    /* the child goes when this process goes, however that happens */
    if ((job = CreateJobObjectW(NULL, NULL)))
    {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li;
        memset(&li, 0, sizeof(li));
        li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof(li));
    }

    fflush(stdout);
    fflush(stderr);
    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    /* the command line is passed as it came: the program is named by wexe,
       and the script sees the name the user typed as argv[0] */
    if (!CreateProcessW(wexe, cmd, NULL, NULL, TRUE, CREATE_SUSPENDED, NULL, NULL, &si, &pi))
        BFAIL("cannot start %s (Windows error %lu)", exe, (unsigned long)GetLastError());
    if (job) AssignProcessToJobObject(job, pi.hProcess);
    /* Ctrl-C and Ctrl-Break go to both; the child decides what they mean */
    SetConsoleCtrlHandler(NULL, TRUE);
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    WaitForSingleObject(pi.hProcess, INFINITE);
    GetExitCodeProcess(pi.hProcess, &code);
    remove_if_asked(dir, pi.hProcess, job);
    ExitProcess(code);
}

static unsigned int path_hash(const char *s)
{
    unsigned int h = 2166136261u;
    for (; *s; s++)
    {
        unsigned char c = (unsigned char)*s;
        if (c >= 'A' && c <= 'Z') c += 32;
        h = (h ^ c) * 16777619u;
    }
    return h;
}

/* Called when this executable carries a payload.  Does not return. */
void rp_bundle_launch(void)
{
    char stamp[256], dir[PATH_MAX], stem[PATH_MAX];
    const char *slash = strrchr(rampart_exec, '/'), *base = slash ? slash + 1 : rampart_exec;
    size_t bl = strlen(base), dl = slash ? (size_t)(slash - rampart_exec) : 0;
    const char *local;

    if (rp_zip_init() != 0) BFAIL("cannot read the payload of %s", rampart_exec);
    stamp_text(stamp, sizeof(stamp));

    /* myapp.exe -> myapp ; a name with no extension cannot share its
       directory's name, so it gets a suffix */
    if (bl > 4 && !strcasecmp(base + bl - 4, ".exe")) snprintf(stem, sizeof(stem), "%.*s", (int)(bl - 4), base);
    else snprintf(stem, sizeof(stem), "%s-files", base);

    if (snprintf(dir, sizeof(dir), "%.*s%s%s", (int)dl, rampart_exec, slash ? "/" : "", stem) < (int)sizeof(dir)
        && prepare_dir(dir, stamp) == 0)
        run_extracted(dir);

    /* not writable here: a place of the user's own.  The name carries a
       hash of the bundle's path, so that two bundles of the same name in
       different places do not take turns replacing each other. */
    local = getenv("LOCALAPPDATA");
    if (!local || !*local) BFAIL("cannot create %s, and LOCALAPPDATA is not set", dir);
    if (snprintf(dir, sizeof(dir), "%s/rampart/bundles/%s-%08x", local, stem, path_hash(rampart_exec)) >= (int)sizeof(dir))
        BFAIL("path too long");
    { char *p; for (p = dir; *p; p++) if (*p == '\\') *p = '/'; }
    if (prepare_dir(dir, stamp) != 0) BFAIL("cannot create %s", dir);
    run_extracted(dir);
}

#endif /* _WIN32 */
