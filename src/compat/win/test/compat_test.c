/* compat_test.c -- tests for the Windows compat layer (src/compat/win).
 *
 * Build and run (see cmake/windows/build.cmake):
 *   cmake --build build-win --target rp_compat_test
 *   cd build-win && .\rp_compat_test.exe
 *
 * Run with no arguments; prints one line per check and exits non-zero if
 * any failed.  It re-runs itself with "child ..." arguments to test spawn.
 * MIT license; see rp_compat.h.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <time.h>
#include <signal.h>
#include <sys/wait.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <sys/utsname.h>
#include <sys/resource.h>
#include <dlfcn.h>
#include <poll.h>
#include <dirent.h>
#include <pwd.h>
#include <langinfo.h>
#include <iconv.h>

static int failures = 0, checks = 0;

#define CHECK(cond, ...) do { \
    int ok_ = (cond) ? 1 : 0, errno_ = errno; \
    checks++; \
    if (ok_) printf("ok    "); else { printf("FAIL  "); failures++; } \
    printf(__VA_ARGS__); \
    if (!ok_) printf("   [%s:%d errno=%d %s]", __FILE__, __LINE__, errno_, strerror(errno_)); \
    printf("\n"); \
} while (0)

/* ---- child modes ---- */

static int child_main(int argc, char **argv)
{
    if (!strcmp(argv[2], "write-fd") && argc > 4)
    {
        /* write argv[4] to the inherited pipe end whose number is argv[3] */
        int fd = atoi(argv[3]);
        ssize_t n = write(fd, argv[4], strlen(argv[4]));
        close(fd);
        return n == (ssize_t)strlen(argv[4]) ? 0 : 3;
    }
    if (!strcmp(argv[2], "echo-stdin"))
    {
        /* copy stdin to stdout, uppercased */
        char buf[256];
        int n, i;
        while ((n = (int)read(0, buf, sizeof(buf))) > 0)
        {
            for (i = 0; i < n; i++) if (buf[i] >= 'a' && buf[i] <= 'z') buf[i] -= 32;
            write(1, buf, n);
        }
        return 0;
    }
    if (!strcmp(argv[2], "exit") && argc > 3) return atoi(argv[3]);
    if (!strcmp(argv[2], "sleep")) { Sleep(30000); return 0; }
    if (!strcmp(argv[2], "args"))
    {
        int i;
        for (i = 3; i < argc; i++) printf("[%s]", argv[i]);
        fflush(stdout);
        return 0;
    }
    if (!strcmp(argv[2], "env")) { const char *v = getenv("RPC_TEST_VAR"); printf("%s", v ? v : "(unset)"); return 0; }
    return 99;
}

/* read everything from fd until EOF */
static int slurp(int fd, char *buf, int cap)
{
    int total = 0, n;
    while (total < cap - 1 && (n = (int)read(fd, buf + total, cap - 1 - total)) > 0) total += n;
    buf[total] = 0;
    return total;
}

static void test_pipes(void)
{
    int p[2], fl;
    char buf[64];
    struct pollfd pf;
    ssize_t n;

    CHECK(pipe(p) == 0, "pipe() creates a pair");
    CHECK(rpc_is_socket(p[0]) && rpc_is_socket(p[1]), "pipe ends are sockets (usable with poll/libevent)");
    CHECK(write(p[1], "hello", 5) == 5, "write to pipe");
    n = read(p[0], buf, sizeof(buf));
    CHECK(n == 5 && !memcmp(buf, "hello", 5), "read from pipe");

    fl = fcntl(p[0], F_GETFL);
    CHECK(fcntl(p[0], F_SETFL, fl | O_NONBLOCK) == 0, "fcntl O_NONBLOCK");
    CHECK(fcntl(p[0], F_GETFL) & O_NONBLOCK, "F_GETFL reports O_NONBLOCK");
    errno = 0;
    n = read(p[0], buf, sizeof(buf));
    CHECK(n == -1 && errno == EAGAIN, "empty non-blocking read gives EAGAIN");

    pf.fd = p[0]; pf.events = POLLIN; pf.revents = 0;
    CHECK(poll(&pf, 1, 50) == 0, "poll times out on empty pipe");
    write(p[1], "x", 1);
    pf.revents = 0;
    CHECK(poll(&pf, 1, 1000) == 1 && (pf.revents & POLLIN), "poll sees data");
    read(p[0], buf, 1);

    close(p[1]);
    fcntl(p[0], F_SETFL, 0);
    n = read(p[0], buf, sizeof(buf));
    CHECK(n == 0, "read after writer closed gives EOF");
    CHECK(close(p[0]) == 0, "close pipe end");
    errno = 0;
    CHECK(close(p[0]) == -1 && errno == EBADF, "double close gives EBADF");
}

static void test_spawn(const char *self)
{
    int p[2], status = 0, in[2], out[2];
    char buf[256], fdstr[32];
    pid_t pid;
    rpc_spawn_opts o = RPC_SPAWN_OPTS_INIT;

    /* exit status */
    {
        char *argv[] = { (char *)self, "child", "exit", "7", NULL };
        pid = rpc_spawn(self, argv, NULL);
        CHECK(pid > 0, "spawn child");
        CHECK(waitpid(pid, &status, 0) == pid, "waitpid returns the pid");
        CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 7, "exit status 7 (got 0x%x)", status);
        errno = 0;
        CHECK(waitpid(pid, &status, 0) == -1 && errno == ECHILD, "second waitpid gives ECHILD");
    }

    /* the helper pattern: pass a pipe end by number */
    {
        char *argv[] = { (char *)self, "child", "write-fd", fdstr, "via-inherited-socket", NULL };
        pipe(p);
        snprintf(fdstr, sizeof(fdstr), "%d", p[1]);
        o.keep_fds = &p[1];
        o.nkeep = 1;
        pid = rpc_spawn(self, argv, &o);
        CHECK(pid > 0, "spawn child with keep_fds");
        close(p[1]);
        slurp(p[0], buf, sizeof(buf));
        CHECK(!strcmp(buf, "via-inherited-socket"), "child wrote through inherited fd number (got '%s')", buf);
        waitpid(pid, &status, 0);
        CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0, "keep_fds child exited 0");
        close(p[0]);
        o.keep_fds = NULL;
        o.nkeep = 0;
    }

    /* stdin/stdout redirected to pipes */
    {
        char *argv[] = { (char *)self, "child", "echo-stdin", NULL };
        pipe(in);
        pipe(out);
        o.stdin_fd = in[0];
        o.stdout_fd = out[1];
        pid = rpc_spawn(self, argv, &o);
        CHECK(pid > 0, "spawn child with stdin/stdout pipes");
        close(in[0]);
        close(out[1]);
        write(in[1], "round trip", 10);
        close(in[1]);
        slurp(out[0], buf, sizeof(buf));
        CHECK(!strcmp(buf, "ROUND TRIP"), "stdio through pipes (got '%s')", buf);
        close(out[0]);
        waitpid(pid, &status, 0);
        o.stdin_fd = o.stdout_fd = RPC_SPAWN_INHERIT;
    }

    /* argument quoting */
    {
        char *argv[] = { (char *)self, "child", "args", "a b", "", "q\"uote", "back\\\\", "tail\\", NULL };
        pipe(out);
        o.stdout_fd = out[1];
        pid = rpc_spawn(self, argv, &o);
        close(out[1]);
        slurp(out[0], buf, sizeof(buf));
        CHECK(!strcmp(buf, "[a b][][q\"uote][back\\\\][tail\\]"), "argv survives quoting (got '%s')", buf);
        close(out[0]);
        waitpid(pid, &status, 0);
        o.stdout_fd = RPC_SPAWN_INHERIT;
    }

    /* environment */
    {
        char *argv[] = { (char *)self, "child", "env", NULL };
        char *envp[] = { "RPC_TEST_VAR=from-envp", NULL };
        pipe(out);
        o.stdout_fd = out[1];
        o.envp = envp;
        pid = rpc_spawn(self, argv, &o);
        close(out[1]);
        slurp(out[0], buf, sizeof(buf));
        CHECK(!strcmp(buf, "from-envp"), "envp reaches the child (got '%s')", buf);
        close(out[0]);
        waitpid(pid, &status, 0);
        o.envp = NULL;
        o.stdout_fd = RPC_SPAWN_INHERIT;
    }

    /* PATH search, a real Windows program, and a batch file through cmd */
    {
        char *argv[] = { "where", "where", NULL };
        pipe(out);
        o.stdout_fd = out[1];
        o.stderr_fd = RPC_SPAWN_NULL;
        pid = rpc_spawn("where", argv, &o);
        CHECK(pid > 0, "spawn 'where' found on PATH");
        close(out[1]);
        slurp(out[0], buf, sizeof(buf));
        CHECK(strstr(buf, "where.exe") != NULL || strstr(buf, "WHERE.EXE") != NULL, "output of where.exe read back");
        close(out[0]);
        waitpid(pid, &status, 0);
        CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0, "where.exe exited 0");
        o.stdout_fd = o.stderr_fd = RPC_SPAWN_INHERIT;
    }
    {
        char *argv[] = { "nonexistent-program-xyz", NULL };
        errno = 0;
        CHECK(rpc_spawn("nonexistent-program-xyz", argv, NULL) == -1 && errno == ENOENT, "missing program gives ENOENT");
    }

    /* kill and the status it leaves */
    {
        char *argv[] = { (char *)self, "child", "sleep", NULL };
        pid = rpc_spawn(self, argv, NULL);
        CHECK(kill(pid, 0) == 0, "kill(pid, 0) on a live child");
        CHECK(waitpid(pid, &status, WNOHANG) == 0, "WNOHANG on a running child returns 0");
        CHECK(kill(pid, SIGTERM) == 0, "kill(pid, SIGTERM)");
        CHECK(waitpid(pid, &status, 0) == pid && WIFSIGNALED(status) && WTERMSIG(status) == SIGTERM,
              "child reported as killed by SIGTERM (status 0x%x)", status);
        errno = 0;
        CHECK(kill(pid, 0) == -1 && errno == ESRCH, "kill(pid, 0) after reaping gives ESRCH");
    }

    /* waitpid(-1) */
    {
        char *argv[] = { (char *)self, "child", "exit", "3", NULL };
        pid_t a = rpc_spawn(self, argv, NULL), got;
        got = waitpid(-1, &status, 0);
        CHECK(got == a && WEXITSTATUS(status) == 3, "waitpid(-1) reaps the child");
    }

    /* fork is a clean failure */
    errno = 0;
    CHECK(fork() == -1 && errno == ENOSYS, "fork() fails with ENOSYS");
}

static void test_files(void)
{
    const char *dir = "rpc_test_dir";
    char path[256], path2[256], buf[128], *rp;
    int fd, fd2, found = 0;
    struct stat st;
    DIR *d;
    struct dirent *e;
    void *m;

    mkdir(dir, 0755);
    snprintf(path, sizeof(path), "%s/a.txt", dir);
    snprintf(path2, sizeof(path2), "%s/b.txt", dir);

    fd = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0644);
    CHECK(fd >= 0, "open O_CREAT");
    CHECK(write(fd, "line1\nline2\n", 12) == 12, "write file");
    close(fd);
    CHECK(stat(path, &st) == 0 && st.st_size == 12, "binary mode: 12 bytes on disk, no CRLF (size %lld)", (long long)st.st_size);

    fd = open(path, O_RDONLY);
    CHECK(pread(fd, buf, 5, 6) == 5 && !memcmp(buf, "line2", 5), "pread at offset");
    CHECK(read(fd, buf, 5) == 5 && !memcmp(buf, "line1", 5), "pread left the file position alone");

    m = mmap(NULL, 12, PROT_READ, MAP_PRIVATE, fd, 0);
    CHECK(m != MAP_FAILED && !memcmp(m, "line1\nline2\n", 12), "mmap a file");
    CHECK(munmap(m, 12) == 0, "munmap");

    /* rename over an existing file, while it is open */
    fd2 = open(path2, O_CREAT | O_WRONLY, 0644);
    write(fd2, "old", 3);
    close(fd2);
    CHECK(rename(path, path2) == 0, "rename replaces an existing file while the source is open");
    close(fd);
    CHECK(stat(path2, &st) == 0 && st.st_size == 12, "renamed file has the new contents");

    errno = 0;
    CHECK(open(path, O_CREAT | O_EXCL | O_WRONLY, 0644) >= 0, "O_CREAT|O_EXCL on a new name");
    errno = 0;
    CHECK(open(path, O_CREAT | O_EXCL | O_WRONLY, 0644) == -1 && errno == EEXIST, "O_CREAT|O_EXCL on an existing name gives EEXIST");

    fd = open(path2, O_RDWR);
    CHECK(flock(fd, LOCK_EX) == 0, "flock LOCK_EX");
    fd2 = open(path2, O_RDWR);
    errno = 0;
    CHECK(flock(fd2, LOCK_EX | LOCK_NB) == -1 && errno == EWOULDBLOCK, "second LOCK_EX|LOCK_NB is refused");
    CHECK(read(fd2, buf, 5) == 5, "the lock is advisory: another handle can still read");
    CHECK(flock(fd, LOCK_UN) == 0 && flock(fd2, LOCK_EX | LOCK_NB) == 0, "after LOCK_UN the other handle gets it");
    close(fd);
    close(fd2);

    rp = realpath(dir, NULL);
    CHECK(rp && strchr(rp, ':') && !strchr(rp, '\\'), "realpath is absolute with '/' separators (%s)", rp ? rp : "NULL");
    free(rp);
    errno = 0;
    CHECK(realpath("no/such/file", NULL) == NULL && errno == ENOENT, "realpath of a missing file gives ENOENT");

    d = opendir(dir);
    CHECK(d != NULL, "opendir");
    while (d && (e = readdir(d)))
        if (!strcmp(e->d_name, "b.txt") && e->d_type == DT_REG) found = 1;
    if (d) closedir(d);
    CHECK(found, "readdir finds b.txt with d_type DT_REG");

    errno = 0;
    CHECK(access(path2, X_OK) == 0, "access(X_OK) does not fail as an invalid parameter");

    {
        char *rt;
        rmdir("/tmp/rpc_tmp_test");
        CHECK(mkdir("/tmp/rpc_tmp_test", 0755) == 0, "mkdir under /tmp");
        CHECK(stat("/tmp/rpc_tmp_test/", &st) == 0 && S_ISDIR(st.st_mode), "stat with a trailing slash");
        rt = realpath("/tmp/rpc_tmp_test", NULL);
        CHECK(rt && strstr(rt, "rpc_tmp_test") && rt[1] == ':', "/tmp maps to %%TEMP%% (%s)", rt ? rt : "NULL");
        free(rt);
        CHECK(rmdir("/tmp/rpc_tmp_test") == 0, "rmdir under /tmp");
    }

    fd = open("/dev/null", O_WRONLY);
    CHECK(fd >= 0 && write(fd, "x", 1) == 1, "/dev/null maps to NUL");
    CHECK(!isatty(fd), "isatty(/dev/null) is false");
    close(fd);

    unlink(path);
    unlink(path2);
    rmdir(dir);
}

static void *sleeper(void *arg)
{
    (void)arg;
    usleep(10 * 1000 * 1000);       /* 10 s, unless cancelled */
    return NULL;
}

static void test_misc(void)
{
    struct tm tm;
    char *end;
    time_t t;
    void *k32, *sym;
    struct utsname u;
    struct passwd *pw;
    struct rlimit rl;
    char host[256];

    memset(&tm, 0, sizeof(tm));
    end = strptime("2026-12-10 13:45:07 rest", "%Y-%m-%d %H:%M:%S", &tm);
    CHECK(end && !strcmp(end, " rest") && tm.tm_year == 126 && tm.tm_mon == 11 && tm.tm_mday == 10 &&
          tm.tm_hour == 13 && tm.tm_min == 45 && tm.tm_sec == 7, "strptime numeric date");
    t = timegm(&tm);
    CHECK(t == 1796910307LL, "timegm (got %lld)", (long long)t);
    memset(&tm, 0, sizeof(tm));
    CHECK(strptime("Thu, 10 Dec 2026 01:02:03 PM", "%a, %d %b %Y %I:%M:%S %p", &tm) && tm.tm_hour == 13 && tm.tm_wday == 4,
          "strptime names and %%p");
    memset(&tm, 0, sizeof(tm));
    tm.tm_year = 1960 - 1900; tm.tm_mon = 0; tm.tm_mday = 1;
    CHECK(timegm(&tm) == -315619200LL, "timegm before 1970");

    CHECK(memmem("abcdef", 6, "cde", 3) == (void *)((char *)"abcdef" + 2) || memmem("abcdef", 6, "cde", 3) != NULL, "memmem");
    {
        char s[] = "a,b,,c", *p = s, *tok;
        int n = 0;
        while ((tok = strsep(&p, ","))) n++;
        CHECK(n == 4, "strsep keeps empty fields");
    }

    CHECK(setenv("RPC_X", "1", 1) == 0 && !strcmp(getenv("RPC_X"), "1"), "setenv");
    CHECK(setenv("RPC_X", "2", 0) == 0 && !strcmp(getenv("RPC_X"), "1"), "setenv without overwrite");
    CHECK(unsetenv("RPC_X") == 0 && getenv("RPC_X") == NULL, "unsetenv");

    k32 = dlopen("kernel32.dll", RTLD_NOW);
    sym = k32 ? dlsym(k32, "GetTickCount64") : NULL;
    CHECK(sym != NULL, "dlopen/dlsym kernel32!GetTickCount64");
    CHECK(dlsym(k32, "NoSuchFunction") == NULL && dlerror() != NULL && dlerror() == NULL, "dlerror set once, then cleared");
    CHECK(dlopen("no-such-lib.dll", RTLD_NOW) == NULL, "dlopen of a missing library fails");
    CHECK(dlsym(RTLD_DEFAULT, "CreateFileW") != NULL, "dlsym(RTLD_DEFAULT) searches loaded modules");

    CHECK(uname(&u) == 0 && !strcmp(u.sysname, "Windows_NT"), "uname: %s %s %s", u.sysname, u.release, u.machine);
    pw = getpwuid(getuid());
    CHECK(pw && pw->pw_dir && !strchr(pw->pw_dir, '\\'), "getpwuid: %s home %s", pw ? pw->pw_name : "?", pw ? pw->pw_dir : "?");
    CHECK(gethostname(host, sizeof(host)) == 0 && host[0], "gethostname: %s", host);
    CHECK(sysconf(_SC_NPROCESSORS_ONLN) > 0 && sysconf(_SC_PAGESIZE) == 4096, "sysconf: %ld cpus", sysconf(_SC_NPROCESSORS_ONLN));
    CHECK(getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur > 0, "getrlimit NOFILE");
    CHECK(!strcmp(nl_langinfo(CODESET), "UTF-8"), "nl_langinfo(CODESET)");
    CHECK(signal(SIGPIPE, SIG_IGN) != SIG_ERR && rpc_signal_disposition(SIGPIPE) == SIG_IGN, "signal(SIGPIPE, SIG_IGN) is remembered");
    CHECK(getppid() > 0, "getppid: %d", (int)getppid());

    /* pthread_cancel() must interrupt a sleeping thread, as on POSIX */
    {
        pthread_t th;
        ULONGLONG t0 = GetTickCount64();
        pthread_create(&th, NULL, sleeper, NULL);
        Sleep(100);
        pthread_cancel(th);
        pthread_join(th, NULL);
        CHECK(GetTickCount64() - t0 < 3000, "pthread_cancel interrupts usleep (%llu ms)",
              (unsigned long long)(GetTickCount64() - t0));
    }
}

static void test_time(void)
{
    struct tm tm;
    char buf[128];
    time_t winter = 1796910307;          /* 2026-12-10 13:45:07 UTC */
    time_t summer = 1783000000;          /* 2026-07-02 UTC */
    time_t old = -1000000000;            /* 1938-04-24 22:13:20 UTC */

    setenv("TZ", "EST5EDT", 1);
    _tzset();

    CHECK(localtime_r(&winter, &tm) && tm.tm_gmtoff == -18000 && tm.tm_isdst == 0 && tm.tm_hour == 8,
          "localtime_r sets tm_gmtoff in winter (%ld, %s)", tm.tm_gmtoff, tm.tm_zone ? tm.tm_zone : "NULL");
    CHECK(localtime_r(&summer, &tm) && tm.tm_gmtoff == -14400 && tm.tm_isdst == 1,
          "localtime_r sets tm_gmtoff under DST (%ld, %s)", tm.tm_gmtoff, tm.tm_zone ? tm.tm_zone : "NULL");
    localtime_r(&winter, &tm);
    CHECK(strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S %z %Z", &tm) && !strcmp(buf, "2026-12-10 08:45:07 -0500 EST"),
          "strftime %%z %%Z from the struct (%s)", buf);
    CHECK(strftime(buf, sizeof(buf), "%-d|%_m|%k|%l|%P|%e|%^a|%s|%Q", &tm) && !strcmp(buf, "10|12| 8| 8|am|10|THU|1796910307|%Q"),
          "strftime GNU flags/conversions (%s)", buf);
    CHECK(mktime(&tm) == winter && tm.tm_gmtoff == -18000, "mktime round trip");

    CHECK(gmtime_r(&old, &tm) && tm.tm_year == 38 && tm.tm_mon == 3 && tm.tm_mday == 24 && tm.tm_hour == 22 &&
          tm.tm_min == 13 && tm.tm_sec == 20 && tm.tm_wday == 0 && tm.tm_yday == 113, "gmtime_r before 1970");
    CHECK(localtime_r(&old, &tm) && tm.tm_gmtoff == -18000 && tm.tm_hour == 17, "localtime_r before 1970 uses standard time");
    CHECK(timegm(&tm) == old - 18000, "timegm inverts gmtime before 1970");

    memset(&tm, 0, sizeof(tm));
    CHECK(strptime("2026-12-10T13:25:07+05:30", "%Y-%m-%dT%H:%M:%S%z", &tm) && tm.tm_gmtoff == 19800,
          "strptime %%z fills tm_gmtoff (%ld)", tm.tm_gmtoff);

    unsetenv("TZ");
    _tzset();
}

static int conv(const char *from, const char *in, size_t inlen, char *out, size_t outcap,
                size_t *left_after, int *err)
{
    iconv_t cd = iconv_open("UTF-8", from);
    char *ip = (char *)in, *op = out;
    size_t il = inlen, ol = outcap - 1, r;
    if (cd == (iconv_t)-1) return -2;
    errno = 0;
    r = iconv(cd, &ip, &il, &op, &ol);
    *err = r == (size_t)-1 ? errno : 0;
    *op = 0;
    *left_after = il;
    iconv_close(cd);
    return (int)(op - out);
}

static void test_iconv_utimens(void)
{
    char out[64];
    size_t left;
    int err, n;
    struct timespec ts[2];
    struct stat st;
    int fd;

    n = conv("WINDOWS-1252", "caf\xe9 \x80", 6, out, sizeof(out), &left, &err);
    CHECK(n > 0 && !err && !strcmp(out, "caf\xc3\xa9 \xe2\x82\xac"), "iconv windows-1252 -> UTF-8");
    n = conv("SHIFT_JIS", "\x93\xfa\x96\x7b", 4, out, sizeof(out), &left, &err);
    CHECK(!err && !strcmp(out, "\xe6\x97\xa5\xe6\x9c\xac"), "iconv Shift_JIS -> UTF-8 (nihon)");
    n = conv("SHIFT_JIS", "\x93\xfa\x96", 3, out, sizeof(out), &left, &err);
    CHECK(err == EINVAL && left == 1 && !strcmp(out, "\xe6\x97\xa5"), "iconv: cut-off DBCS char gives EINVAL and stays unread");
    n = conv("UTF-16LE", "h\0i\0\x3d\xd8" "A\0", 8, out, sizeof(out), &left, &err);
    CHECK(err == EILSEQ && left == 4 && !strcmp(out, "hi"), "iconv: unpaired UTF-16 surrogate gives EILSEQ");
    n = conv("UTF-16LE", "h\0i\0\x3d\xd8", 6, out, sizeof(out), &left, &err);
    CHECK(err == EINVAL && left == 2 && !strcmp(out, "hi"), "iconv: surrogate cut off at the end gives EINVAL");
    n = conv("GB18030", "\x81\x30\x81\x30", 4, out, sizeof(out), &left, &err);
    CHECK(!err && !strcmp(out, "\xc2\x80"), "iconv GB18030 four-byte sequence");
    {
        char small[4];
        n = conv("WINDOWS-1252", "abcdef", 6, small, sizeof(small), &left, &err);
        CHECK(err == E2BIG && n == 3 && left == 3, "iconv: full output gives E2BIG at a character boundary");
    }
    CHECK(iconv_open("UTF-8", "NO-SUCH-CHARSET") == (iconv_t)-1 && errno == EINVAL, "iconv_open of an unknown charset fails");

    fd = open("rpc_times.txt", O_CREAT | O_WRONLY | O_TRUNC, 0644);
    close(fd);
    ts[0].tv_sec = 1000000000; ts[0].tv_nsec = 0;
    ts[1].tv_sec = 1234567890; ts[1].tv_nsec = 0;
    CHECK(utimensat(AT_FDCWD, "rpc_times.txt", ts, 0) == 0, "utimensat");
    CHECK(stat("rpc_times.txt", &st) == 0 && (long long)st.st_mtime == 1234567890LL, "utimensat set mtime (%lld)", (long long)st.st_mtime);
    unlink("rpc_times.txt");
}

int main(int argc, char **argv)
{
    if (argc > 2 && !strcmp(argv[1], "child")) return child_main(argc, argv);

    test_pipes();
    test_spawn(rpc_exe_path());
    test_files();
    test_misc();
    test_iconv_utimens();
    test_time();

    printf("\n%d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
