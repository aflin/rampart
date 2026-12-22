/* Copyright (C) 2026 Aaron Flin - All Rights Reserved
   Copyright (C) 2026 Benjamin Flin - All Rights Reserved
 * You may use, distribute or alter this code under the
 * terms of the MIT license
 * see https://opensource.org/licenses/MIT
 */

#include "rampart.h"
#include "duktape/register.h"
#include "include/version.h"
#include "rp_zip.h"
#include <stdio.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <termios.h>
#include <unistd.h>
#include <sys/time.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <errno.h>
#include <dlfcn.h>
#include <sys/ioctl.h>
#include <dirent.h>
#include <fcntl.h>
#ifdef __CYGWIN__
#include <sys/cygwin.h>
#include <sys/mount.h>
#endif

#include "event.h"
#include "event2/thread.h"
#include "event2/dns.h"
#include "linenoise.h"
#include "sys/queue.h"
#include "whereami.h"
#include "rp_transpile.h"

int globalize=0;
int duk_rp_globalbabel=0;

int duk_rp_globaltranspile=0;

/* Default babel transform options used when a script invokes "use babel"
   (or .babel in the REPL) without explicit options.  Enables the modern
   class-field / private-method / nullish-coalescing / optional-chaining
   proposals on top of preset-env. The bundled babel-standalone
   v7.12.17 has all of these registered. Update both this string and
   the matching language in rampart-main.rst (:ref:`babeljs`) when
   changing the set. */
#define BABEL_DEFAULT_OPTS \
    "{ presets: ['env'], plugins: ['proposal-class-properties', " \
    "'proposal-private-methods', 'proposal-private-property-in-object', " \
    "'proposal-nullish-coalescing-operator', 'proposal-optional-chaining'], " \
    "retainLines: true }"

//clock_gettime for macos < sierra
#ifdef NEEDS_CLOCK_GETTIME
int clock_gettime(clockid_t type, struct timespec *rettime)
{
    mach_timespec_t clk_ts;
    clock_serv_t clksrv;
    int ret=0;

    host_get_clock_service(mach_host_self(), type, &clksrv);
    ret = (int)clock_get_time(clksrv, &clk_ts);
    mach_port_deallocate(mach_task_self(), clksrv);
    rettime->tv_sec = clk_ts.tv_sec;
    rettime->tv_nsec = clk_ts.tv_nsec;

    return ret;
}
#endif

//freebsd
#ifndef ENODATA
#define ENODATA 8088
#endif

#if defined(DUK_RP_USE_WEAK_REFS)
/*
 *  FinalizationRegistry auto-drain wiring
 *
 *  When a target registered with a FinReg dies, duktape queues a
 *  pending callback.  Without our hook the queue grows until JS code
 *  calls cleanupSome() explicitly.  We register a "notifier" with
 *  duktape that fires on the empty -> non-empty transition; the
 *  notifier marks our drain event active.  Libevent then runs the
 *  drain at the end of the current event-loop batch -- spec-compliant
 *  async-callback timing without per-iteration polling.
 *
 *  The drain event is never event_add'd, so it doesn't keep the loop
 *  alive on its own.  When idle (no FinReg deaths), the loop sleeps
 *  on epoll exactly as before; the drain machinery is dormant.
 */
static struct event *rp_weak_drain_ev = NULL;
static duk_context *rp_weak_drain_ctx = NULL;

static void rp_weak_drain_cb(evutil_socket_t fd, short flags, void *arg)
{
    (void) fd; (void) flags; (void) arg;
    if (rp_weak_drain_ctx != NULL)
        duk_rp_weak_drain_pending_finalizers(rp_weak_drain_ctx);
}

static void rp_weak_notify_pending(void *udata)
{
    (void) udata;
    if (rp_weak_drain_ev != NULL)
        event_active(rp_weak_drain_ev, 0, 0);
}

static void rp_weak_install_drain(duk_context *ctx, struct event_base *base)
{
    if (rp_weak_drain_ev != NULL) return;  /* already installed */
    rp_weak_drain_ev = event_new(base, -1, 0, rp_weak_drain_cb, NULL);
    rp_weak_drain_ctx = ctx;
    duk_rp_weak_set_pending_notifier(ctx, rp_weak_notify_pending, NULL);
}
#endif  /* DUK_RP_USE_WEAK_REFS */

#if defined(DUK_RP_USE_PROMISE_NATIVE)
/*
 *  Native Promise microtask drain wiring (mirrors the FinReg pattern).
 *
 *  When a Promise reaction or thenable-adoption job is enqueued, the
 *  notifier marks our drain event active.  Libevent runs the drain at
 *  the end of the current event-loop iteration -- same timing as
 *  spec'd microtask checkpoints.  The drain event is never event_add'd,
 *  so it doesn't keep the loop alive on its own. */
static struct event *rp_mt_drain_ev = NULL;
static duk_context *rp_mt_drain_ctx = NULL;

static void rp_mt_drain_cb(evutil_socket_t fd, short flags, void *arg)
{
    (void) fd; (void) flags; (void) arg;
    if (rp_mt_drain_ctx != NULL)
        duk_rp_microtask_drain(rp_mt_drain_ctx);
}

static void rp_mt_notify(void *udata)
{
    (void) udata;
    if (rp_mt_drain_ev != NULL)
        event_active(rp_mt_drain_ev, 0, 0);
}

static void rp_mt_install_drain(duk_context *ctx, struct event_base *base)
{
    if (rp_mt_drain_ev != NULL) return;
    rp_mt_drain_ev = event_new(base, -1, 0, rp_mt_drain_cb, NULL);
    rp_mt_drain_ctx = ctx;
    duk_rp_microtask_set_notifier(ctx, rp_mt_notify, NULL);
}
#endif  /* DUK_RP_USE_PROMISE_NATIVE */

int RP_TX_isforked=0;  //set to one in fork so we know not to lock sql db;
int totnthreads=0;
int exit_to_repl=0;
int rp_quiet=0;
char *RP_script_path=NULL;
char *RP_script=NULL;
//duk_context **thread_ctx = NULL;
//__thread int local_thread_number=0;
duk_context *main_ctx;
RPTHR *mainthr=NULL;

/* fd 0 (stdin) ownership marker — see rampart.h for the contract.
   Single-writer per side (linenoise vs nodeshim pump); both paths
   are JS-single-threaded so no atomics needed. */
int rp_stdin_owner = RP_STDIN_NONE;

struct event_base **thread_base=NULL;

struct evdns_base **thread_dnsbase=NULL;
int nthread_dnsbase=0;

/* mutex for locking main_ctx when in a thread with other duk stacks open */
pthread_mutex_t ctxlock;
RPTHR_LOCK *rp_ctxlock;

/* mutex for locking around slist operations on the timeout structures*/
pthread_mutex_t slistlock;
RPTHR_LOCK *rp_slistlock;

char *tickify_err(int err)
{
    char *msg="";
    switch (err) {
        case ST_BT:
            msg="unterminated or illegal template literal"; break;
        case ST_SR:
            msg="unterminated or illegal use of String.raw"; break;
        case ST_SQ:
        case ST_TB:
        case ST_DQ:
            msg="unterminated string"; break;
        case ST_BS:
            msg="invalid escape"; break;
        case ST_PM:
            msg="Rest parameter must be last formal parameter";break;
        case ST_PN:
            msg="Illegal parameter name";break;
    }
    return msg;
}

int rp_color=1;

// Standard colors
#define RPCOL_BLK   "\x1B[30m"
#define RPCOL_RED   "\x1B[31m"
#define RPCOL_GRN   "\x1B[32m"
#define RPCOL_YEL   "\x1B[33m"
#define RPCOL_BLU   "\x1B[34m"
#define RPCOL_MAG   "\x1B[35m"
#define RPCOL_CYN   "\x1B[36m"
#define RPCOL_WHT   "\x1B[37m"

// Bright (high-intensity) colors
#define RPCOL_BBLK  "\x1B[90m"
#define RPCOL_BRED  "\x1B[91m"
#define RPCOL_BGRN  "\x1B[92m"
#define RPCOL_BYEL  "\x1B[93m"
#define RPCOL_BBLU  "\x1B[94m"
#define RPCOL_BMAG  "\x1B[95m"
#define RPCOL_BCYN  "\x1B[96m"
#define RPCOL_BWHT  "\x1B[97m"

// Reset
#define RPCOL_RESET "\x1B[0m"

char *serverscript = "//server script now resides in the rampart-webserver.js module\nvar webserv = require('rampart-webserver');webserv.cmdLine(1);\n";

/* remove for now.  revisit when out of beta.
char *upgradescript = "rampart.globalize(rampart.utils);\n"
"function dofetch(url, name) {\n"
"    var curl=require('rampart-curl');\n"
"    var res = curl.fetch(url);\n"
"    if(res.status != 200)\n"
"    {\n"
"        var err;\n"
"        if(res.errMsg && res.errMsg.length)\n"
"            err=res.errMsg;\n"
"        else if (res.status)\n"
"            err='server returned ' + res.statusText;\n"
"        else {\n"
"            if(res.body)\n"
"                delete res.body;\n"
"            err=sprintf('Unknown error: curl res = %3J', res);\n"
"        }\n"
"        printf('Failed to download %s: %s\\n',name, err);\n"
"        process.exit(1);\n"
"    }\n"
"    return res;\n"
"}\n"
"function do_up(){\n"
"    var crypto = require('rampart-crypto');\n"
"    var res = dofetch('https://rampart.dev/downloads/upgrade/upgrade.js', 'upgrade script');\n"
"    var pres = dofetch('https://raw.githubusercontent.com/rampart-dev/rampart_upgrade_key/refs/heads/main/rsa_public.pem', 'public key');\n"
"    var sres = dofetch('https://rampart.dev/downloads/upgrade/upgrade.sig', 'script signature');\n"
"    if( crypto.rsa_verify(res.text, pres.text, sres.text))\n"
"        eval(res.text);\n"
"    else\n"
"        printf('Failed to verify update script\\'s authenticity\\n')\n"
"}\n"
"try {\n"
"    do_up();\n"
"} catch(e) {\n"
"    printf('upgrade failed: %s\\n', e.message)\n"
"}\n";
*/

#define RP_REPL_GREETING   "%s"         \
    "         |>>            |>>\n"     \
    "       __|__          __|__\n"     \
    "      \\  |  /         \\   /\n"   \
    "       | ^ |          | ^ |  \n"   \
    "     __| o |__________| o |__\n"   \
    "    [__|_|__|(rp)|  | |______]\n"  \
    "____[|||||||||||||__|||||||||]____\n" \
    "RAMPART__powered_by_Duktape_" DUK_GIT_DESCRIBE "%s\n"

#define RP_REPL_PREFIX "rampart> "
#define RP_REPL_PREFIX_CONT "... "

char *words[]={
    ".exit",
    ".gutils",
    ".help",
    ".transpile",
    ".babel",
    "arguments",
    "break",
    "case",
    "catch",
    "catch (e) {",
    "console",
    "console.log",
    "const",
    "continue",
    "delete",
    "do",
    "else",
    "false",
    "for",
    "function",
    "if",
    "in",
    "instanceof",
    "isPrototypeOf",
    "new",
    "null",
    "return",
    "switch",
    "then",
    "this",
    "throw",
    "true",
    "try",
    "try {",
    "typeof",
    "undefined",
    "valueOf",
    "var",
    "while"
};

int nwords = sizeof(words)/sizeof(char*);
static char *strrpbrk(const char *str, const char *accept) {
    if (!str || !accept)
        return NULL;

    const char *p = str + strlen(str);
    while (p != str) {
        --p;
        if (strchr(accept, *p))
            return (char *)p;
    }
    return NULL;
}

static void completion(const char *inbuf, linenoiseCompletions *lc) {
    int i=0;
    char **suggwords=words;
    int nsuggwords=nwords;
    RPTHR *thr = get_current_thread();
    duk_context *ctx = thr->ctx;
    char *dotpos=NULL;
    int width=-1, curpos=0;
    struct winsize wsz;
    char *endchar = " (;{=<>/*-+|&!^?:[";
    const char *startpos = inbuf;
    const char *s = strrpbrk(inbuf, endchar);
    int startlen = 0;
    int insq=0;
    int indq=0;
    // -ajf - In multi-line mode the printf-based suggestion list collides
    // with linenoise's row tracking. Build the completion list as usual but
    // skip the side-output. The TAB-cycler in linenoise still cycles through
    // candidates inline.
    int show_list = !linenoiseIsMultiLine();
    char *bbk = rp_color ? RPCOL_BBLK  : "";
    char *rst = rp_color ? RPCOL_RESET : "";

    if(s)
    {
        s++;
        while( isspace((unsigned char)*s) )
            s++;
        startlen = s - startpos;
        inbuf=s;
    }
    int baselen = strlen(inbuf);

    s=startpos;
    while(*s)
    {
        switch(*s){
            case '\'':
                if(!indq) insq=!insq;
                break;
            case '"':
                if(!insq) indq=!indq;
                break;
        }
        s++;
    }

    // Query terminal size.  While the REPL records stdout, fd 1 is a pipe
    // and the terminal is on the fd linenoise kept.
    {
        int tfd = linenoiseRealStdoutFd();
        if (ioctl(tfd >= 0 ? tfd : STDOUT_FILENO, TIOCGWINSZ, &wsz) != -1)
            width = wsz.ws_col -3;
    }

    // filename/path completion
    if(insq || indq)
    {
        char qc = insq ? '\'' : '"';
        inbuf = strrchr(startpos, qc);
        inbuf++;
        if(*inbuf == '/' ||
          ( *inbuf == '.' && *(inbuf + 1) == '/' ) ||
          ( *inbuf == '.' && *(inbuf + 1) == '.' && *(inbuf + 2) == '/' )
        )
        {
            char *s2=strrchr(inbuf, '/');
            size_t pathlen = (size_t)(s2-inbuf)+1;
            char *path = strndup(inbuf, pathlen);
            DIR *dir = opendir(path);
            if(dir)
            {
                struct dirent *entry=NULL, *firstentry=NULL;
                int longest = 0;
                int postlen = strlen(s2)-1;
                int nsugg=0;

                while ((entry = readdir(dir)) != NULL)
                {
                    if( !strcmp(".", entry->d_name) || !strcmp("..", entry->d_name))
                        continue;
                    if( postlen && strncmp(inbuf+pathlen, entry->d_name, postlen)!=0 )
                        continue;

                    rp_string *sugg = rp_string_new(32);
                    rp_string_putsn(sugg, startpos, startlen);
                    rp_string_puts(sugg, entry->d_name);
                    linenoiseAddCompletion(lc, sugg->str);
                    if(sugg->len > longest)
                        longest = sugg->len;
                    rp_string_free(sugg);
                    if(!nsugg)
                        firstentry = entry;
                    nsugg++;
                }

                if(nsugg > 1)
                {
                    int gotone=0;

                    longest +=4;

                    linenoiseAddCompletionUnshift(lc, startpos);
                    if (show_list)
                    {
                        rewinddir(dir);
                        while ((entry = readdir(dir)) != NULL)
                        {
                            int slen = strlen(entry->d_name);
                            if( !strcmp(".", entry->d_name) || !strcmp("..", entry->d_name))
                                continue;
                            if( postlen && strncmp(inbuf+pathlen, entry->d_name, postlen)!=0 )
                                continue;

                            if(gotone==0)
                            {
                                printf("\n   ");
                                gotone=1;
                            }
                            if(curpos + longest + 3 > width)
                            {
                                printf("\n   ");
                                curpos=0;
                            }
                            printf("%s%s%*s%s", bbk, entry->d_name, (int)(3+longest - slen), " ", rst);
                            curpos += longest + 3;
                        }
                        if(gotone)
                            putchar('\n');
                    }
                }

                // check if it is a directory
                else if(nsugg == 1)
                {
                    struct stat st;
                    char *p=NULL;
                    // bug fix: changed sizeof(firstentry->d_name) to strlen(firstentry->d_name) - 2026-02-27
                    REMALLOC(p, pathlen + strlen(firstentry->d_name)+2);
                    strcpy(p,path);
                    strcat(p, firstentry->d_name);
                    // bug fix: added stat() return check and S_ISDIR guard - 2026-02-27
                    if(!stat(p, &st) && S_ISDIR(st.st_mode))
                    {
                        rp_string *sugg = rp_string_new(32);
                        rp_string_putsn(sugg, startpos, startlen);
                        rp_string_puts(sugg, firstentry->d_name);
                        rp_string_putc(sugg, '/');
                        linenoiseReplaceCompletion(lc, sugg->str,0);
                        rp_string_free(sugg);
                    }
                    free(p);
                }
                else
                    linenoiseAddCompletion(lc, startpos);

                closedir(dir);
            }
            free(path);
            return;
        }
    }

    // object/method completion
    if(baselen && !(insq || indq))
    {
        dotpos=strrchr(inbuf+1, '.');
        int postlen=0;
        if(dotpos)
        {
            baselen = (int)(dotpos-inbuf);
            dotpos++;
            postlen = strlen(dotpos);
        }
        duk_push_sprintf(ctx, "%.*s;", baselen, inbuf);
        if(duk_peval(ctx) == 0)
        {
            if(duk_is_string(ctx, -1))
            {
                duk_push_string(ctx, "String.prototype");
                duk_eval(ctx);
                duk_remove(ctx, -2);
            }
            else if(duk_is_number(ctx, -1))
            {
                duk_push_string(ctx, "Number.prototype");
                duk_eval(ctx);
                duk_remove(ctx, -2);
            }
            if(duk_is_object(ctx, -1) || duk_is_buffer_data(ctx, -1))
            {
                int gotone=0, longest=0, nsugg=0;
                duk_enum(ctx, -1, DUK_ENUM_INCLUDE_NONENUMERABLE);
                rp_string *sugg = NULL, *firstsugg=NULL;
                while(duk_next(ctx, -1, 1))
                {
                    duk_size_t slen;
                    const char *sym = duk_get_lstring(ctx, -2, &slen);
                    int isfunc = duk_is_function(ctx, -1);
                    duk_pop_2(ctx);
                    if(isdigit(*sym))
                        continue;
                    if(dotpos && strncmp(dotpos, sym, postlen)!=0)
                        continue;

                    sugg = rp_string_new(32);
                    if(startlen)
                        rp_string_putsn(sugg, startpos, startlen);

                    rp_string_putsn(sugg, inbuf, baselen);
                    rp_string_putc(sugg, '.');
                    rp_string_puts(sugg,sym);
                    if(isfunc)
                        rp_string_putc(sugg, '(');

                    linenoiseAddCompletion(lc, sugg->str);
                    if(!nsugg)
                        firstsugg=sugg;
                    else
                        sugg=rp_string_free(sugg);

                    if((int)slen > longest)
                        longest = (int)slen;
                    nsugg++;
                }
                duk_pop(ctx); //enum
                if(nsugg == 1)
                {
                    // -ajf - for a function completion the suggestion already
                    // ends with '(' (added in the loop above). Appending '.'
                    // here would produce "func(." Only chain a '.' when the
                    // completion is an object (no trailing '(').
                    if (firstsugg->len == 0 || firstsugg->str[firstsugg->len - 1] != '(')
                        rp_string_putc(firstsugg, '.');
                    linenoiseReplaceCompletion(lc, sugg->str, 0);
                    firstsugg = rp_string_free(firstsugg);
                }
                else if(nsugg > 1)
                {
                    linenoiseAddCompletionUnshift(lc, startpos);
                    if (show_list)
                    {
                        duk_enum(ctx, -1, DUK_ENUM_INCLUDE_NONENUMERABLE);
                        while(duk_next(ctx, -1, 1))
                        {
                            duk_size_t slen;
                            const char *sym = duk_get_lstring(ctx, -2, &slen);
                            int isfunc = duk_is_function(ctx, -1);
                            duk_pop_2(ctx);
                            if(isdigit(*sym))
                                continue;
                            if(dotpos && strncmp(dotpos, sym, postlen)!=0)
                                continue;
                            if(gotone==0)
                            {
                                printf("\n   ");
                                gotone=1;
                            }
                            if(curpos + longest + 3 + isfunc *2> width)
                            {
                                printf("\n   ");
                                curpos=0;
                            }
                            if(isfunc)
                                printf("%s%s()%*s%s", bbk, sym, (int)(3+longest - slen -2), " ", rst);
                            else
                                printf("%s%s%*s%s", bbk, sym, (int)(3+longest - slen), " ", rst);
                            curpos += longest + 3 + isfunc *2;
                        }
                        if(gotone)
                            putchar('\n');
                        duk_pop(ctx); //enum
                    }
                }
                if(firstsugg)
                    rp_string_free(firstsugg);
            }
            duk_pop(ctx); //eval ret
            return;
        }
    }

    // if no dot, look for global symbols
    if(!dotpos && !(insq || indq) )
    {
        int inlen = strlen(inbuf), gotone=0, longest=0;

        duk_push_global_object(ctx);

        int nsugg=0, didglobal=0;
        duk_enum(ctx, -1, DUK_ENUM_INCLUDE_NONENUMERABLE);
        while(duk_next(ctx, -1, 1))
        {
            duk_size_t slen;
            const char *sym = duk_get_lstring(ctx, -2, &slen);
            int isfunc = duk_is_function(ctx, -1);
            duk_pop_2(ctx);
            if(inlen && strncmp(inbuf, sym, inlen) != 0)
                continue;
            rp_string *sugg = rp_string_new(32);
            rp_string_putsn(sugg, startpos, startlen);
            rp_string_puts(sugg, sym);
            if(isfunc)
                rp_string_putc(sugg, '(');

            linenoiseAddCompletion(lc, sugg->str);
            rp_string_free(sugg);

            if((int)slen > longest)
                longest = (int)slen;
            nsugg++;
        }
        duk_pop(ctx);  // enum

        didglobal = nsugg;

        if(nsugg > 1)
        {
            linenoiseAddCompletionUnshift(lc, startpos);
            longest +=4;
            if (show_list)
            {
                duk_enum(ctx, -1, DUK_ENUM_INCLUDE_NONENUMERABLE);
                while(duk_next(ctx, -1, 1))
                {
                    duk_size_t slen;
                    const char *sym = duk_get_lstring(ctx, -2, &slen);
                    int isfunc = duk_is_function(ctx, -1);
                    duk_pop_2(ctx);
                    if(inlen && strncmp(inbuf, sym, inlen) != 0)
                        continue;
                    if(gotone==0)
                    {
                        printf("\n   ");
                        gotone=1;
                    }
                    if(curpos + longest + 3 + isfunc *2> width)
                    {
                        printf("\n   ");
                        curpos=0;
                    }
                    if(isfunc)
                        printf("%s%s()%*s%s", bbk, sym, (int)(3+longest - slen -2), " ", rst);
                    else
                        printf("%s%s%*s%s", bbk, sym, (int)(3+longest - slen), " ", rst);
                    curpos += longest + 3 + isfunc *2;
                }
                if(gotone)
                    putchar('\n');
                duk_pop(ctx); //enum
            }
        }
        duk_pop(ctx);  //global object

        longest=0;gotone=0;nsugg=0;
        for (i=0;i<nsuggwords;i++)
        {
            char *sym = suggwords[i];
            size_t slen = strlen(sym);
            if(inlen && strncmp(inbuf, sym, inlen) != 0)
                continue;
            rp_string *sugg = rp_string_new(32);
            rp_string_putsn(sugg, startpos, startlen);
            rp_string_puts(sugg, sym);

            linenoiseAddCompletion(lc, sugg->str);
            rp_string_free(sugg);

            if((int)slen > longest)
                longest = (int)slen;
            nsugg++;
        }

        curpos=0;
        if(nsugg > 1)
        {
            for (i=0;i<nsuggwords;i++)
            {
                if(!didglobal)
                    linenoiseAddCompletionUnshift(lc, startpos);
                char *sym = suggwords[i];
                size_t slen = strlen(sym);
                if(inlen && strncmp(inbuf, sym, inlen) != 0)
                    continue;
                if(gotone==0)
                {
                    if (show_list) printf("\n   ");
                    gotone=1;
                }
                if(curpos + longest + 3 > width)
                {
                    if (show_list) printf("\n   ");
                    curpos=0;
                }
                if (show_list)
                    printf("%s%s%*s%s", bbk, sym, (int)(3+longest - slen), " ", rst);
                curpos += longest + 3;
            }
            if (show_list) printf("\n");
        }

        if(lc->len==1)
            linenoiseAddCompletion(lc, startpos);
    }

}

#define EXIT_FUNC struct rp_exit_funcs_s
EXIT_FUNC {
    rp_vfunc func;
    void     *arg;
//char *nl;
};

EXIT_FUNC **exit_funcs = NULL;
EXIT_FUNC **b4loop_funcs = NULL;

pthread_mutex_t exlock;


//void add_exit_func_2(rp_vfunc func, void *arg, char *nl)
void add_exit_func(rp_vfunc func, void *arg)
{
    int n=0;
    EXIT_FUNC *ef;
    RP_PTLOCK(&exlock);
    if(exit_funcs)
    {
        /* count number of funcs */
        while( (ef=exit_funcs[n++]) );

        n++;
    }
    else
        n=2;

    ef=NULL;

    REMALLOC(ef, sizeof(EXIT_FUNC));
    REMALLOC(exit_funcs, n * sizeof (EXIT_FUNC *));
    ef->func = func;
    ef->arg=arg;
    //ef->nl=nl;
    exit_funcs[n-2]=ef;
    exit_funcs[n-1]=NULL;
    RP_PTUNLOCK(&exlock);
}

void add_b4loop_func(rp_vfunc func, void *arg)
{
    int n=0;
    EXIT_FUNC *ef;
    RP_PTLOCK(&exlock);
    if(b4loop_funcs)
    {
        /* count number of funcs */
        while( (ef=b4loop_funcs[n++]) );

        n++;
    }
    else
        n=2;

    ef=NULL;

    REMALLOC(ef, sizeof(EXIT_FUNC));
    REMALLOC(b4loop_funcs, n * sizeof (EXIT_FUNC *));
    ef->func = func;
    ef->arg=arg;
    //ef->nl=nl;
    b4loop_funcs[n-2]=ef;
    b4loop_funcs[n-1]=NULL;
    RP_PTUNLOCK(&exlock);
}

//lock is probably not necessary now
static void free_dns(void)
{
    int i=0;

    if(!thread_dnsbase)
        return;
    CTXLOCK;
    while(i<nthread_dnsbase)
    {
        evdns_base_free(thread_dnsbase[i], 0);
        i++;
    }
    nthread_dnsbase=0;
    free(thread_dnsbase);
    thread_dnsbase=NULL;
    CTXUNLOCK;
}


//these are for unloading modules
extern void **rp_opened_mods;
extern size_t rp_n_opened_mods;
extern unsigned char *rp_opened_mods_noclose; /* 1 => keep mapped, skip dlclose */
static int repl(duk_context *ctx);

/* Set while the main thread is dispatching inside event_base_loop on
   mainthr->base.  process.exit() checks this: when set, it routes
   through rp_request_exit() (flag + event_base_loopbreak + tagged
   duk_throw) instead of calling duk_rp_exit synchronously, so the
   wait-for-children drain runs OUTSIDE event_base_loop and avoids
   libevent's "reentrant invocation" warning.                        */
volatile int rp_in_main_loop = 0;
static volatile int rp_exit_pending = 0;
static volatile int rp_exit_code    = 0;

void rp_request_exit(int ec)
{
    rp_exit_pending = 1;
    rp_exit_code    = ec;
    if (mainthr && mainthr->base)
        event_base_loopbreak(mainthr->base);
}

/* ============================================================
 * JS execution cancellation (duk_cancel / rp_cancel_check)
 *
 * Hooks duktape's bytecode-interrupt check (DUK_USE_EXEC_TIMEOUT_CHECK,
 * configured in src/include/duk_config.h) to abort JS execution at a
 * safe interrupt point.
 *
 * Per-pthread via TLS: each pthread sets its own deadline and reads its
 * own deadline.  Workers run on their own pthreads with their own TLS
 * slot, so process.exit cancelling the main pthread leaves workers
 * untouched.  For rampart-server timeouts (planned), the script_runner
 * pthread sets its own deadline at the start of running user JS.
 *
 * The print callback is consulted to decide the unwind mode:
 *   print_cb returns 0 => silent unwind via DUK_LJ_TYPE_RETURN
 *                        (duk_pcall returns success, no error visible)
 *   print_cb returns 1 => throw RangeError("execution timeout")
 *                        (normal error propagation)
 *
 * duk_cancel(-1, NULL) disarms.
 * ============================================================ */
static __thread int64_t rp_cancel_deadline_ms = -1;
static __thread int (*rp_cancel_print_cb)(void) = NULL;

static int64_t rp_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

void duk_cancel(duk_context *ctx, int timeout_ms, int (*print_cb)(void))
{
    rp_cancel_print_cb    = print_cb;
    rp_cancel_deadline_ms = (timeout_ms < 0) ? -1 : (rp_now_ms() + timeout_ms);
    /* Force an interrupt soon so the check fires before another
       DUK_HTHREAD_INTCTR_DEFAULT (256K) opcodes execute.  Only meaningful
       when arming; disarm (-1) doesn't need to force.                  */
    if (timeout_ms >= 0 && ctx)
        duk_force_interrupt(ctx);
}

int rp_cancel_check(void *udata)
{
    (void)udata;
    int64_t d = rp_cancel_deadline_ms;
    if (d < 0) return 0;
    if (rp_now_ms() < d) return 0;
    if (rp_cancel_print_cb && rp_cancel_print_cb() == 0)
        return 2;  /* silent unwind */
    return 1;      /* throw RangeError */
}

/* Called by duktape's RETURN-unwind handler when the current dispatch
   sets up a finally body.  Disarms our deadline so the finally body
   runs uninterrupted; duktape's natural ENDFIN→RETURN routing then
   continues the unwind on its own.                                   */
void rp_cancel_disarm(void)
{
    rp_cancel_deadline_ms = -1;
}

void duk_rp_exit(duk_context *ctx, int ec)
{
    int i=0,len=0;
    static int ran_already=0;

    if(ran_already)
        exit(ec);
    ran_already=1;

    /* Disarm any pending cancel before we run exit_funcs or
       duk_destroy_heap — finalizers and JS exit hooks must not be
       interrupted mid-execution by the bytecode-interrupt check. */
    duk_cancel(NULL, -1, NULL);

    if(exit_to_repl)
    {
        rp_quiet=1;
        run_b4loop_funcs();
        ec = repl(ctx);
    }

    if(main_babel_opt)
        free(main_babel_opt);
    free_dns();

    duk_push_global_stash(ctx);
    duk_get_prop_string(ctx, -1, "exitfuncs");
    len=duk_get_length(ctx, -1);

    for(;i<len;i++)
    {
        duk_get_prop_index(ctx, -1, (duk_uarridx_t)i);
        duk_call(ctx,0);
        duk_pop(ctx);
    }

    /* Terminate every live worker BEFORE we tear down heaps and dlclose
       modules.  Each worker's current JS callback completes naturally;
       queued-but-not-fired events get C-side cleanup via the sweep in
       do_thread_setup (no further JS dispatch); rp_close_thread then
       destroys the worker heap and decrements mainthr->nchildren.

       No event_base_loop pump of main's base here — that's what caused
       the previous design to re-fire setInterval/etc. during shutdown
       and re-enter process.exit (which then hit ran_already → exit() and
       skipped exit_funcs).  Workers terminate on their own pthreads;
       main just waits for the nchildren count to drop to zero.

       Skip the wait block when duk_rp_exit is called from a WORKER
       pthread (process.exit from inside thr.exec).  The calling worker
       is itself one of mainthr->nchildren and can't decrement that
       count while it's busy executing this function, so waiting would
       always hit the 2s cap.  Match the pre-existing behavior for the
       worker-initiated exit case: skip the wait and proceed straight
       to exit_funcs + heap destroy.                                   */
    if(mainthr && get_current_thread() == mainthr)
    {
        int spins = 0;
        int nchildren = 0;

        rp_thread_terminate_children();

        do {
            extern volatile int rp_nthreads_open;
            THRLOCK;
            nchildren = mainthr->nchildren;
            THRUNLOCK;
            /* and the threads that are not main's own children: one
               created inside another thread can still be destroying its
               heap (running finalizers that live in the modules closed
               below) after its parent has gone */
            if (!nchildren) nchildren = rp_nthreads_open;
            if (!nchildren) break;
            usleep(20000);
        } while (++spins < 100);  /* 2s sanity cap */

        /* If a worker is stuck in a long synchronous C call (sleep,
           blocking I/O, etc.) terminate's loopbreak can't take effect
           until that call returns; abandon and _exit.  We've already
           run JS exit_funcs above; the OS reclaims the rest.          */
        if (nchildren > 0)
        {
            linenoiseShutdown(); /* _exit skips atexit: flush recorded stdout */
            _exit(ec);
        }
    }

    // Run added exit functions BEFORE duk_destroy_heap.  Background
    // workers (e.g. rampart-curl's libevent thread) can still be firing
    // callbacks that dereference the duktape context; their exit hooks
    // need to stop those threads first to avoid use-after-free on heap
    // teardown.  All current exit_func registrations are simple frees
    // that do not call into the duktape API, so the reorder is safe.
    if(exit_funcs)
    {
        EXIT_FUNC *ef;
        int n=0;

        while( (ef=exit_funcs[n++]) )
        {
            (ef->func)(ef->arg);
            free(ef);
        }
        free(exit_funcs);
        exit_funcs = NULL;
    }

    duk_destroy_heap(ctx);
    free(RP_script_path);
    free(RP_script);

    // close opened modules AFTER exit_funcs.  Skip any a module pinned via
    // rp_module_no_unload() -- unmapping those before exit() runs their
    // atexit/.fini callbacks would jump into freed code (e.g. GraphicsMagick
    // with ltdl coder modules).  The OS reclaims the mapping at exit anyway.
    for (i=0; i<rp_n_opened_mods;i++)
    {
        void *h = rp_opened_mods[i];
        if(h && !rp_opened_mods_noclose[i])
            (void)dlclose(h);
    }

    exit(ec);
}

void run_b4loop_funcs()
{
    if(exit_to_repl==2)
        return;

    if(b4loop_funcs)
    {
        EXIT_FUNC *ef;
        int n=0;

        while( (ef=b4loop_funcs[n++]) )
        {
            (ef->func)(ef->arg);
            free(ef);
        }
        free(b4loop_funcs);
    }
    if(exit_to_repl)
        exit_to_repl=2;
}

static void evhandler_repl(evutil_socket_t sig, short events, void *flag)
{
    if(flag == NULL)
    {
        signal(SIGINT, SIG_IGN);
        signal(SIGTERM, SIG_IGN);
    }
    else
    {
        signal(SIGINT, SIG_DFL);
        signal(SIGTERM, SIG_DFL);
    }
}

char * cmdline_help =
".help            - print this message\n"
".exit            - exit the REPL\n"
".gutils          - run rampart.globalize(rampart.utils);\n"
".transpile       - run commands through the transpiler\n"
".babel           - run commands through the babel\n"
".save fn.js      - save current session to file\n"
".empty           - empty the current save buffer\n"
".list            - pipe the contents of save buffer to less/more\n"
"up/down arrows   - scroll through history\n"
"<tab> (first)    - display completions\n"
"<tab> (subseq)   - scroll through completions\n"
"ctrl-a           - move to beginning of line\n"
"ctrl-c           - quit (if line is empty)\n"
"ctrl-c           - reset line (if line is not empty)\n"
"ctrl-d           - quit (if line is empty)\n"
"ctrl-d           - delete to right (if line is not empty)\n"
"ctrl-d           - submit line (if in multi-line mode)\n"
"ctrl-e           - move to the end of line\n"
"ctrl-k           - delete from current to the end of line\n"
"ctrl-l           - clear and refresh screen\n"
"ctrl-t           - swap current character with previous\n"
"ctrl-u           - delete current line\n"
"ctrl-w           - delete previous word\n"
"ctrl-x           - toggle multi-line editing mode\n"
"ctrl-z           - suspend and drop to shell\n"
"ctrl-left/right  - move one word (also alt-b / alt-f)\n"
"alt-backspace    - delete previous word"
;

char * tickify(char *src, size_t sz, int *err, int *ln);
pthread_mutex_t repl_lock;
#define REPL_LOCK    do {RP_PTLOCK(&repl_lock); /*printf("Locked\n"); */ } while(0)
#define REPL_UNLOCK  do {RP_PTUNLOCK(&repl_lock); /* printf("Unlocked\n"); */} while (0)

static char **savecmds=NULL;
static int savelen=0;
static int savecap=0;
static int lastwasnl=0;
// bug fix: removed freeme/free(freeme) to fix use-after-free - 2026-02-27
// takes ownership
static char *addToSave(char *txt)
{
    if( (!txt || *txt=='\0') && lastwasnl )
    {
        if(txt)
            free(txt);
        return NULL;
    }

    if(!txt)
        txt=strdup("");

    // only include one blank line
    if(*txt == '\0')
        lastwasnl=1;
    else
        lastwasnl=0;

    if(savelen == savecap)
    {
        savecap +=2;
        REMALLOC(savecmds, savecap * sizeof(char*) );
    }

    savecmds[savelen]=txt;
    savelen++;

    return NULL;
}

static void freesave(void)
{
    for (int j = 0; j < savelen; j++)
        free(savecmds[j]);

    free(savecmds);
    savecmds=NULL;
}


static int dosave(char *fn, char *pre, char *post)
{
    int j;
    mode_t old_umask = umask(S_IWGRP | S_IWOTH);
    FILE *fp;

    fp = fopen(fn,"w");
    umask(old_umask);
    if (fp == NULL) return -1;

    chmod(fn,S_IRUSR|S_IWUSR|S_IRGRP|S_IROTH);

    if(pre)
        fprintf(fp,"%s\n", pre);

    for (j = 0; j < savelen; j++)
        fprintf(fp,"%s\n",savecmds[j]);

    if(post)
        fprintf(fp,"%s\n", post);
    fclose(fp);
    return 0;

}

void list_sess()
{
    const char *pager = NULL;
    FILE *fp = stdout;
    int close_fp=1;
    int use_col=0;

    /* pick pager */
    if (access("/usr/bin/less", X_OK) == 0 || access("/bin/less", X_OK) == 0)
    {
        use_col=rp_color;
        if(use_col)
            pager = "less -r --use-color -DNg -N";
        else
            pager = "less -r -N";
    }
    else if (access("/usr/bin/more", X_OK) == 0 || access("/bin/more", X_OK) == 0)
        pager = "more";
    else
        pager = NULL;

    // bug fix: added if(pager) guard before popen() - 2026-02-27
    if (!pager)
        close_fp=0;

    /* open a pipe to the pager */
    if (pager)
        fp = popen(pager, "w");
    if (!fp)
        fp=stdout;

    for (int j = 0; j < savelen; j++)
    {
        fprintf(fp,"%s\n",savecmds[j]);
    }
    /* close pager, wait for it to exit */
    if(close_fp)
        pclose(fp);
}


static void *repl_thr(void *arg)
{
    char *red="", *reset="", *blue="";
    char *line=NULL,     *lastline=NULL;
    char *saveline=NULL, *lastsaveline=NULL; // mirror above, but do not add transpiled
    char *prefix=RP_REPL_PREFIX;
    char histfn[PATH_MAX];
    char *hfn=NULL, *babelscript=NULL;
    char *home = getenv("HOME");
#ifdef __CYGWIN__
    char _home_conv[PATH_MAX];
    if (home && rp_cygwin_to_posixpath(home, _home_conv, sizeof(_home_conv)))
        home = _home_conv;
#endif
    //int err;
    duk_context *ctx = (duk_context *) arg;
    RP_ParseRes res;

    if(rp_color)
    {
        red=RPCOL_RED;
        blue=RPCOL_BLU;
        reset=RPCOL_RESET;
    }

    if (!rp_quiet)
    {
        printf(RP_REPL_GREETING, blue, reset);
    }

    /* Refuse to start if nodeshim's process.stdin pump currently
       owns fd 0.  Practically this would only happen if a startup
       script (loaded before the bare-REPL launches) attached a
       stdin listener — vanishingly rare for `rampart` with no
       args, but mirror the symmetry with `rampart.utils.repl`. */
    if (rp_stdin_owner == RP_STDIN_NODESHIM)
    {
        fprintf(stderr,
                "rampart REPL: cannot start while process.stdin "
                "event-driven mode is active.\n");
        return NULL;
    }

    linenoiseSetCompletionCallback(completion);
    linenoiseHistorySetMaxLen(1024);
    if(home){
        // bug fix: changed strcpy+strcat to snprintf to prevent buffer overflow - 2026-02-27
        snprintf(histfn, PATH_MAX, "%s/.rampart_history", home);
        hfn = histfn;
        linenoiseHistoryLoad(hfn);
    }

    rp_print_simplified_errors=0;
    rp_print_error_lines=0;

    while (1)
    {
        int cont=0;
        char *oldline=NULL;

        if(lastline)
        {
            prefix=RP_REPL_PREFIX_CONT;
            cont=1;
        }
        else
            prefix=RP_REPL_PREFIX;

        errno=0;
        line = linenoise(prefix);

        if(!line)
        {
            if(errno == EAGAIN || /* ctrl-c */
                (errno == ENODATA && cont) /* ctrl-c on a ... continue line */
              )
            {
                printf("%spress ctrl-c again to exit%s\n", blue, reset);
                if(lastline)
                {
                    free(lastline);
                    lastline=NULL;
                }
                continue;
            }
            if(hfn)
                linenoiseHistorySave(hfn);
            if(babelscript)
                free(babelscript);
            if(lastline)
                free(lastline);
            if(lastsaveline)
                free(lastsaveline);
            freesave();
            duk_rp_exit(ctx, 0);
        }

        if(*line=='\0')
        {
            addToSave(line);
            continue;
        }

        if(strncmp(line,".help", 5)==0)
        {
            free(line);
            if(rp_color)
                printf("%s%s%s\n", RPCOL_BBLK, cmdline_help, RPCOL_RESET);
            else
                printf("%s\n", cmdline_help);
            continue;
        }
        else if(strcmp(line,".exit")==0)
        {
            free(line);
            if(babelscript)
                free(babelscript);
            if(lastline)
                free(lastline);
            if(lastsaveline)
                free(lastsaveline);
            if(hfn)
                linenoiseHistorySave(hfn);
            duk_rp_exit(ctx, 0);
        }
        else if(strcmp(line,".empty")==0)
        {
            free(line);
            freesave();
            printf("%s  save buffer is empty%s\n", blue, reset);
            continue;
        }
        else if(strcmp(line,".gutils")==0)
        {
            free(line);
            line=strdup("rampart.globalize(rampart.utils);");
        }
        else if(strcmp(line,".transpile")==0)
        {
            linenoiseHistoryAdd(line);
            free(line);
            duk_rp_globalbabel=0;
            duk_rp_globaltranspile=1;
            if(main_babel_opt)
            {
                free(main_babel_opt);
                main_babel_opt=NULL;
            }
            continue;
        }
        else if(strcmp(line,".babel")==0)
        {
            linenoiseHistoryAdd(line);
            free(line);
            if(!duk_rp_globalbabel)
                main_babel_opt=strdup(BABEL_DEFAULT_OPTS);
            duk_rp_globalbabel=1;
            duk_rp_globaltranspile=0;
            continue;
        }
        else if(strcmp(line,".list")==0)
        {
            linenoiseHistoryAdd(line);
            free(line);
            list_sess();
            continue;
        }
        else if(strncmp(line,".save", 5)==0)
        {
            linenoiseHistoryAdd(line);
            char *fn=NULL, *s = line + 5;
            int bad=1;
            do {
                while(isspace(*s))
                    s++;
                if(!*s)
                    break;

                fn=s;
                if(*s == '"')
                {
                    s++;
                    while(*s && *s!='"')
                        s++;
                    if(*s!='"')
                    {
                        printf("%s  Unterminated quote:%s\n", blue, reset);
                        break;
                    }
                }
                else
                {
                    while(*s && !isspace(*s))
                        s++;
                }
                if(s==fn)
                    break;
                *s='\0';
                s=fn;
                if(strlen(fn)>PATH_MAX)
                    printf("%s  Filename too long:%s\n", blue, reset);
                bad=0;
            } while(0);
            if(bad)
            {
                printf("%s  usage: .save filename or .save \"file name\"%s\n", blue, reset);
                free(line);
                continue;
            }
            char pre[1024];
            *pre='\0';
            if( duk_rp_globalbabel)
                strcat(pre,"\"use babel\"\n");
            else if ( duk_rp_globaltranspile )
                strcat(pre,"\"use transpile\"\n");
            if(globalize)
                strcat(pre,"rampart.globalize(rampart.utils);\n");
            errno=0;

            if(dosave(fn, pre, NULL))
                printf("%s  error saving file: %s%s\n", blue, strerror(errno), reset);
            else
                printf("%s  current session saved to: %s%s\n", blue, fn, reset);

            free(line);
            continue;
        }

        oldline = line;
        saveline = strdup(line);

        linenoiseHistoryAdd(oldline);

        // babelize:
        if(duk_rp_globalbabel)
        {
            REPL_LOCK;
            char *error=NULL, *tryscript=NULL;
            const char *bres=NULL, *bline=NULL;

            if(lastline){
                char *s = strcatdup(lastline, line);
                free(line);
                line=s;
                lastline=NULL;
            }

            if(lastsaveline)
            {
                char *s = strcatdup(lastsaveline, saveline);
                free(saveline);
                saveline=s;
                lastsaveline=NULL;
            }

            //re-transpile entire script, but extract only last line
            if(babelscript)
                tryscript = strdup(babelscript);
            tryscript=strcatdup(tryscript, line);
            tryscript=strcatdup(tryscript, "\n");
            error=(char *)duk_rp_babelize(ctx, "eval_code", tryscript, 0, babel_setting_eval, main_babel_opt);
            if(error)
            {
                char *end=NULL;

                if(strstr(error, "SyntaxError: Unexpected token") ) //command likely spans multiple lines
                {
                    lastline=line;
                    lastsaveline=saveline;
                    free(error);
                    free(tryscript);
                    REPL_UNLOCK;
                    continue;
                }
                end = strstr(error,"(");
                if(end)
                    printf("%s%.*s%s\n", red, (int)(end-error), error, reset);
                else
                    printf("%s%s%s\n", red, error, reset);
                free(error);
                free(line);
                free(tryscript);
                free(saveline);
                saveline=NULL;
                REPL_UNLOCK;
                continue;
            }
            else
            {
                bres=duk_get_string(ctx, -1);
                bline=bres + strlen(bres);
                while(bline > bres && *bline != '\n') bline--;
                if(*bline =='\n') bline++;
                free(line);
                line=strdup(bline);
                duk_pop(ctx);
                if(babelscript)
                    free(babelscript);
                babelscript=tryscript;
            }
            REPL_UNLOCK;
        }
        else
            //line = tickify(line, strlen(line), &err, &ln);
        {
            res = rp_get_transpiled(line, NULL);
            if(res.transpiled)
            {
                line=res.transpiled;
                res.transpiled=NULL;
            }
            else
            {
                line=strdup(oldline);//mimic what tickify used to do
            }
            freeParseRes(&res);

            if (!line)
                line=oldline;
            else if(line != oldline)
                free(oldline);

            if(lastsaveline)
            {
                char *s = strjoin(lastsaveline, saveline, '\n');
                free(saveline);
                saveline=s;
            }

            if(lastline){
                char *s= strjoin(lastline, line, '\n');
                free(line);
                line=s;

                oldline=line;
                res = rp_get_transpiled(line, NULL);
                if(res.transpiled)
                {
                    line=res.transpiled;
                    res.transpiled=NULL;
                }
                else
                    line=strdup(oldline);
                freeParseRes(&res);

                if (!line)
                    line=oldline;
                else
                    free(oldline);
            }
            // if pos of error is at beginning of line or at a '`' , its likely a multiliner
            if(
                res.err &&
                    (
                        res.pos==0          ||
                        line[res.pos]=='\'' ||
                        line[res.pos]=='"'  ||
                        line[res.pos]=='`'
                    )
            )
            {
                lastline=line;
                lastsaveline=saveline;
                continue;
            }
        }


        REPL_LOCK;
        evhandler_repl(0, 0, (void *)1);
        //printf("Doing %s\n", line);
        duk_push_string(ctx, line);
        lastline=NULL;
        lastsaveline=NULL;

        // evaluate input
       if (duk_peval(ctx) != 0)
        {
            const char *errmsg=duk_safe_to_string(ctx, -1);
            if(strstr(errmsg, "end of input") /* || (err && err < 5) */ ) //command likely spans multiple lines
            {
                lastline=line;
                lastsaveline=saveline;
            }
            else
                printf("%s%s%s\n", red, errmsg, reset);
        }
        else
        {
            // success, save the line
            saveline=addToSave(saveline); // saveline==NULL
            if(duk_is_object(ctx, -1) && !duk_is_function(ctx, -1))
            {
                duk_push_string(ctx, "rampart.utils.sprintf");
                duk_eval(ctx);
                if(rp_color) {
                    duk_push_string(ctx, "%!A3J");
                    duk_push_number(ctx, 0);
                    duk_pull(ctx, -4);
                    duk_call(ctx, 3);

                }
                else
                {
                    duk_push_string(ctx, "%!3J");
                    duk_pull(ctx, -3);
                    duk_call(ctx, 2);
                }
            }
            printf("%s%s%s\n", blue, duk_safe_to_stacktrace(ctx, -1), reset);
        }
        duk_pop(ctx); //the results

        //resume loop by locking main thread
        evhandler_repl(0, 0, NULL);
        REPL_UNLOCK;

        if(hfn)
            linenoiseHistorySave(hfn);

        // this is the worst and most confusing way to do this.  Kinda just evolved into a mess.
        // TODO: rewrite the loop to clearly allocate, free and set freed vars to NULL
        if(!lastline)
            free(line);
        if(!lastsaveline && saveline)
            free(saveline);
    }
    return NULL;
}


static int repl(duk_context *ctx)
{
    pthread_t thr;
    pthread_attr_t attr;
    struct event ev_sig;
    struct timeval to={0};

    // rampart -e non-existent-file.js will get us here without setup.
    // so just exit
    if(!mainthr || !mainthr->base)
        exit(1);

    RP_PTINIT(&repl_lock);

    pthread_attr_init(&attr);

    if( pthread_create( &thr, &attr, repl_thr, (void*)ctx) )
        RP_THROW(ctx, "Could not create thread\n");

    event_assign(&ev_sig, mainthr->base, -1,  0, evhandler_repl, NULL);
    event_add(&ev_sig, &to);

    /* start event loop, but don't block repl thread
     * this is how we handle async events in the repl.
     * it only locks during the execution of js,
       not while in the prompt or processing the prompt  */
    while(1)
    {
        REPL_LOCK;
        event_base_loop(mainthr->base, EVLOOP_NONBLOCK);
        REPL_UNLOCK;
        usleep(50000);
    }

    // won't get here
    pthread_join(thr, NULL);

    return 0;
}

static char * load_polyfill(duk_context *ctx, int setting)
{
    char *pfill="babel-polyfill.js";
    char *pfill_bc=".babel-polyfill.bytecode";
    duk_size_t bsz=0;
    void *buf;
    RPPATH rppath;
    char *babelcode=NULL;
    FILE *f;
    size_t read;

    /* check if polyfill is already loaded */
    duk_eval_string(ctx,"global._babelPolyfill");
    if(duk_get_boolean_default(ctx,-1,0))
    {
        duk_pop(ctx);
        return NULL;
    }
    duk_pop(ctx);

    rppath=rp_find_path(pfill_bc, "modules/", "lib/rampart_modules/");

    if(strlen(rppath.path))
    {
        pfill_bc=rppath.path;
        /* load polyfill bytecode cache */
        f=fopen(pfill_bc,"r");
        if(!f)
        {
            fprintf(stderr,"cannot open '%s': %s\n",pfill_bc,strerror(errno));
        }
        else
        {
            buf=duk_push_fixed_buffer(ctx,(duk_size_t)rppath.stat.st_size);

            read=fread(buf,1,rppath.stat.st_size,f);
            // bug fix: added fclose(f) on error and success paths in load_polyfill - 2026-02-27
            if(read != rppath.stat.st_size)
            {
                fprintf(stderr,"error fread(): error reading file '%s'\n",pfill_bc);
                fclose(f);
            }
            else
            {
                fclose(f);
                duk_load_function(ctx);
                goto callpoly;
            }
        }
    }

    /* not found, so load and save it */
    rppath=rp_find_path(pfill, "modules/", "lib/rampart_modules/");

    if (!strlen(rppath.path))
    {
        fprintf(stderr,"cannot locate babel-polyfill.min.js\n");
        exit(1);
    }
    pfill=rppath.path;

    f=fopen(pfill,"r");
    if(!f)
    {
        fprintf(stderr,"cannot open '%s': %s\n",pfill,strerror(errno));
        exit(1);
    }
    REMALLOC(babelcode, rppath.stat.st_size);
    read=fread(babelcode, 1, rppath.stat.st_size,f);
    if(read != rppath.stat.st_size)
    {
        fprintf(stderr,"error fread(): error reading file '%s'\n",pfill);
        exit(1);
    }
    duk_push_lstring(ctx,babelcode,(duk_size_t)rppath.stat.st_size);
    free(babelcode);
    babelcode=NULL;
    fclose(f);

    duk_push_string(ctx, pfill);
    if (duk_pcompile(ctx, 0) == DUK_EXEC_ERROR)
    {
        const char *errmsg = rp_push_error(ctx, -1, NULL, rp_print_error_lines);
        if(setting==babel_setting_eval)
            return strdup(errmsg);
        fprintf(stderr, "%s\n", errmsg);
        duk_rp_exit(ctx, 1);
    }

    /* write bytecode out */
    rppath=rp_get_home_path(pfill_bc,"modules/");
    pfill_bc=rppath.path;
    duk_dup(ctx,-1);
    duk_dump_function(ctx);
    buf=duk_get_buffer_data(ctx,-1,&bsz);
    if(!strlen(pfill_bc) || !(f=fopen(pfill_bc,"w")) )
    {
        fprintf(stderr,"cannot open '%s' for write: %s\n",pfill_bc,strerror(errno));
    }
    else
    {
        size_t wrote;
        wrote=fwrite(buf,1,(size_t)bsz,f);
        if(wrote!=(size_t)bsz)
        {
            fprintf(stderr,"error fwrite(): error writing file '%s'\n",pfill_bc);
            if(wrote>0 && unlink(pfill_bc))
            {
                fprintf(stderr,"error unlink(): error removing '%s'\n",pfill_bc);
            }
        }
        fclose(f);
    }
    duk_pop(ctx);

    /* call the polyfill */
    callpoly:

    if (duk_pcall(ctx, 0) == DUK_EXEC_ERROR)
    {
        fprintf(stderr,"%s\n", duk_safe_to_stacktrace(ctx, -1));
        duk_rp_exit(ctx, 1);
    }
    duk_pop(ctx);
    duk_eval_string(ctx,"global._babelPolyfill=true;");
    duk_pop(ctx);
    return NULL;
}

static char *checkuse(char *src, char **opt_out)
{
    char *s=src, *uline, *ret=NULL;

    if(opt_out) *opt_out = NULL;

    /* skip comments at top of file */
    while(isspace(*s)) s++;
    while (*s=='/')
    {
        s++;
        if(*s=='/')
        {
            while(*s && *s!='\n') s++;
            if(!*s) break;
        }
        else if (*s=='*')
        {
            char *e=(char*)memmem(s,strlen(s),"*/",2);
            if(e)
                s=e+2;
            else
                break;
        }
        else
            break;
        while(isspace(*s)) s++;
    }
    uline=s;

    if(!strncmp("\"use ",s,5) )
    {
        char *p, c;

        s+=5;
        while(isspace(*s))
            s++;
        p=s;

        /* directive ends at whitespace, quote, or ':' (for :{opts} form) */
        while(p && !isspace(*p) && *p!='"' && *p!=':')
            p++;
        c=*p;
        if(!c)
            return NULL;
        *p='\0';
        ret=strdup(s);
        *p=c;

        /* optional :{ ... } block after directive */
        if(opt_out && c==':')
        {
            char *os, *oe;
            os = p + 1;
            while(isspace(*os)) os++;
            if(*os == '{')
            {
                int depth = 0;
                oe = os;
                while(*oe && *oe != '"' && *oe != '\n')
                {
                    if(*oe == '{') depth++;
                    else if(*oe == '}') { depth--; if(depth==0) { oe++; break; } }
                    oe++;
                }
                if(depth == 0 && oe > os)
                {
                    size_t olen = oe - os;
                    *opt_out = (char *)malloc(olen + 1);
                    memcpy(*opt_out, os, olen);
                    (*opt_out)[olen] = '\0';
                }
            }
        }

        /* Blank out just the directive string literal (through its closing
           quote), not the rest of the line.  Blanking only the literal still
           preserves line numbers, and -- crucially for eval one-liners like
           `"use transpiler"; code...` that have no trailing newline -- leaves
           any code following on the same line intact instead of erasing it. */
        {
            char *uend = uline + 1;
            while (*uend && *uend != '"' && *uend != '\n') uend++;
            if (*uend == '"')
                while (uline <= uend) *uline++ = ' ';
            else /* malformed (no closing quote on line): old line-blank */
                while (*uline && *uline != '\n') *uline++ = ' ';
        }
        return(ret);
    }
    return NULL;
}

int rp_have_promise(duk_context *ctx)
{
    int ret = 0;
    duk_get_global_string(ctx, "_TrN_Sp");
    if (duk_is_object(ctx, -1))
    {
        duk_get_global_string(ctx, "Promise");
        ret = duk_is_function(ctx, -1);
        duk_pop(ctx);
    }
    duk_pop(ctx);
    return ret;
}

/* Parse a single boolean option `name: true|false` from an options string.
   Returns 1 if found (and sets *out), 0 otherwise. Minimal scan — accepts
   unquoted identifier keys as used in the "use transpiler:{...}" form. */
static int parse_bool_opt(const char *opts, const char *name, int *out)
{
    if (!opts) return 0;
    size_t nlen = strlen(name);
    const char *p = opts;
    while ((p = strstr(p, name)) != NULL)
    {
        /* require word boundary before name */
        if (p != opts)
        {
            char b = *(p - 1);
            if (isalnum((unsigned char)b) || b == '_' || b == '$') { p += nlen; continue; }
        }
        const char *q = p + nlen;
        /* require non-identifier char after */
        if (isalnum((unsigned char)*q) || *q == '_' || *q == '$') { p = q; continue; }
        while (isspace((unsigned char)*q)) q++;
        if (*q != ':') { p = q; continue; }
        q++;
        while (isspace((unsigned char)*q)) q++;
        if (strncmp(q, "true", 4) == 0) { *out = 1; return 1; }
        if (strncmp(q, "false", 5) == 0) { *out = 0; return 1; }
        p = q;
    }
    return 0;
}

/* Shared gating: only transpile if -t was passed (duk_rp_globaltranspile)
   or the source carries a "use transpiler"/"use transpilerGlobally"
   directive.  Otherwise fall through to tickify (template-literal
   processing only).
   Returns 1 = transpile, 0 = tickify.  On return, *fn_sources_out is
   set per the source's "functionSources" option (defaults to 1).
   On transpile path, *opts_consumed is set to 1 and the caller need not
   re-parse opts.  Internal helper; the public entry points below use it. */
/* NDE.56: the `functionSources` option carried by a
   "use transpilerGlobally: {…}" directive, so it applies to the whole
   transpiled closure (every required module that lacks its own
   directive), not just the file that declared it.  Defaults to 1 (and
   stays 1 for the bare `-t` flag, which carries no options). */
static int duk_rp_global_fn_sources = 1;

/* The marker the transpiler/babel emit at the head of their cache output
   (`.transpiled.js` / `.babel.js`).  A file carrying it has already been
   processed and must NOT be run through a second pass — e.g. a renamed
   `.transpiled.js` require()d from a script under `-t` /
   "use transpilerGlobally". */
#define RP_NOTRANSPILE_MARKER "\"noTranspile\";"

/* Non-destructive: does `src` carry a `"noTranspile"` directive?  Follows
   the directive-prologue rules — it must appear (as a bare string-literal
   statement, in any order among other leading directives like
   "use strict") after an optional `#!` line and any leading comments,
   before the first non-directive statement. */
static int has_notranspile_marker(const char *src)
{
    const char *s = src;
    if (!s) return 0;
    if (s[0] == '#' && s[1] == '!')
    {
        const char *nl = strchr(s, '\n');
        if (!nl) return 0;
        s = nl + 1;
    }
    for (;;)
    {
        while (isspace((unsigned char)*s)) s++;
        if (s[0] == '/' && s[1] == '/')
        {
            while (*s && *s != '\n') s++;
            continue;
        }
        if (s[0] == '/' && s[1] == '*')
        {
            const char *e = strstr(s, "*/");
            if (!e) return 0;
            s = e + 2;
            continue;
        }
        char q = *s;
        if (q != '"' && q != '\'') return 0;  /* not a string directive → done */
        const char *p = s + 1;
        while (*p && *p != q) p++;
        if (*p != q) return 0;
        if ((size_t)(p - (s + 1)) == 11 && strncmp(s + 1, "noTranspile", 11) == 0)
            return 1;
        s = p + 1;                      /* past the closing quote */
        while (isspace((unsigned char)*s)) s++;
        if (*s == ';') s++;             /* optional statement terminator */
    }
}

static int _decide_transpile(char *src, int *fn_sources_out)
{
    char *opts = NULL;
    int fn_sources = 1;

    /* Already-processed output (carries the noTranspile marker) — never
       run it through a second pass, regardless of -t / global directive. */
    if (has_notranspile_marker(src))
        return 0;

    if (duk_rp_globaltranspile)
    {
        /* NDE.56: global transpile is already on (set by `-t` or by an
           earlier file's "use transpilerGlobally").  Inherit the option the
           global directive carried (`duk_rp_global_fn_sources`) so it
           applies to the whole closure — every required module.  Previously
           this early return ignored options and defaulted to 1, so
           "use transpilerGlobally: {functionSources:false}" was a no-op. */
        *fn_sources_out = duk_rp_global_fn_sources;
        (void)fn_sources;
        (void)opts;
        return 1;
    }

    char *use = checkuse(src, &opts);
    if (!use)
    {
        if (opts) free(opts);
        return 0;
    }
    if (strcasecmp("transpilerGlobally", use) == 0)
    {
        duk_rp_globaltranspile = 1;
        /* Remember the global directive's option for the rest of the
           closure (modules that carry no directive of their own). */
        if (opts)
            parse_bool_opt(opts, "functionSources", &duk_rp_global_fn_sources);
    }
    else if (strcmp("transpiler", use) != 0)
    {
        free(use);
        if (opts) free(opts);
        return 0;
    }
    free(use);

    if (opts)
    {
        parse_bool_opt(opts, "functionSources", &fn_sources);
        free(opts);
    }
    *fn_sources_out = fn_sources;
    return 1;
}

/* Transpile source whose transpile decision (and fn_sources) the caller has
   ALREADY made via _decide_transpile.  Does NOT re-consult the directive:
   _decide_transpile/checkuse blanks the "use transpiler" directive out of
   `src` in place, so deciding a second time on the same buffer would wrongly
   fall back to tickify.  Prefixes the output with the noTranspile marker (no
   newline, so source line numbers are preserved) so a renamed
   `.transpiled.js` won't be re-transpiled — it's a no-op string-literal
   directive at runtime. */
static RP_ParseRes _do_transpile_marked(char *src, int fn_sources, int *is_tickified)
{
    RP_ParseRes ret = {0};
    size_t src_sz = strlen(src);

    transpile_set_fn_sources(fn_sources);
    ret = transpile((const char *)src, src_sz, 0);
    if(is_tickified)
        *is_tickified=0;
    if (ret.transpiled && !ret.err)
    {
        size_t mlen = strlen(RP_NOTRANSPILE_MARKER);
        size_t tlen = strlen(ret.transpiled);
        char *marked = malloc(mlen + tlen + 1);
        if (marked)
        {
            memcpy(marked, RP_NOTRANSPILE_MARKER, mlen);
            memcpy(marked + mlen, ret.transpiled, tlen + 1);
            free(ret.transpiled);
            ret.transpiled = marked;
        }
    }
    return ret;
}

RP_ParseRes rp_get_transpiled(char *src, int *is_tickified)
{
    RP_ParseRes ret = {0};
    int fn_sources = 1;
    size_t src_sz = strlen(src);

    if (!_decide_transpile(src, &fn_sources))
        goto do_tickify;

    return _do_transpile_marked(src, fn_sources, is_tickified);

    do_tickify:

    if(is_tickified)
        *is_tickified=1;

    ret.transpiled = tickify(src, src_sz, &(ret.err), &(ret.line_num));
    if (ret.err)
    {
        size_t errsz = 128 + strlen(tickify_err(ret.err));

        REMALLOC(ret.errmsg, errsz);

        snprintf(ret.errmsg, errsz, "SyntaxError: %s (line %d)\n", tickify_err(ret.err), ret.line_num);
    }

    return ret;
}

/* Like rp_get_transpiled but forces fn_sources=0 — used for
   `new Function(body)` bodies which must compile as a single
   function expression (no `_TrN_Sp._fs(...)` post-decls, no
   preamble). Same gating as rp_get_transpiled. */
RP_ParseRes rp_get_transpiled_no_fn_sources(char *src, int *is_tickified)
{
    RP_ParseRes ret = {0};
    int fn_sources = 1;  /* not actually used after _decide_transpile */
    size_t src_sz = strlen(src);

    if (!_decide_transpile(src, &fn_sources))
        goto do_tickify_nf;

    transpile_set_fn_sources(0);
    ret = transpile((const char *)src, src_sz, 0);
    transpile_set_fn_sources(1);
    if (is_tickified)
        *is_tickified = 0;
    return ret;

    do_tickify_nf:

    if (is_tickified)
        *is_tickified = 1;

    ret.transpiled = tickify(src, src_sz, &(ret.err), &(ret.line_num));
    if (ret.err)
    {
        size_t errsz = 128 + strlen(tickify_err(ret.err));
        REMALLOC(ret.errmsg, errsz);
        snprintf(ret.errmsg, errsz, "SyntaxError: %s (line %d)\n", tickify_err(ret.err), ret.line_num);
    }
    return ret;
}

/* Like rp_get_transpiled but for eval() — uses transpile_eval()
   (no program-level IIFE wrap, so the eval'd code sees caller scope
   correctly).  Same gating: only transpile if -t was passed or source
   carries "use transpiler".  Otherwise tickify.  Critically, this
   keeps eval'd code free of `_TrN_Sp._fs(...)` wrappers when the
   user isn't using the transpiler — so workers that just eval plain
   ES5 don't pay for transpiler polyfill state.                       */
RP_ParseRes rp_get_transpiled_eval(char *src, int *is_tickified)
{
    RP_ParseRes ret = {0};
    int fn_sources = 1;
    size_t src_sz = strlen(src);

    if (!_decide_transpile(src, &fn_sources))
        goto do_tickify;

    transpile_set_fn_sources(fn_sources);
    ret = transpile_eval((const char *)src, src_sz, 0);
    if (is_tickified)
        *is_tickified = 0;
    return ret;

    do_tickify:

    if (is_tickified)
        *is_tickified = 1;

    ret.transpiled = tickify(src, src_sz, &(ret.err), &(ret.line_num));
    if (ret.err)
    {
        size_t errsz = 128 + strlen(tickify_err(ret.err));
        REMALLOC(ret.errmsg, errsz);
        snprintf(ret.errmsg, errsz, "SyntaxError: %s (line %d)\n", tickify_err(ret.err), ret.line_num);
    }
    return ret;
}

RP_ParseRes rp_get_transpiled_cached(char *fn, char *src, time_t src_mtime, int *is_tickified)
{
    RP_ParseRes res = {0};
    char *cachefile = NULL;
    struct stat cstat;
    int is_zip_src = 0;
    int fn_sources = 1;

    /* Cached .transpiled.js files are *transpiler output* — they may
       reference `_TrN_Sp.*` polyfills that only exist when the
       transpiler runtime is loaded.  If this run wouldn't transpile
       the source (no -t, no "use transpiler" directive), the cache is
       incompatible: loading it produces `_TrN_Sp undefined` at first
       reference.  Skip the cache and tickify directly in that case.
       Side effect note: _decide_transpile sets
       duk_rp_globaltranspile if the source carries
       "use transpilerGlobally", which is the same side effect the
       cache-hit branch below used to apply manually. */
    if (!_decide_transpile(src, &fn_sources))
        return rp_get_transpiled(src, is_tickified);

    /* Build cache filename: file.js -> file.transpiled.js */
    if (fn && strcmp(fn, "stdin") != 0 && strcmp(fn, "eval_code") != 0
            && strcmp(fn, "command_line_script") != 0 && strcmp(fn, "built_in_server") != 0)
    {
        /* Detect zip-origin sources.  Two shapes reach us:
             - require() path:        fn = ":zip:/<entry>"
             - bundle entry script:   fn = "<entry>" (bare; RP_script form)
           Normalize the bare form so the cachefile lands as
           ":zip:/<entry>.transpiled.<ext>" -- rp_stat / rp_fopen will then
           find a pre-built cache that was bundled alongside the source. */
        char zfn[PATH_MAX];
        const char *cache_base = fn;
        if (strncmp(fn, ":zip:/", 6) == 0)
        {
            is_zip_src = 1;
        }
        else if (rp_has_zip_payload && rp_zip_init() == 0
                 && rp_zip_lookup(fn) != NULL)
        {
            is_zip_src = 1;
            snprintf(zfn, sizeof(zfn), ":zip:/%s", fn);
            cache_base = zfn;
        }

        char *dot = strrchr(cache_base + 1, '.');
        size_t pfx = dot ? (size_t)(dot - cache_base) : strlen(cache_base);
        size_t ext_len = dot ? strlen(dot) : 3;
        REMALLOC(cachefile, pfx + 12 + ext_len + 1); /* .transpiled + ext + nul */
        memcpy(cachefile, cache_base, pfx);
        cachefile[pfx] = '\0';
        strcat(cachefile, ".transpiled");
        strcat(cachefile, dot ? dot : ".js");

        /* Check if cache file exists and is newer than source.  rp_stat /
           rp_fopen handle both ":zip:/..." paths (read from zip) and
           regular disk paths transparently. */
        if (rp_stat(cachefile, &cstat) != -1 && cstat.st_mtime >= src_mtime)
        {
            FILE *cf = rp_fopen(cachefile, "r");
            if (cf)
            {
                char *cbuf = NULL;
                REMALLOC(cbuf, cstat.st_size + 1);
                size_t cread = fread(cbuf, 1, cstat.st_size, cf);
                rp_fclose(cf);
                if (cread == (size_t)cstat.st_size)
                {
                    cbuf[cread] = '\0';
                    res.transpiled = cbuf;
                    res.altered = 1;
                    if (is_tickified)
                        *is_tickified = 0;
                    /* Apply the source's "use transpilerGlobally" directive
                       even when serving from cache. rp_get_transpiled sets
                       duk_rp_globaltranspile as a side effect; without this,
                       a cached top-level script never enables global
                       transpilation and subsequent require()s of files
                       lacking the directive fail to transpile. */
                    if (!duk_rp_globaltranspile)
                    {
                        char *use = checkuse(src, NULL);
                        if (use)
                        {
                            if (strcasecmp("transpilerGlobally", use) == 0)
                                duk_rp_globaltranspile = 1;
                            free(use);
                        }
                    }
                    free(cachefile);
                    return res;
                }
                free(cbuf);
            }
        }
    }

    /* No cache or stale — transpile.  The decision was already made above
       (and the directive consumed from `src`), so transpile directly with
       the captured fn_sources rather than re-deciding via rp_get_transpiled
       (which would see the blanked directive and fall back to tickify). */
    res = _do_transpile_marked(src, fn_sources, is_tickified);

    /* Write cache only if actually transpiled (not just tickified).  Skip
       writes for zip-origin sources: the bundle author is expected to ship
       the .transpiled.js alongside the source if they want a build-time
       cache.  Writing here would either fail (read-only filesystem) or
       pollute the user's cwd with a file that can never be re-found by
       the read path above. */
    if (cachefile && !is_zip_src
        && res.transpiled && !res.err && is_tickified && !*is_tickified)
    {
        FILE *wf = fopen(cachefile, "w");
        if (wf)
        {
            size_t tlen = strlen(res.transpiled);
            size_t wrote = fwrite(res.transpiled, 1, tlen, wf);
            fclose(wf);
            if (wrote != tlen)
                unlink(cachefile);
        }
    }

    if (cachefile)
        free(cachefile);

    return res;
}

static char *checkbabel(char *src)
{
    char *s=src, *bline, *ret=NULL;

    /* skip comments at top of file */
    while(isspace(*s)) s++;
    while (*s=='/')
    {
        s++;
        if(*s=='/')
        {
            while(*s && *s!='\n') s++;
            if(!*s) break;
        }
        else if (*s=='*')
        {
            char *e=(char*)memmem(s,strlen(s),"*/",2);
            if(e)
                s=e+2;
            else
                break;
        }
        else
            break;
        while(isspace(*s)) s++;
    }
    //printf("'%s'\n",s);
    bline=s;
    /* check for use "babel:{options}" or use "babel" */
#define invalidformat do{\
    fprintf(stderr,"invalid format: \"use babel:{ options }\"\n");\
    exit(1);\
}while(0)

    if(!strncmp("\"use ",s,5) )
    {
        if(*s=='\n') s++;
        s+=5;
        if (!strncmp("babel",s,5))
        {
            char *e;
            s+=5;
            if(!strncmp("Globally",s,8))
            {
                s+=8;
                duk_rp_globalbabel=1;
            }
            while(isspace(*s)) s++;
            if(*s==':')
            {
                s++;
                while(isspace(*s)) s++;
                if(*s!='{')
                    invalidformat;
                e=s;
                /* must end with } before a " or \n */
                while(*e != '"' && *e != '\n') e++;
                if(*e!='"')
                    invalidformat;

                e--;
                while(isspace(*e)) e--;

                if(*e!='}')
                    invalidformat;

                e++;

                {
                    char opt[1+e-s];

                    strncpy(opt,s,e-s);
                    opt[e-s]='\0';
                    //file_src=(char *)duk_rp_babelize(ctx, argv[0], file_src, opt, entry_file_stat.st_mtime);
                    ret=strdup(opt);
                }
            }
            else if (*s=='"')
            {
                //file_src=(char *)duk_rp_babelize(ctx, argv[0], file_src, NULL, entry_file_stat.st_mtime);
                ret=strdup (BABEL_DEFAULT_OPTS);
            }
            /* Blank only the directive string literal (through its closing
               quote), not the rest of the line -- preserves line numbers and
               leaves any same-line code (e.g. eval one-liners) intact. */
            {
                char *bend = bline + 1;
                while (*bend && *bend != '"' && *bend != '\n') bend++;
                if (*bend == '"')
                    while (bline <= bend) *bline++ = ' ';
                else /* malformed (no closing quote on line): old line-blank */
                    while (*bline && *bline != '\n') *bline++ = ' ';
            }
            return(ret);
        }
        return NULL;
    }
    return NULL;
}

char *main_babel_opt=NULL;


/* babelized source is left on top of stack*/
const char *duk_rp_babelize(duk_context *ctx, char *fn, char *src, time_t src_mtime, int setting, char *opt)
{
    char *s, *babelcode=NULL;
    struct stat babstat;
    char babelsrc[PATH_MAX];
    FILE *f;
    size_t read;
    duk_size_t bsz=0;
    int is_zip_src = 0;

    babelsrc[0]='\0';

    /* noTranspile marker: this source is already processed output (e.g. a
       renamed `.babel.js` / `.transpiled.js`).  Don't babelize it again. */
    if (has_notranspile_marker(src))
        return NULL;

    if(duk_rp_globalbabel)
    {
        char *isbabel = strstr(fn, "/babel.js");
        /* don't tickify actual babel.js source */

        if ( isbabel && isbabel == fn + strlen(fn) - 9 )
            return NULL;
        opt=main_babel_opt;

        char *use = checkuse(src, NULL);

        if(use && strcmp("transpiler", use) != 0)
        {
            /* IF we used --use-babel
               or if we are in a module, where the main script has
               "use babelGlobally" and the module has "use transpiler"
               THEN don't babelize the source.                           */
            free(use);
            return NULL;
        }

        if(use)
            free(use);
    }
    else if(!opt)
    {
        // if not global, we are overwriting main_babel_opt below
        if(main_babel_opt)
        {
            free(main_babel_opt);
            main_babel_opt=NULL;
        }
        opt=checkbabel(src);
        if(!opt) return NULL;
    }

    main_babel_opt=opt;

    char *err = load_polyfill(ctx, setting);
    if(err) /* for babel_setting_eval */
        return err;

    if(strcmp("stdin",fn) != 0  && strcmp("eval_code",fn) != 0
       && strcmp("command_line_script",fn) != 0 && strcmp("built_in_server",fn) != 0)
    {
        /* Detect zip-origin sources.  Two shapes reach us:
             - require() path:        fn = ":zip:/<entry>"
             - bundle entry script:   fn = "<entry>" (bare; RP_script form)
           Normalize the bare form so the cache file lookup hits
           ":zip:/<entry>.babel.<ext>" -- rp_stat / rp_fopen will then find
           a pre-built cache that was bundled alongside the source. */
        char zfn[PATH_MAX];
        const char *cache_base = fn;
        if (strncmp(fn, ":zip:/", 6) == 0)
        {
            is_zip_src = 1;
        }
        else if (rp_has_zip_payload && rp_zip_init() == 0
                 && rp_zip_lookup(fn) != NULL)
        {
            is_zip_src = 1;
            snprintf(zfn, sizeof(zfn), ":zip:/%s", fn);
            cache_base = zfn;
        }

        /* file.js => file.babel.js */
        /* skip the first char in case of "./file" */
        s=strrchr(cache_base+1,'.');
        if(s)
        {
            size_t l=s-cache_base;
            strncpy(babelsrc,cache_base,l);
            babelsrc[l]='\0';
            strcat(babelsrc,".babel");
            strcat(babelsrc,s);
        }
        else
        {
            strcpy (babelsrc, cache_base);
            strcat (babelsrc, ".babel.js");
        }

        /* does the file.babel.js exist?  rp_stat / rp_fopen handle both
           ":zip:/..." (read from zip) and disk paths transparently. */
        if (rp_stat(babelsrc, &babstat) != -1)
        {
            /* is it newer than the file.js */
            if(babstat.st_mtime >= src_mtime)
            {
                /* load the cached file.babel.js */
                REMALLOC(babelcode,babstat.st_size);

                f=rp_fopen(babelsrc,"r");
                if(f==NULL)
                {
                    fprintf(stderr,"error fopen(): error opening file '%s': %s\n",babelsrc,strerror(errno));
                }
                else
                {
                    read=fread(babelcode, 1, babstat.st_size, f);

                    if(read != babstat.st_size)
                    {
                        fprintf(stderr,"error fread(): error reading file '%s'\n", babelsrc);
                    }
                    if(setting)
                    {
                        int k=0;
                        while(k<13)
                            babelcode[k++]=' ';
                    }
                    duk_push_lstring(ctx, babelcode, (duk_size_t)babstat.st_size);
                    free(babelcode);
                    babelcode=(char *)duk_get_string(ctx,-1);
                    rp_fclose(f);
                    goto end;
                }
            }
        }
    }
    /* file.babel.js does not exist */
    /* load babel.min.js as a module and convert file.js */
    duk_push_sprintf(ctx, "function(input){var b=require('@babel');return b.transform(input, %s ).code;}", opt);
    duk_push_string(ctx,fn);
    if (duk_pcompile(ctx, DUK_COMPILE_FUNCTION) == DUK_EXEC_ERROR)
    {
        const char *errmsg = rp_push_error(ctx, -1, NULL, rp_print_error_lines);
        if(setting==babel_setting_eval)
            return strdup(errmsg);
        fprintf(stderr, "%s\n", errmsg);
        duk_rp_exit(ctx, 1);
    }
    duk_push_string(ctx,src);

    if (duk_pcall(ctx, 1) == DUK_EXEC_ERROR)
    {
        const char *errmsg = rp_push_error(ctx, -1, NULL, rp_print_error_lines);
        if(setting==babel_setting_eval)
            return strdup(errmsg);
        fprintf(stderr, "%s\n", errmsg);
        duk_rp_exit(ctx, 1);
    }
    babelcode=(char *)duk_get_lstring(ctx,-1,&bsz);
    /* Skip cache write for zip-origin sources: the bundle author is
       expected to ship the .babel.js alongside the source if they want a
       build-time cache.  Writing here would either fail on a read-only
       filesystem or pollute the user's cwd with a file the read path
       above can never re-find. */
    if(strcmp("stdin",fn) != 0  && strcmp("eval_code",fn) != 0
       && strcmp("command_line_script",fn) != 0 && strcmp("built_in_server",fn) != 0
       && !is_zip_src)
    {
        f=fopen(babelsrc,"w");
        if(f==NULL)
        {
            fprintf(stderr,"error fopen(): error opening file '%s'\n",babelsrc);
        }
        else
        {
            /* Prefix the cache with the noTranspile marker so a renamed
               `.babel.js` isn't re-processed.  The eval-only 13-byte skip
               (`"use strict";`) doesn't apply on this module/main path, so
               prefixing here is safe; the marker is a no-op directive. */
            size_t wrote, mlen = strlen(RP_NOTRANSPILE_MARKER);
            wrote  = fwrite(RP_NOTRANSPILE_MARKER, 1, mlen, f);
            wrote += fwrite(babelcode, 1, (size_t)bsz, f);
            if(wrote!=(size_t)bsz + mlen)
            {
                fprintf(stderr,"error fwrite(): error writing file '%s'\n",babelsrc);
                if(wrote>0 && unlink(babelsrc))
                {
                    fprintf(stderr,"error unlink(): error removing '%s'\nNot continuing\n",babelsrc);
                    exit(1);
                }
            }
            fclose(f);
        }
    }

    if(setting)
    {
        duk_push_string(ctx, babelcode+13);
        duk_replace(ctx, -2);
    }

    if(setting==babel_setting_eval)
        return NULL;

    end:
    //free(opt);

    return (const char*) (strlen(babelsrc)) ? strdup(babelsrc): strdup(fn);
}

struct slisthead tohead={0};

/* Pretty sure there should be unfreed timeout structs only if
   there is an explicit process.exit() before the timeout expires */

static void free_tos (void *arg)
{
    EVARGS *e;
    SLISTLOCK;  //probably not needed
    while (!SLIST_EMPTY(&tohead))
    {
        e = SLIST_FIRST(&tohead);
        SLIST_REMOVE_HEAD(&tohead, entries);
        if(RPTHR_TEST(get_current_thread(), RPTHR_FLAG_BASE))
        {
            event_del(e->e);
            event_free(e->e);
        }
        free(e);
    }
    SLISTUNLOCK;
}

void timespec_add_ms(struct timespec *ts, duk_double_t add)
{
    time_t secs = (time_t) add / 1000;

    add -= (double) (secs*1000.0);
    add *= 1000000;

    ts->tv_sec += secs;

    ts->tv_nsec += (long)add;

    if(ts->tv_nsec > 1000000000)
        ts->tv_sec++;
    else if (ts->tv_nsec < 0)
        ts->tv_sec--;
    else
        return;

    ts->tv_nsec = ts->tv_nsec % 1000000000;
}

duk_double_t timespec_diff_ms(struct timespec *ts1, struct timespec *ts2)
{
    double ret;

    ret = 1000.0 * ( (double)ts1->tv_sec - (double)ts2->tv_sec );

    ret += ( (double)ts1->tv_nsec - (double)ts2->tv_nsec ) / 1000000.0;

    return ret;
}


static void rp_el_doevent(evutil_socket_t fd, short events, void* arg)
{
    EVARGS *evargs = (EVARGS *) arg;
    duk_context *ctx= evargs->ctx;
    double key= evargs->key;
    duk_idx_t nargs = 0, func_idx;
    int cbret=1, do_js_cb=0;
    const char *fname = "setTimeout/setInterval";

#ifdef _WIN32
    /* a repeating timer shorter than 50 ms still needs the
       1 ms tick; any other timer running is the time to drop it */
    if (evargs->repeat)
        rpc_timer_need((double)evargs->timeout.tv_sec + (double)evargs->timeout.tv_usec / 1000000.0);
    rpc_timer_check();
#endif

    /* Mark as dispatching: clearTimeout called from within the C or JS
       callback will set clear_pending instead of freeing.  We perform
       the deferred cleanup at to_doevent_end. */
    evargs->dispatching = 1;

    duk_set_top(ctx, 0);

    duk_push_global_stash(ctx);
    // ev_callback_object is at idx=1
    if( !duk_get_prop_string(ctx,-1, "ev_callback_object") )
    {
        RP_THROW(ctx, "internal error in rp_el_doevent()");
    }


    // do C timeout callback immediately before the JS callback
    // this is for a generic callback, not used for setTimeout/setInterval
    if(evargs->cb)
        cbret=(evargs->cb)(evargs->cbarg, 0);

    if(!cbret) //if return 0, skip js callback and second c callback
        goto to_doevent_end;


    // the JS callback function
    duk_push_number(ctx, evargs->key);
    duk_get_prop(ctx, -2);

    if(duk_is_function(ctx, -1))
    {
        func_idx = duk_get_top_index(ctx);
        do_js_cb=1;
        // get array and extract parameters.
        // ugly hack from duk_rp_set_to below
        duk_push_number(ctx, evargs->key+0.2);
        if(duk_get_prop(ctx, -3))
        {
            //this should always be an array.
            duk_idx_t i = 0, arr_idx = duk_get_top_index(ctx);
            nargs = (duk_idx_t) duk_get_length(ctx,-1);
            for(; i<nargs; i++)
                duk_get_prop_index(ctx, arr_idx, i);

            duk_remove(ctx, arr_idx); //array
        }
        else
            duk_pop(ctx); //undefined
    }
    // if we don't have a function, skip call
    if(!do_js_cb)
        goto to_post_callback;

    if(cbret == 1) //normal, no 'this' not bound to callback
    {
        if(duk_pcall(ctx, nargs) != 0)
        {
            const char *errmsg;

            // the function name
            duk_push_number(ctx, evargs->key +0.3);
            duk_get_prop(ctx, 1);
            fname=duk_get_string_default(ctx, -1, fname);
            duk_pop(ctx);

            fprintf(stderr, "Error in %s callback:\n  ", fname);

            errmsg = rp_push_error(ctx, -1, NULL, rp_print_error_lines);
            fprintf(stderr, "%s\n", errmsg);

            duk_pop(ctx);
        }
    }
    else
    {
        // if cbret == 2, this binding must be left on top of stack from c callback above
        duk_insert(ctx, func_idx+1); //insert 'this' after function

        if(duk_pcall_method(ctx, nargs) != 0)
        {
            const char *errmsg;

            // the function name
            duk_push_number(ctx, evargs->key +0.3);
            duk_get_prop(ctx, 1);
            fname=duk_get_string_default(ctx, -1, fname);
            duk_pop(ctx);

            fprintf(stderr, "Error in %s callback:\n  ", fname);

            errmsg = rp_push_error(ctx, -1, NULL, rp_print_error_lines);
            fprintf(stderr, "%s\n", errmsg);

            duk_pop(ctx);
        }
    }
    //discard return
    duk_pop(ctx);

    /* Defensive: handle the pathological case where user JS directly
       deleted ev_callback_object[key] (not via clearTimeout — that path
       now defers via dispatching/clear_pending and leaves the prop in
       place).  We can't safely access evargs in the cleanup tail (it
       may be in an inconsistent state), so bail.  Reset the dispatch
       flag first so a future libevent fire on this slot starts clean. */
    duk_push_number(ctx, key);
    if(!duk_has_prop(ctx, 1) )
    {
        evargs->dispatching = 0;
        duk_set_top(ctx, 0);
        return;
    }

    to_post_callback:

    // do post callback
    if(evargs->cb)
        evargs->repeat=(evargs->cb)(evargs->cbarg, 1); // if returns 1, we repeat


    to_doevent_end:
    /* Clear the dispatch guard.  If clearTimeout was called from any
       callback (C or JS) during this dispatch, it set clear_pending
       and skipped its own free path; do the deferred cleanup here so
       there is no leak.  Same shape as the one-shot (repeat==0) path:
       SLIST_REMOVE, event_del/event_free, del all three JS bookkeeping
       props, free(evargs). */
    evargs->dispatching = 0;
    if(evargs->clear_pending)
    {
        SLISTLOCK;
        SLIST_REMOVE(&tohead, evargs, ev_args, entries);
        SLISTUNLOCK;
        event_del(evargs->e);
        event_free(evargs->e);
        duk_push_number(ctx, key);
        duk_del_prop(ctx, 1);
        duk_push_number(ctx, key+0.2);
        duk_del_prop(ctx, 1);
        duk_push_number(ctx, key+0.3);
        duk_del_prop(ctx, 1);
        free(evargs);
        duk_set_top(ctx, 0);
        return;
    }
    //setTimeout
    if(evargs->repeat==0)
    {
        SLISTLOCK;
        SLIST_REMOVE(&tohead, evargs, ev_args, entries);
        SLISTUNLOCK;
        event_del(evargs->e);
        event_free(evargs->e);
        duk_push_number(ctx, key);
        duk_del_prop(ctx, 1);
        duk_push_number(ctx, key+0.2);
        duk_del_prop(ctx, 1);
        duk_push_number(ctx, key+0.3);
        duk_del_prop(ctx, 1);
        free(evargs);
    }
    //setInterval, but event has expired.
    else if (evargs->repeat==1 && ( !event_pending(evargs->e, 0, NULL) )) // the event expired
    {
        //setInterval callback may have taken longer than the given interval.
        event_del(evargs->e);
        event_add(evargs->e, &evargs->timeout);
    }
    //setMetronome
    else if(evargs->repeat==2)
    {
        duk_double_t delay=0.0;
        struct timespec now;
        duk_double_t timediff_ms = 0.0;
        struct timeval newto;

        delay = ( (duk_double_t)evargs->timeout.tv_sec * 1000.0) +
                ( (duk_double_t)evargs->timeout.tv_usec/ 1000);

        clock_gettime(CLOCK_MONOTONIC, &now);

        //add next time to our clock.  That is the time we were aiming for.
        timespec_add_ms(&evargs->start_time, delay);

        //get the actual amount of time
        timediff_ms = delay + timespec_diff_ms(&now, &evargs->start_time);

        /* we may need to skip "frames", but will attempt to keep the timing */
        while( timediff_ms > delay)
        {
            timespec_add_ms(&evargs->start_time, delay);
            timediff_ms -= delay;
        }

        if(timediff_ms<0.0) timediff_ms=0.0;
        delay = (delay - timediff_ms)/1000.0;
        newto.tv_sec=(time_t) delay;
        newto.tv_usec=(suseconds_t)1000000.0 * (delay - (double)newto.tv_sec);
        event_del(evargs->e);
        event_add(evargs->e, &newto);
    }

    duk_set_top(ctx, 0);
}


/* It is not terribly important that this is thread safe (I hope).
   If we are threading, it just needs to be unique on each thread (until it loops).
   The id will be used on separate duk stacks for each thread */
volatile uint32_t ev_id=0;

/* this will insert a javascript callback into the event loop for settimeout et al
    ctx              -   thread's duk_context
    repeat           -   0:setTimeout, 1:setInterval, 2:setMetronome
    func_name        -   a javascript function name for error messages (i.e. "setTimeout")
    timeout_callback -   A c callback, int cb(void *arg, int after)
                           called twice, once with after=0, right before the javascript callback function is called,
                           and once with after=1, right after javascript callback function is called.
                         Return value from func with after=0 should be
                                0 for skip js callback and second c callback,
                                1 for ok
                                    OR
                                2 - cbfunc pushed 'this' onto stack for JS callback.
                         Return value from func with after=1 is used to set a new 'repeat' value (0, 1 or 2).
    arg              -   void pointer for above callback.
    func_idx         -   where to find the js callback.  If DUK_INVALID_INDEX, js callback will be skipped
    arg_start_idx    -   where to start looking for arguments in duktape stack to be eventually passed to js callback
                     -   DUK_INVALID_INDEX means don't look for arguments
    to               -   timeout value in seconds

*/
duk_ret_t duk_rp_insert_timeout(duk_context *ctx, int repeat, const char *fname, timeout_callback *cb, void *arg,
        duk_idx_t func_idx, duk_idx_t arg_start_idx, double to)
{
    EVARGS *evargs=NULL;
    duk_idx_t top=duk_get_top(ctx);
    RPTHR *thr=NULL;

    if(func_idx != DUK_INVALID_INDEX)
    {
        func_idx = duk_normalize_index(ctx, func_idx);
        REQUIRE_FUNCTION(ctx, func_idx, "%s(): Callback must be a function", fname ? fname : "setTimeout/setInterval");
    }

    if(arg_start_idx != DUK_INVALID_INDEX)
    {
        arg_start_idx = duk_normalize_index(ctx, arg_start_idx);
    }

    thr=get_current_thread();

    if(!thr->base)
        RP_THROW(ctx, "event base not found.");

    /* set up struct to be passed to callback */
    REMALLOC(evargs,sizeof(EVARGS));
    memset(evargs, 0, sizeof(EVARGS));
    evargs->key = (double)ev_id++;
    evargs->ctx=ctx;
    evargs->repeat=repeat;
    evargs->cb=cb;
    evargs->cbarg=arg;
    clock_gettime(CLOCK_MONOTONIC, &evargs->start_time);

    SLISTLOCK;
    SLIST_INSERT_HEAD(&tohead, evargs, entries);
    SLISTUNLOCK;

    /* get the timeout */
    evargs->timeout.tv_sec=(time_t)to;
    evargs->timeout.tv_usec=(suseconds_t)1000000.0 * (to - (double)evargs->timeout.tv_sec);

    /* get object of callback functions from global stash */
    duk_push_global_stash(ctx);
    if( !duk_get_prop_string(ctx,-1, "ev_callback_object") )
    {
        /* if in threads, we need to set this up on new duk_context stack */
        duk_pop(ctx);// remove undefined
        duk_push_object(ctx);//new object
        duk_dup(ctx, -1); //make a reference copy
        duk_put_prop_string(ctx, -3, "ev_callback_object"); // put one reference in stash, leave other reference on top
    }
    duk_push_number(ctx, evargs->key); //array-like access with number as key

    if(func_idx != DUK_INVALID_INDEX)
        duk_dup(ctx,func_idx); //the JS callback function
    else
        duk_push_null(ctx);

    duk_put_prop(ctx, -3);

    // parameters to function
    if( func_idx != DUK_INVALID_INDEX && arg_start_idx != DUK_INVALID_INDEX && top > arg_start_idx )
    {
        duk_uarridx_t aidx=0, i;
        duk_push_number(ctx, evargs->key + 0.2);
        duk_push_array(ctx);
        for (i=arg_start_idx; i<top; i++)
        {
            duk_dup(ctx,i);
            duk_put_prop_index(ctx, -2, aidx++);
        }
        duk_put_prop(ctx, -3);
    }

    //the function name
    duk_push_number(ctx, evargs->key + 0.3);
    duk_push_string(ctx, fname);
    duk_put_prop(ctx, -3);

    duk_pop_2(ctx); //ev_callback_object and global stash

    /* create a new event for js callback and specify the c callback to handle it*/
    evargs->e = event_new(thr->base, -1, EV_PERSIST, rp_el_doevent, evargs);

#ifdef _WIN32
    rpc_timer_need(to);    /* setTimeout(fn, 1) is 1 ms, not one 15.6 ms tick */
#endif
    /* add event; return object { hidden(eventargs): evargs_pointer, eventId: evargs->key} */
    event_add(evargs->e, &evargs->timeout);
    duk_push_object(ctx);
    duk_push_pointer(ctx,(void*)evargs);
    duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("eventargs") );
    duk_push_number(ctx,evargs->key);
    duk_put_prop_string(ctx, -2, "eventId");

    return 1;
}

inline duk_ret_t duk_rp_set_to(duk_context *ctx, int repeat, const char *fname, timeout_callback *cb, void *arg)
{
    return duk_rp_insert_timeout(ctx, repeat, fname, cb, arg, 0, 2,
        duk_get_number_default(ctx,1, 0) / 1000.0
    );
}

duk_ret_t duk_rp_set_timeout(duk_context *ctx)
{
    return duk_rp_set_to(ctx, 0, "setTimeout", NULL, NULL);
}

duk_ret_t duk_rp_set_interval(duk_context *ctx)
{
    return duk_rp_set_to(ctx, 1, "setInterval", NULL, NULL);
}

duk_ret_t duk_rp_set_metronome(duk_context *ctx)
{
    return duk_rp_set_to(ctx, 2, "setMetronome", NULL, NULL);
}

/* setImmediate(fn, ...args) -- node-style "defer to next tick".
 * Equivalent to setTimeout(fn, 0, ...args) except args start at index 1
 * (no delay slot).  Same handle shape as setTimeout so clearImmediate is
 * just clearTimeout. */
duk_ret_t duk_rp_set_immediate(duk_context *ctx)
{
    return duk_rp_insert_timeout(ctx, 0, "setImmediate", NULL, NULL,
                                  0,    /* func_idx */
                                  1,    /* arg_start_idx -- args start after fn */
                                  0.0   /* no delay */);
}

duk_ret_t duk_rp_clear_either(duk_context *ctx)
{
    EVARGS *evargs=NULL, *p;
    int found=0;

    /* Per HTML / WHATWG / Node: clearTimeout / clearInterval /
       clearImmediate silently no-op when the argument doesn't identify
       a live timer.  That covers undefined, null, numbers, plain
       objects, already-cleared handles — anything not a recognizable
       handle is ignored.  Idiomatic JS routinely calls
       `clearTimeout(this.t)` before assigning `this.t = setTimeout(...)`,
       where `this.t` may be undefined on the first call. */
    if(!duk_is_object(ctx,0))
        return 0;

    if( !duk_get_prop_string(ctx, 0, DUK_HIDDEN_SYMBOL("eventargs") ) )
        return 0;

    evargs=(EVARGS *)duk_get_pointer(ctx, 1);

    if(!evargs)
        return 0;


    SLISTLOCK;
    SLIST_FOREACH(p, &tohead, entries)
    {
        if(p == evargs)
        {
            found=1;
            break;
        }
    }
    SLISTUNLOCK;

    if(!found)
        return 0;

    /* If rp_el_doevent is currently dispatching this timer, defer the
       free.  Otherwise we'd UAF when control returns to rp_el_doevent's
       post-callback cleanup.  rp_el_doevent observes clear_pending at
       to_doevent_end and does the SLIST_REMOVE / event_del / event_free
       / JS-prop cleanup / free(evargs) itself.  We must NOT pull
       evargs out of `tohead` here: the deferred path is the one that
       will, and a double SLIST_REMOVE walks past the head and faults. */
    if(evargs->dispatching)
    {
        evargs->clear_pending = 1;
        return 0;
    }

    SLISTLOCK;
    SLIST_REMOVE(&tohead, evargs, ev_args, entries);
    SLISTUNLOCK;

    event_del(evargs->e);
    event_free(evargs->e);

    /* Delete all three companion properties on ev_callback_object —
       the function at `key`, the args array at `key+0.2`, and the
       name string at `key+0.3`.  The original impl only deleted the
       function prop, leaking the args and name forever on every
       cleared setInterval. */
    double key = evargs->key;
    free(evargs);

    duk_push_global_stash(ctx);
    if( !duk_get_prop_string(ctx, -1, "ev_callback_object") )
        RP_THROW(ctx, "internal error in rp_el_doevent()");

    duk_push_number(ctx, key);
    duk_del_prop(ctx, -2);
    duk_push_number(ctx, key + 0.2);
    duk_del_prop(ctx, -2);
    duk_push_number(ctx, key + 0.3);
    duk_del_prop(ctx, -2);

    return 0;
}

/* tickify (template literal parsing) section */
/* this has grown out of control and needs to be replaced by a proper parser */

#define adv ({in++;})

#define pushstate(state) do{\
    sstack_no++;\
    sstack[sstack_no] = state;\
}while(0)

#define popstate() sstack_no--

#define getstate() sstack[sstack_no]

#define copy(input) do{\
    if ( ! (getstate() == ST_BT || ( sstack_no>1 && sstack[sstack_no-1]==ST_BT) )){\
        if(out==outbeg+osz-1){\
            int pos = out - outbeg;\
            osz+=1024;\
            REMALLOC(outbeg, osz);\
            out = outbeg + pos;\
        }\
        *out=(input);\
        out++;\
    }\
}while(0)

#define stringcopy2(st) do{\
    char *s=(st);\
    while(*s) {\
        copy(*s);\
        s++;\
    }\
}while(0)


#define scopy(input) do{\
    if(!mute) {\
        if(out==outbeg+*osize-1){\
            int pos = out - outbeg;\
            *osize+=4096;\
            REMALLOC(outbeg, *osize);\
            out = outbeg + pos;\
        }\
        *out=(input);\
        out++;\
    }\
    if(input=='\n' && type < 2)(*lineno)++;\
}while(0)

#define stringcopy(st) do{\
    char *s=(st);\
    while(*s) {\
        scopy(*s);\
        s++;\
    }\
}while(0)


/* words after which a ` or / starts a value (template, regex), not a tag call or division */
static const char *tk_keywords[] = {
    "return", "yield", "break", "continue", "case", "else", "typeof", "delete", "new",
    "var", "let", "const", "void", "throw", "in", "of", "instanceof", "do", "await", NULL
};

#define tk_idchar(x) ( ((unsigned char)(x)) >= 0x80 || (x) == '$' || (x) == '_' || isalnum((unsigned char)(x)) )

/* whole-word match of s[0..len) against tk_keywords; lim is the start of the buffer */
static int tk_is_keyword(const char *lim, const char *s, size_t len)
{
    const char **k;

    if (s > lim && tk_idchar(*(s-1)))
        return 0;
    for (k = tk_keywords; *k; k++)
        if (strlen(*k) == len && !strncmp(s, *k, len))
            return 1;
    return 0;
}

/* What precedes p (back to lim, skipping spaces): 1 if a value ends there
   (identifier, number, ')', ']', quote), else 0 (operator, keyword, nothing). */
static int tk_prev_is_value(const char *lim, const char *p)
{
    const char *s = p - 1, *e;

    while (s >= lim && isspace((unsigned char)*s))
        s--;
    if (s < lim)
        return 0;
    if (*s == ')' || *s == ']' || *s == '"' || *s == '\'' || *s == '`')
        return 1;
    if (!tk_idchar(*s))
        return 0;
    e = s;
    while (s >= lim && tk_idchar(*s))
        s--;
    s++;
    return !tk_is_keyword(lim, s, e - s + 1);
}

static int proc_triple(char **inp, char **ob, char **o, size_t *osize, int *lineno)
{
    char *in = *inp;
    char *out=*o;
    char *outbeg = *ob;
    int ret=1, mute=0, type=0, nlines=0;

    scopy('"');

    while(1) // everything is fair game until next ```
    {
        switch(*in)
        {
            case '`':
                if(*(in+1) == '`' && *(in+2) == '`')
                {
                    in+=3;
                    scopy('"');
                    while(nlines)
                    {
                        scopy('\n');
                        nlines--;
                    }
                    goto end_db;
                }
                scopy(*in);
                if(*(in+1) == '`')
                {
                    scopy('`');
                    adv;
                }
                break;

            case '"':
            case '\\':
                scopy('\\');
                scopy(*in);
                break;

            case '\r':
                break; /* skip CR; LF will handle line ending */

            case '\n':
                (*lineno)++;
                nlines++;
                scopy ('\\');
                scopy ('n');
                break;

            case '\0':
                ret=0;
                goto end_db;

            default:
                /* U+2028/U+2029 end a string literal in ES5: escape them */
                if((unsigned char)*in == 0xE2 && (unsigned char)*(in+1) == 0x80 &&
                   ((unsigned char)*(in+2) == 0xA8 || (unsigned char)*(in+2) == 0xA9))
                {
                    stringcopy((unsigned char)*(in+2) == 0xA8 ? "\\u2028" : "\\u2029");
                    in+=2;
                }
                else
                    scopy(*in);
                break;
        }
        adv;
    }
    end_db:

    *inp = in;
    *ob=outbeg;
    *o=out;

    return ret;
}

/*
    type==0 - template literal
    type==1 - tag function first pass
    type==2 - tag function second pass
    type==3 - String.raw
*/

static int proc_backtick(char *bt_start, char *end, char **ob, char **o, size_t *osize, int *lineno, int type)
{
    char *out=*o;
    char *in=bt_start;
    char *outbeg = *ob;
    int lastwasbs=0, mute = 0;

    if(type==2)
        mute=1;
    scopy('(');
    /* tag function */
    if(type ==1)
        scopy('[');
    stringcopy("\"\"+\"");
    adv;
    while(in < end)
    {
        switch(*in)
        {
            case '\\':
                scopy('\\');
                if(type==3)
                {
                    scopy('\\');
                }
                lastwasbs = !lastwasbs;
                break;
            case '$':
                if(
                    *(in+1)=='{'  &&   // we have '${'
                    !lastwasbs
                  )
                {
                    char *s, c, *startquote=NULL, *endquote=NULL;
                    in++;
                    if(*in == '\n') (*lineno)++;
                    in++;
                    if(*in == '\n') (*lineno)++;
                    if (type == 1)
                    {
                        stringcopy("\",\"");
                        mute=1;
                    }
                    else
                        mute=0;
                    s=in;
                    while (isspace(*s)) { if (*s=='\n')(*lineno)++; s++;}
                    /* a quoted string followed by ':' */
                    if(s<end && (*s =='\'' || *s == '"') )
                    {
                        startquote=s+1;
                        c=*s;
                        s++;
                        while (  s<end && (*s != c || ( *(s-1)=='\\' && *(s-2)!='\\')  ) )
                        {
                            s++;
                        }
                        if(*s == c)
                        {
                            endquote=s;
                            s++;
                            while (isspace(*s)) { if (*s=='\n')(*lineno)++; s++;}
                            if(*s == ':')
                            {
                                char *p;
                                int inbs=0;
                                if(type == 2)
                                    scopy(',');
                                else
                                    stringcopy("\"+");
                                stringcopy("rampart.utils.sprintf('");
                                p=startquote;
                                while(p<endquote)
                                {
                                    inbs=0;
                                    switch(*p)
                                    {
                                        case '\\':
                                            inbs= !inbs;
                                            p++;
                                            if(*p=='\\')
                                            {
                                                inbs=0;
                                                scopy('\\');
                                                scopy('\\');
                                                break;
                                            }
                                            else if(*p!='\'')
                                            {
                                                scopy('\\');
                                                scopy(*p);
                                                break;
                                            }
                                            /*skip the ' case for fallthrough */
                                        case '\'':
                                            /* possible fall through from above
                                               If in a double quote from input, we need to escape the
                                               single quote, because the output will be single
                                               quoted */
                                            if(*p=='\'' && (inbs || c == '"') )
                                            {
                                                inbs=0;
                                                scopy('\\');
                                            }
                                            scopy(*p);
                                            break;
                                        case '"':
                                            scopy('"');
                                            break;
                                        case '\n':
                                            (*lineno)++;
                                            stringcopy("\\n");
                                            break;
                                        case '\r':
                                            scopy('\\');
                                            scopy('r');
                                            break;
                                        case '\t':
                                            scopy('\\');
                                            scopy('t');
                                            break;
                                        default:
                                            scopy(*p);
                                    }
                                    p++;
                                }
                                stringcopy("',");
                                in = s+1;
                            }
                            else
                                stringcopy("\"+(");
                        }
                        else
                            stringcopy("\"+(");
                    }
                    /* starts with % and unquoted */
                    else if (*s == '%')
                    {
                        if(type == 2)
                            scopy(',');
                        else
                            stringcopy("\"+");
                        stringcopy("rampart.utils.sprintf('");
                        while (in < end && !(*in == ':' && *(in-1)!='\\') )
                        {
                            switch(*in)
                            {
                                case '\n':
                                    stringcopy("\\n");
                                    (*lineno)++;
                                    break;
                                case '\'':
                                    scopy('\\');
                                    scopy('\'');
                                    break;
                                case '\r':
                                    scopy('\\');
                                    scopy('r');
                                    break;
                                case '\t':
                                    scopy('\\');
                                    scopy('t');
                                    break;
                                default:
                                    scopy(*in);
                            }
                            adv;
                        }
                        if(*in != ':')
                        {
                            *ob=outbeg;
                            *o=out;
                            return 0;
                        }
                        adv;
                        stringcopy("',");
                    }
                    /* end special sprintf formatting */
                    else if(type == 2)
                        stringcopy(",(");
                    else if(type == 1)
                        stringcopy("\",(");
                    else
                    {
                        if(*(out-1) == '"' && *(out-2) != '\\')
                            *(out-1) = '('; //skip empty quotes: "",( => (
                        else
                            stringcopy("\"+(");
                    }
                    /* FIXME: properly this should go back to tickify somehow */
                    /* track nested {} (object literals, function bodies) and skip
                       strings, comments and regex literals, so only the matching
                       '}' ends the ${} */
                    int depth=0;
                    char *estart=in;
                    while (in < end && (*in != '}' || depth > 0))
                    {
                        if(*in == '/' && in+1 < end && *(in+1) == '/')
                        {
                            while(in < end && *in != '\n')
                            {
                                scopy(*in);
                                adv;
                            }
                        }
                        else if(*in == '/' && in+1 < end && *(in+1) == '*')
                        {
                            scopy(*in);
                            adv;
                            scopy(*in);
                            adv;
                            while(in < end && !(*in == '*' && in+1 < end && *(in+1) == '/'))
                            {
                                scopy(*in);
                                adv;
                            }
                            if(in < end)
                            {
                                scopy('*');
                                scopy('/');
                                in+=2;
                            }
                        }
                        else if(*in == '/' && !tk_prev_is_value(estart, in))
                        {
                            /* regex literal: '/' inside [...] or escaped does not end it */
                            int incls=0;
                            scopy(*in);
                            adv;
                            while(in < end && *in != '\n')
                            {
                                if(*in == '\\' && in+1 < end)
                                {
                                    scopy(*in);
                                    adv;
                                }
                                else if(*in == '[')
                                    incls=1;
                                else if(*in == ']')
                                    incls=0;
                                else if(*in == '/' && !incls)
                                {
                                    scopy(*in);
                                    adv;
                                    break;
                                }
                                scopy(*in);
                                adv;
                            }
                        }
                        else if(*in == '\'' || *in == '"')
                        {
                            char q=*in;
                            scopy(*in);
                            adv;
                            while(in < end && *in != q && *in != '\n')
                            {
                                if(*in == '\\' && in+1 < end)
                                {
                                    scopy(*in);
                                    adv;
                                }
                                scopy(*in);
                                adv;
                            }
                            if(in < end && *in == q)
                            {
                                scopy(*in);
                                adv;
                            }
                        }
                        else if(*in == '`' && *(in-1)!='\\' )
                        {
                            /* nested templates write output directly; when this
                               expression is muted (tag first pass), discard it */
                            size_t keep = out - outbeg;
                            int keepline = *lineno;   /* tag second pass: lines already counted */
                            if(*(in+1)=='`' && *(in+2)=='`') //triple backick = no escapes
                            {
                                in+=3;
                                if(!proc_triple(&in, &outbeg, &out, osize, lineno))
                                {
                                    *ob=outbeg;
                                    *o=out;
                                    return 0;
                                }
                            }
                            else
                            {
                                /* ident`...` or f()`...` is a tagged template */
                                int r=proc_backtick(in, end, &outbeg, &out, osize, lineno,
                                                    tk_prev_is_value(estart, in) ? 1 : 0);
                                if(!r)
                                {
                                    *ob=outbeg;
                                    *o=out;
                                    return 0;
                                }
                                in+=r;
                            }
                            if(mute)
                                out = outbeg + keep;
                            if(type == 2)
                                *lineno = keepline;
                        }
                        else
                        {
                            if(*in == '{')
                                depth++;
                            else if(*in == '}')
                                depth--;
                            scopy(*in);   /* scopy counts newlines */
                            adv;
                        }
                    }
                    if(*in != '}')
                    {
                        *ob=outbeg;
                        *o=out;
                        return 0;
                    }
                    if(type==2)
                    {
                        scopy(')');
                        mute=1;
                    }
                    else
                    {
                        stringcopy(")+\"");
                        mute=0;
                    }
                }
                else
                    scopy(*in);
                lastwasbs=0;
                break;
            case '\n':
                /* backslash-newline is a line continuation: drop both (String.raw keeps them) */
                if(lastwasbs && type != 3)
                {
                    if(!mute)
                        out--;
                    stringcopy("\"+\n\"");
                }
                else
                    stringcopy("\\n\"+\n\"");
                lastwasbs=0;
                break;
            case '\r':
                /* a raw CR or CRLF in a template is a LF (ES2015 11.8.6.1) */
                if(in+1 < end && *(in+1) == '\n')
                    break;
                stringcopy("\\n");
                lastwasbs=0;
                break;
            case '\t':
                scopy('\\');
                scopy('t');
                lastwasbs=0;
                break;
            case '`':
                if(lastwasbs)
                {
                    if(type!=3 && !mute)  /* muted: the '\\' was never written */
                        out--;
                    scopy('`');
                    lastwasbs=0;
                }
                else if(*(in+1)=='`' && *(in+2)=='`') //triple backick = no escapes
                {
                    in+=3;
                    if(!proc_triple(&in, &outbeg, &out, osize, lineno))
                    {
                        *ob=outbeg;
                        *o=out;
                        return 0;
                    }
                }
                else
                {
                    /* remove the '+ ""', BUT not if it is escaped.  Not for tags:
                       a template ending in ${} still has a final "" in its strings */
                    if( type != 1 && *(out-1) == '"' && *(out-2) != '\\')
                    {
                        /*
                        if (outbeg < out - 3 && *(out-2) == '\\' && *(out-3) == '"')
                            scopy('"');
                        else
                        { */
                            int nls=0;
                            //back up
                            out-=2;
                            while(isspace(*out))
                            {
                                if(*out == '\n') nls++;
                                out--;
                            }
                            //cur char is '+' or ',' and will be overwritten
                            while(nls--)
                                scopy('\n');
                        //}
                    }
                    else
                        scopy('"');
                    if(type == 1)
                    {
                        int r;
                        mute=0;
                        scopy(']');
                        /* second pass, get ${} and comma separate */
                        r=proc_backtick(bt_start, end, &outbeg, &out, osize, lineno, 2);
                        if(!r)
                        {
                            *ob=outbeg;
                            *o=out;
                            return 0;
                        }
                    }
                    scopy(')');
                    adv;
                    *ob=outbeg;
                    *o=out;
                    return (int) (in - bt_start);
                }
                break;
            case '"':
                if(!lastwasbs)
                    scopy('\\');
                scopy('"');
                lastwasbs=0;
                break;
            default:
                lastwasbs=0;
                /* U+2028/U+2029 end a string literal in ES5: escape them */
                if((unsigned char)*in == 0xE2 && in+2 < end && (unsigned char)*(in+1) == 0x80 &&
                   ((unsigned char)*(in+2) == 0xA8 || (unsigned char)*(in+2) == 0xA9))
                {
                    stringcopy((unsigned char)*(in+2) == 0xA8 ? "\\u2028" : "\\u2029");
                    in+=2;
                }
                else
                    scopy(*in);
        }
        adv;
    }

    *ob=outbeg;
    *o=out;
    return 0;
}

char * tickify(char *src, size_t sz, int *err, int *ln)
{
    size_t osz=sz+1024;
    char *out = NULL, *outbeg;
    char *in=src, *end=src+sz;
    int line=1, qline=0;
    int sstack_no=0;
    int sstack[8];// only need 3?
    int startexp=1;  /* the start of the source is an expression position */
    int infuncp=0;

    *err=0;
    *ln=0;
    sstack[0]=ST_NONE;

    CALLOC(out, osz);
    outbeg=out;
    while(*in)
    {
/*
        if(getstate() == ST_TB)
        {
            qline=line;
            copy('"');
            while(*in) // everything is fair game until next ``
            {
                switch(*in)
                {
                    case '`':
                        if(*(in+1) == '`' && *(in+2) == '`')
                        {
                            in+=3;
                            popstate();
                            copy('"');
                            goto end_db;
                        }
                        copy (*in);
                        break;

                    case '"':
                    case '\\':
                        copy ('\\');
                        copy (*in);
                        break;

                    case '\n':
                        line++;
                        copy ('\\');
                        copy ('n');
                        break;

                    default:
                        copy(*in);
                        break;
                }
                adv;
            }
            end_db:
            if(!*in)
                break;
        }
*/
        switch (*in)
        {
            case '/' :
                if(getstate()==ST_NONE)
                {
                    /* skip over comments */
                    if( in+1<end && *(in+1) == '/')
                    {
                        while(*in && *in != '\n')
                        {
                            copy(*in);
                            adv;
                        }
                    }
                    else if ( in+1<end && *(in+1) == '*')
                    {
                        copy(*in);
                        adv;
                        copy(*in);
                        adv;
                        while(in<end)
                        {
                            if(*in=='\n')
                                line++;
                            copy(*in);
                            adv;
                            if(!*in)
                                break;
                            if(*in == '*' && in+1<end && *(in+1)=='/')
                            {
                                copy(*in);
                                adv;
                                copy(*in);
                                adv;
                                break;
                            }
                            if( in >= end )
                                break;
                        }
                    }
                    else if (startexp)
                    {
                        regex:
                        /* regular expression */
                        copy(*in);
                        adv;
                        while (in<end)
                        {
                            copy(*in);
                            if(*in == '/' && ( *(in-1) !='\\' || *(in-2) =='\\' ) )
                                break;
                            if(*in == '\n') /* did we mess up? */
                                break;
                            //if(*in == '\n' || *in == ';')
                            //    break;
                            //if( (*in == ')' && *(in-1) !='\\') )
                            //    break;
                            adv;
                        }
                        adv;
                    }
                    else
                    {
                        char *s=in, *e;

                        s--;
                        while(s>=src && isspace(*s))s--;
                        e=s;
                        while(s>=src && isalpha(*s))s--;
                        s++;
                        /* reserved words which don't require a (), {} or [] next
                           this prevents >>return /abc`def/;<< from being run through
                           proc_backtick above                                        */
                        if(e >= s && tk_is_keyword(src, s, e - s + 1))
                            goto regex;
                        /* division */
                        copy(*in);
                        adv;
                    }
                    break;
                }
                else
                {
                    if (getstate() == ST_BS)
                        popstate();
                    copy(*in);
                    adv;
                }
                break;
            case '\n':
                if (getstate() == ST_BS)
                    popstate();
                copy(*in);
                line++;
                adv;
                /* This succeeds for some (like return and `` on different lines), but not if
                   function name and tag template are in different lines
                   BTW: ASI..., STBY
                if (!startexp)
                    startexp=1;
                */
                break;
            case '\\':
                copy(*in);
                adv;
                if (getstate() == ST_BS)
                    popstate();
                else
                    pushstate(ST_BS);
                qline=line;
                break;
            case '"':
                if(getstate() == ST_NONE)
                {
                    qline=line;
                    pushstate(ST_DQ);
                }
                else if (getstate() == ST_DQ)
                    popstate();
                else if (getstate() == ST_BS)
                    popstate();

                copy(*in);
                adv;
                break;
            case '\'':
                if(getstate() == ST_NONE)
                {
                    qline=line;
                    pushstate(ST_SQ);
                }
                else if (getstate() == ST_SQ)
                    popstate();
                else if (getstate() == ST_BS)
                    popstate();

                copy(*in);
                adv;
                break;
            case '`':
                if (getstate() == ST_NONE)
                {
                    int r;
                    char *s=in;

                    qline=line;
                    if(*(s+1)=='`' && *(s+2)=='`') //triple backick = no escapes
                    {
                        in+=3;
                        if(!proc_triple(&in, &outbeg, &out, &osz, &line))
                        {
                            *err=ST_TB;
                            *ln=qline;
                            free(outbeg);
                            return NULL;
                        }
                        //pushstate(ST_TB);
                        //in+=3;
                        break;
                    }

                    char *e;
                    s--;
                    while(s>=src && isspace(*s))s--;
                    e=s;
                    while( s>=src && ( isalpha(*s) || *s == '.' ) )s--;
                    s++;
                    // reserved words which don't require a (), {} or [] next
                    // (throw `x`, return `x`, case `x`: ...) - a template, not a tag
                    if(e >= s && tk_is_keyword(src, s, e - s + 1))
                    {
                        r=proc_backtick(in, end, &outbeg, &out, &osz, &line, 0);
                    }
                    else if(e - s + 1 == 10 && !strncmp(s,"String.raw",10))
                    {
                        out--;
                        while( out>=outbeg && isspace(*out))out--;
                        while( out>=outbeg && ( isalpha(*out) || *out == '.' ) )out--;
                        out++;
                        //r=proc_sr(in, end, &outbeg, &out, &osz, &line);
                        r=proc_backtick(in, end, &outbeg, &out, &osz, &line, 3);
                        if(!r)
                        {
                            *err=ST_SR;
                            *ln=qline;
                            free(outbeg);
                            return NULL;
                        }
                    }
                    else
                        r=proc_backtick(in, end, &outbeg, &out, &osz, &line, !startexp);
                    if(!r)
                    {
                        *err=ST_BT;
                        *ln=qline;
                        free(outbeg);
                        return NULL;
                    }
                    in+=r;
                }
                else if (getstate() == ST_BS)
                {
                    popstate();
                    copy(*in);
                    adv;
                }
                else
                {
                    copy(*in);
                    adv;
                }
                break;
            default:
// this gets utf-8 2-4 lenght chars as well.  If not valid in a var or function name, that's fine.
// duktape will catch it anyway.  It is mostly about excluding invalid single byte utf-8
#define islegitchar(x) ( ((unsigned char)(x)) > 0x79 || (x) == '$' || (x) == '_' || isalnum((x)) )
                if (getstate() == ST_NONE)
                {
                    /*  looking for ...arg in "function(x, ...arg) {"
                        to rewrite as "function(x){var arg=Object.values(arguments).slice(x);"
                        where x is the number of preceding arguments.
                    */
                    if( infuncp )
                    {
                        if(*in == ',' || infuncp==1)
                        {
                            char *s = in;

                            if(*s==',')
                                s++;
                            infuncp++;
                            while (isspace(*s))
                                s++;
                            if( *s=='.' && *(s+1)=='.' && *(s+2)=='.' )
                            {
                                char *varname;
                                s+=3;
                                varname=s;
                                while (islegitchar(*s)) s++;

                                if( !isspace(*s) && *s!=')' )
                                {
                                    if(*s==',')
                                        *err=ST_PM;
                                    else
                                        *err=ST_PN;
                                    *ln=line;
                                    free(outbeg);
                                    return NULL;
                                }
                                while (isspace(*s))s++;
                                if(*s != ')')
                                {
                                    *err=ST_PM;
                                    *ln=line;
                                    free(outbeg);
                                    return NULL;
                                }
                                else
                                {
                                    /* check for '{', if not bail and let duktape report error */
                                    s++;
                                    while(isspace(*s))
                                    {
                                        s++;
                                    }
                                    if(*s=='{')
                                    {
                                        //good to go, write altered function
                                        //char *varname,
                                        char nbuf[16];
                                        if(*in==',')
                                            in++; // skip ','
                                        while(isspace(*in))
                                        {
                                            copy(*in);
                                            if(*in=='\n') line++;
                                            adv;
                                        }
                                        //varname=in+3; //advance past the "..."
                                        while( *in != ')')
                                        {
                                            /* only copy white space here */
                                            if(isspace(*in))
                                            {
                                                copy(*in);
                                                if(*in=='\n') line++;
                                            }
                                            adv;
                                        }
                                        copy(*in);// ')'
                                        adv;
                                        while( *in != '{')
                                        {
                                            copy(*in);
                                            if(*in=='\n') line++;
                                            adv;
                                        }
                                        copy(*in);// '{'
                                        adv;
                                        stringcopy2("var ");
                                        while(*varname!=')' && !isspace(*varname) )
                                        {
                                            copy(*varname);
                                            varname++;
                                        }
                                        stringcopy2("=Object.values(arguments).slice(");
                                        snprintf(nbuf,16,"%d",infuncp-2);
                                        stringcopy2(nbuf);
                                        stringcopy2(");");
                                    }
                                }
                                infuncp=0;
                            }
                        }
                        else if (*in ==')')
                            infuncp=0;
                    }
                    if (!startexp && *in == '(')
                    {
                        char *s = in -1;
                        while (s>src && isspace(*s))s--;
                        while (s>src && islegitchar(*s) )s--;
                        /* if not at the very beginning of file
                           or if at beginning and char is not legit.
                           example, if this is your entire file (excluding >>, <<):
                           >>(function ʱ(strings, ...keys) {console.log(strings);console.log(keys);})`arg1 = ${process.argv[0]} and arg2 = ${process.argv[1]}`<<
                        */
                        if(s!=src || !islegitchar(*s))
                            s++;
                        /* anonymous function */
                        if (!strncmp(s,"function",8))
                        {
                            infuncp=1;
                        }
                        else if(s>src)
                        {
                            s--;
                            if( isspace(*s) )
                            {
                                while (s>src && isspace(*s))s--;
                                while (s>src && islegitchar(*s) )s--;
                                if(s!=src || !islegitchar(*s)) //if not at the very beginning of file
                                    s++;
                                if (!strncmp(s,"function",8))
                                {
                                    infuncp=1;
                                }
                            }
                        }
                    }
                    /* end function(...var) processing */

                    /* for the "/regexp/" vs "var x = 2/3" cases, tag function and (...rest) processing,
                       we need to know where we are. This is a horrible hack, but it seems to work
                       Failings might be Automatic Semicolon Insertion at '\n'. See case '\n' above.
                    */
                    if (strchr("{([=;+-/*:,%^&|?", *in))
                        startexp=1;
                    else if (isalnum(*in) || *in =='}' || *in == ')' || *in == ']')
                        startexp=0;
                    /*
                    else if(
                        (*in == '&' && in+1<end && *(in+1)=='&')
                            ||
                        (*in == '|' && in+1<end && *(in+1)=='|')
                    )
                        startexp=1;
                    */
                }
                copy(*in);
                if (getstate() == ST_BS)
                    popstate();
                adv;
        }
    }
    char *db = getenv("RPDEBUG");

    if( db && !strcmp (db, "preparser") )
        fprintf(stderr, "%s",outbeg);
    *err=getstate();
    if(*err)
    {
        *ln=qline;
        free(outbeg);
        return NULL;
    }

    copy('\0');
    return outbeg;
}
/* end tickify */

void duk_rp_fatal(void *udata, const char *msg){
    fprintf(stderr, "*** FATAL ERROR: %s\n", (msg ? msg : "no message"));
    fflush(stderr);
    abort();
}

static void sigint_handler(int sig) {
    duk_rp_exit(main_ctx, 0);
}

static void evhandler(evutil_socket_t sig, short events, void *base)
{
    signal(SIGINT, sigint_handler);
    signal(SIGTERM, sigint_handler);
}

char **rampart_argv;
int   rampart_argc;
char argv0[PATH_MAX];
char rampart_exec[PATH_MAX];
#ifdef _WIN32
/* the directory rampart was started in: a daemon server is the script run
   again (there is no fork), and its relative paths -- the script named on
   the command line among them -- are relative to this, not to wherever the
   script has chdir()ed since */
char rampart_start_dir[PATH_MAX] = "";
#endif
char rampart_dir[PATH_MAX];
char rampart_bin[PATH_MAX];
int base_loop_exited=0;

/* Set to 1 by rp_check_zip_payload() at startup if the rampart executable
   has a zip archive concatenated to it (SFX-style: cat myapp.zip >> rampart).
   Used by the single-file bundle feature; consumers (e.g. require()) read
   modules out of the appended archive when this is non-zero. */
int rp_has_zip_payload=0;

/* When rp_has_zip_payload is non-zero, this holds the absolute byte offset
   within rampart_exec to the start of the End-of-Central-Directory record.
   Stashed during detection so rp_zip_init() doesn't need to re-scan. */
off_t rp_zip_eocd_off=0;

/* Look for a zip End-of-Central-Directory record in the tail of our own
   executable.  EOCD signature is 'PK\005\006' followed by an 18-byte fixed
   tail and an optional comment of up to 65535 bytes; total max distance
   from EOF is therefore 65557 bytes.  Validate any candidate by checking
   that its stored comment_length matches the bytes remaining in the tail
   -- this rejects spurious 4-byte matches inside binary code/data. */
static void rp_check_zip_payload(void)
{
    int fd = open(rampart_exec, O_RDONLY);
    if (fd < 0) return;

    struct stat st;
    if (fstat(fd, &st) < 0) { close(fd); return; }

    off_t tail_len = (st.st_size < 65557) ? st.st_size : 65557;
    if (tail_len < 22) { close(fd); return; }

    unsigned char *buf = malloc((size_t)tail_len);
    if (!buf) { close(fd); return; }

    if (pread(fd, buf, (size_t)tail_len, st.st_size - tail_len) != tail_len)
    {
        free(buf); close(fd); return;
    }
    close(fd);

    for (off_t i = tail_len - 22; i >= 0; i--)
    {
        if (buf[i]==0x50 && buf[i+1]==0x4b && buf[i+2]==0x05 && buf[i+3]==0x06)
        {
            uint16_t comment_len = (uint16_t)buf[i+20] | ((uint16_t)buf[i+21] << 8);
            if ((off_t)comment_len + 22 == tail_len - i)
            {
                rp_has_zip_payload = 1;
                rp_zip_eocd_off = (st.st_size - tail_len) + i;
                break;
            }
        }
    }
    free(buf);
}

/* mutex for locking in rampart.thread */
pthread_mutex_t thr_lock;
RPTHR_LOCK *rp_thr_lock;
#include "rampart_timestamp.h"
static void print_version(int full)
{
    if(full)
    {
        printf("version:    %d.%d.%d\n", RAMPART_VERSION_MAJOR, RAMPART_VERSION_MINOR, RAMPART_VERSION_PATCH);
        printf("build:      %s\n", RAMPART_BUILD_PLATFORM);
        printf("buildDate:  %s\n", RAMPART_VERSION_TIMESTAMP);
        exit(0);
    }

    printf("v%d.%d.%d\n", RAMPART_VERSION_MAJOR, RAMPART_VERSION_MINOR, RAMPART_VERSION_PATCH);
    exit(0);
}


static void print_help(char *argv0)
{
/*
    printf("Usage:\n\
    %s [options] file_name [--] [args]\n\n\
    Options:\n\
        -g, --globalize                    - globalize rampart.utils\n\
        -b, --use_babel                    - run all scripts through babel to support ECMAScript 2015+\n\
        -c, --command_string \"script\"      - load script from argument string\n\
        -v, --version                      - print version\n\
        -C, --color                        - don't use colors in interactive mode (repl)\n\
        -q, --quiet                        - omit rampart logo in interactive mode (repl)\n\
        --server                           - run rampart-server with default configuration\n\
        --quickserver                      - run rampart-server with alternate configuration\n\
        --[quick]server --help             - show help for built-in server\n\
        --spew-server-script               - print the internal server script to stdout and exit\n\
        --upgrade                          - attempt to upgrade to latest version of rampart\n\
        --                                 - do not process any arguments following (but pass to script)\n\
        -h, --help                         - this help message\n\n\
    \"file_name\" or \"script\" may be '-' for stdin\n\n\
    note: any options specified that do not match the above, or options after '--' are passed to the script\n\n\
    Documentation can be found at https://rampart.dev/docs/\n",
                argv0);
*/
    printf("Usage:\n\
    %s [options] file_name [--] [args]\n\n\
    Options:\n\
        -g, --globalize                    - globalize rampart.utils\n\
        -b, --use_babel                    - run all scripts through babel to support ECMAScript 2015+\n\
        -t, --use_transpiler               - transpile all scripts to support limited ECMAScript 2015+\n\
        -c, --command_string \"script\"      - load script from argument string\n\
        -v, --version                      - print version\n\
        -C, --color                        - do not use colors in interactive mode (repl)\n\
        -q, --quiet                        - omit rampart logo in interactive mode (repl)\n\
        -e, --exit-to-repl                 - exit to repl at end of script or uncaught error\n\
        --server                           - run rampart-server with default configuration\n\
        --quickserver                      - run rampart-server with alternate configuration\n\
        --[quick]server --help             - show help for built-in server\n\
        --spew-server-script               - print the internal server script to stdout and exit\n\
        --install <pkg> [<pkg> ...]        - install one or more rampart modules (official builds only)\n\
        --install all                      - install all installable modules\n\
        --install --list                   - list available modules\n\
        --upgrade [--check]                - upgrade rampart and installed modules (--check: only list)\n\
        --                                 - do not process any arguments following (but pass to script)\n\
        -h, --help, -?, --?                - this help message\n\n\
    \"file_name\" or \"script\" may be '-' for stdin\n\n\
    note: any options specified that do not match the above, or options after '--' are passed to the script\n\n\
    Documentation can be found at https://rampart.dev/docs/\n",
                argv0);
    exit(0);
}

#ifdef __CYGWIN__
static int _rp_relocated_cygwin = -1; /* -1=unknown, 0=full MSYS2, 1=relocated */

/* Detect whether we are running under a relocated msys-2.0.dll
   (i.e. NOT inside the full MSYS2 installation).  On full MSYS2,
   /c/Windows is always accessible via the cygdrive mount table. */
static int rp_is_relocated_cygwin(void)
{
    if (_rp_relocated_cygwin < 0)
    {
        struct stat st;
        _rp_relocated_cygwin = (stat("/c/Windows", &st) != 0) ? 1 : 0;
    }
    return _rp_relocated_cygwin;
}

/* On relocated Cygwin, add a cygdrive mount at "/" so that /c/, /d/
   etc. resolve to drive letters, just like full MSYS2.  This makes
   /c/Users/... paths work for all Cygwin syscalls (stat, open, chdir,
   etc.).  Must be called very early, before any path operations. */
static void rp_cygwin_init_mounts(void)
{
    if (!rp_is_relocated_cygwin())
        return;
    mount("none", "/", MOUNT_CYGDRIVE | MOUNT_NOACL | MOUNT_NOPOSIX);
    /* Refresh detection now that /c/ should work */
    _rp_relocated_cygwin = -1;
}

/* Convert a Cygwin POSIX path to /c/... form.  On full MSYS2, returns
   the input path unchanged (already /c/... style).  On relocated Cygwin
   (after rp_cygwin_init_mounts), converts root-relative paths like
   /rampart-install to /c/Users/.../rampart-install.
   buf must be at least PATH_MAX bytes.  Returns buf on success, NULL
   on failure.  If the path is already in /driveletter/... form, returns
   it unchanged. */
char *rp_cygwin_to_posixpath(const char *posixpath, char *buf, size_t bufsz)
{
    char winpath[PATH_MAX];

    /* If already /c/... or /d/... form, no conversion needed */
    if (posixpath[0] == '/' && isalpha(posixpath[1])
        && (posixpath[2] == '/' || posixpath[2] == '\0'))
    {
        if (buf != posixpath)
        {
            strncpy(buf, posixpath, bufsz);
            buf[bufsz - 1] = '\0';
        }
        return buf;
    }

    /* Handle /cygdrive/X/... directly — on relocated Cygwin the /cygdrive
       mount may not exist, so cygwin_conv_path() would fail.  Strip it
       to /X/... form. */
    if (strncmp(posixpath, "/cygdrive/", 10) == 0 && isalpha(posixpath[10])
        && (posixpath[11] == '/' || posixpath[11] == '\0'))
    {
        size_t len = strlen(posixpath + 9);
        if (len + 1 > bufsz)
            return NULL;
        buf[0] = '/';
        buf[1] = tolower((unsigned char)posixpath[10]);
        strcpy(buf + 2, posixpath + 11);
        return buf;
    }

    /* Convert POSIX -> Windows to get the full absolute Windows path */
    if (cygwin_conv_path(CCP_POSIX_TO_WIN_A, posixpath, winpath, sizeof(winpath)) != 0)
        return NULL;

    /* Must be a drive-letter path like C:\... */
    if (!winpath[0] || winpath[1] != ':')
        return NULL;

    /* Build /c/rest... from C:\rest... */
    size_t restlen = strlen(winpath + 2);
    if (restlen + 3 > bufsz)
        return NULL;

    buf[0] = '/';
    buf[1] = tolower((unsigned char)winpath[0]);
    /* Copy the rest, converting backslashes to forward slashes */
    char *dst = buf + 2;
    char *src = winpath + 2;
    while (*src)
    {
        *dst++ = (*src == '\\') ? '/' : *src;
        src++;
    }
    *dst = '\0';
    return buf;
}
#endif

/* rampart --install gate.  Official builds embed a "NAME;..." prefix in
   RAMPART_BUILD_PLATFORM (the NAME comes from /usr/local/rampart-build at
   cmake configure time on the build host).  Unofficial builds have a
   raw `uname -s ...` string instead, no semicolon.  We refuse --install
   in the unofficial case so a self-built rampart doesn't fetch
   distribution packages that may be ABI-incompatible with it.  Same
   gate as rampart-install.js applies, just early. */
static int rp_is_official_build(void)
{
    const char *p = RAMPART_BUILD_PLATFORM;
    const char *semi;
    int i;
    static const struct { const char *name; int len; } sysnames[] = {
        { "Linux",   5 },
        { "Darwin",  6 },
        { "FreeBSD", 7 },
    };

    if (!p || !*p) return 0;
    semi = strchr(p, ';');
    if (!semi) return 0;
    /* trim leading whitespace before the semicolon */
    while (p < semi && isspace((unsigned char)*p)) p++;
    if (p == semi) return 0;

    /* If the part before the semicolon starts with a `uname -s` word
       *followed by whitespace*, that's raw uname output (e.g.
       "FreeBSD 14.3-RELEASE ...") and the build is unofficial.
       Official platform names like "FreeBSD-14" or
       "raspberry_pi_os-bullseye-aarch64" happen to share the leading
       word; the next character (a dash or letter) tells them apart. */
    for (i = 0; i < (int)(sizeof sysnames / sizeof *sysnames); i++) {
        if (!strncmp(p, sysnames[i].name, sysnames[i].len)) {
            char next = p[sysnames[i].len];
            if (next == ' ' || next == '\t' || next == '\n' || next == '\0')
                return 0;
        }
    }
    return 1;
}

int main(int argc, char *argv[])
{
    struct rlimit rlp;
    int isstdin=0, len, dirlen, argi,
        scriptarg=-1, command_string=0, server=0;//, upgrade_check=0;
    char *ptr, *cmdline_src=NULL;
    struct stat entry_file_stat;
    duk_context *ctx;

#ifdef __CYGWIN__
    /* Set up cygdrive mounts early so /c/... paths work everywhere.
       Must be before any path operations. */
    rp_cygwin_init_mounts();
    /* Re-chdir to the /c/... form of the current directory so that
       getcwd() (including from embedded Python) returns /c/... paths. */
    {
        char *cwd = getcwd(NULL, 0);
        if (cwd)
        {
            char cwdbuf[PATH_MAX];
            if (rp_cygwin_to_posixpath(cwd, cwdbuf, sizeof(cwdbuf)))
                chdir(cwdbuf);
            free(cwd);
        }
    }
#endif

    /* do this first */
    rp_thread_preinit();
#ifdef _WIN32
    evthread_use_windows_threads();   /* libevent has no pthreads backend on Windows */
#else
    evthread_use_pthreads();
#endif

    SLIST_INIT(&tohead); //timeout list

    // must be init before new thread created below
    rp_thr_lock = RP_MINIT(&thr_lock);

    RP_PTINIT(&exlock);

    /* for later use */
    rampart_argv=argv;
#ifdef _WIN32
    if (!getcwd(rampart_start_dir, sizeof(rampart_start_dir)))
        rampart_start_dir[0] = 0;
#endif
    rampart_argc=argc;
    access_fh=stdout;
    error_fh=stderr;

    // bug fix: changed strcpy to snprintf to prevent buffer overflow - 2026-02-27
    snprintf(argv0, PATH_MAX, "%s", argv[0]);

    // find our executable and fill in some global vars from it
    len = wai_getExecutablePath(NULL, 0, NULL);
    if(len < 0) len = 0;
    if(len >= (int)sizeof(rampart_exec)) len = sizeof(rampart_exec) - 1; /* F27: clamp to buffer */
    wai_getExecutablePath(rampart_exec, len, &dirlen);
    rampart_exec[len]='\0';

#ifdef __CYGWIN__
    /* Convert root-relative paths to /c/... form */
    {
        char convpath[PATH_MAX];
        if (rp_cygwin_to_posixpath(rampart_exec, convpath, sizeof(convpath)))
            strcpy(rampart_exec, convpath);
        if (rp_cygwin_to_posixpath(argv0, convpath, sizeof(convpath)))
            strcpy(argv0, convpath);
    }
#endif
#ifdef _WIN32
    /* rampart splits paths on '/'; Windows accepts it too */
    rpc_slashify(rampart_exec);
    rpc_slashify(argv0);
#endif

    /* Detect SFX-style appended zip payload before any other startup work. */
#ifdef _WIN32
    /* On Windows a bundle is a launcher: it writes its payload to a
       directory and runs the rampart.exe it puts there (rp_bundle_win.c).
       That rampart.exe is this branch's first case; the launcher is the
       second and does not come back. */
    {
        extern void rp_bundle_detect_dir(void);
        extern void rp_bundle_launch(void);
        rp_bundle_detect_dir();
        if (!rp_has_zip_payload)
        {
            rp_check_zip_payload();
            if (rp_has_zip_payload)
                rp_bundle_launch();
        }
    }
#else
    rp_check_zip_payload();
#endif

    strcpy(rampart_dir, rampart_exec);
    ptr=strrchr(rampart_dir, '/');
    if(!ptr)
    {
        fprintf(stderr,"could not get subpath of '%s'\n", rampart_dir);
        exit(1);
    }
    if( ptr-rampart_dir > 4 &&
        *(ptr-1)=='n' &&
        *(ptr-2)=='i' &&
        *(ptr-3)=='b' &&
        *(ptr-4)=='/'
      )
        ptr-=4;
    *ptr='\0';

#ifdef _WIN32
    /* local time from the bundled tz database (see rp_tz.c); needs rampart_dir */
    {
        extern int rp_tz_win_local(time_t t, long *gmtoff, int *isdst, const char **abbr);
        rpc_set_localtime_provider(rp_tz_win_local);
    }
#endif

    strcpy(rampart_bin, rampart_exec);
    ptr=strrchr(rampart_bin, '/');
    if(!ptr)
    {
        fprintf(stderr,"could not get subpath of '%s'\n", rampart_dir);
        exit(1);
    }
    *ptr='\0';

    /* timeout cleanups */
    add_exit_func(free_tos, NULL);

    /* initialze some locks */
    rp_ctxlock=RP_MINIT(&ctxlock);
    rp_slistlock = RP_MINIT(&slistlock);

    /* set max files open limit to hard limit */
    getrlimit(RLIMIT_NOFILE, &rlp);
    rlp.rlim_cur = rlp.rlim_max;
    setrlimit(RLIMIT_NOFILE, &rlp);


    /* some control over our exit */
    signal(SIGINT, sigint_handler);
    signal(SIGTERM, sigint_handler);
    signal(SIGPIPE, SIG_IGN);

    /* init setproctitle() as required */
#ifdef RP_SPT_NEEDS_INIT
    spt_init(argc, argv);
#endif

    /* skip past process name ("rampart") */
    argc--;
    argv++;


    /* get options */
    for (argi=0; argi<argc; argi++)
    {
        char *opt = argv[argi];
        /* stop processing options if we get a "--" */
        if(!strcmp("--",opt))
            break;
        else if( *opt != '-')
        {
            /* the source is the first non option*/
            if(scriptarg<0)
            {
                scriptarg=argi;
                // DO NOT PROCESS ANY MORE AFTER WE GET THE SCRIPT. -ajf 2026-05-14
                break;
            }
        }
        else if (*(opt+1) == '-')
        {
            /* long options */
            if(!strcmp(opt,"--command-string"))
            {
                command_string=1;
                argi++;
                if(argi==argc)
                {
                    fprintf(stderr, "Option '--command-string' requires an argument\n");
                    exit(1);
                }
                scriptarg=argi;
            }
            else if(!strcmp(opt,"--help") || !strcmp(opt,"--?") )
            {
                /* Bundles: let the entry_script handle --help.  Server mode
                   already had its own suppression. */
                if (!server && !rp_has_zip_payload)
                    print_help(argv0);
            }
            else if(!strcmp(opt,"--version"))
                print_version(1);
            else if(!strcmp(opt,"--spew-server-script"))
            {
                printf("%s", serverscript);
                exit(0);
            }
            else if(!strcmp(opt,"--use-transpiler"))
                duk_rp_globaltranspile=1;
            else if(!strcmp(opt,"--server"))
                server=1;
            else if(!strcmp(opt,"--quickserver"))
                server=2;
            else if(!strcmp(opt,"--globalize"))
                globalize=1;
            else if(!strcmp(opt,"--use-babel"))
            {
                if(!duk_rp_globalbabel)
                {
                    duk_rp_globalbabel=1;
                    main_babel_opt=strdup(BABEL_DEFAULT_OPTS);
                }
            }
            else if(!strcmp(opt,"--color"))
                rp_color=1;
            else if(!strcmp(opt,"--quiet"))
                rp_quiet=1;
            else if(!strcmp(opt,"--exit-to-repl"))
                exit_to_repl=1;
            else if(!strcmp(opt,"--script"))
            {
                argi++;
                if(argi==argc)
                {
                    fprintf(stderr, "Option '--script' requires an argument\n");
                    exit(1);
                }
                scriptarg=argi;
            }
            else if(!strcmp(opt,"--install") || !strcmp(opt,"--upgrade"))
            {
                /* `rampart --upgrade [...]` is `rampart --install --upgrade [...]` */
                int is_upgrade = !strcmp(opt,"--upgrade");
                /* `rampart --install <pkg> [...flags...]` is equivalent to
                   `rampart <prefix>/bin/rampart-install.js <pkg> [...]`.
                   We splice the script path into argv at index 1 (same
                   pattern as the SFX entry_script splice below) and let
                   the rest of cmdline.c proceed as if the user typed the
                   long form themselves.  Refuse on unofficial builds. */
                static char rp_install_path[PATH_MAX];

                if (!rp_is_official_build())
                {
                    fprintf(stderr,
                        "rampart --install only works on official builds.\n"
                        "rampart.buildPlatform: '%s'\n"
                        "Unofficial builds may ship a binary that is incompatible\n"
                        "with the distribution packages, so package installs are\n"
                        "refused early.\n",
                        RAMPART_BUILD_PLATFORM);
                    exit(1);
                }

                snprintf(rp_install_path, sizeof rp_install_path,
                         "%s/bin/rampart-install.js", rampart_dir);
                if (access(rp_install_path, R_OK) != 0)
                {
                    fprintf(stderr,
                        "rampart --install: cannot read installer script\n"
                        "  %s\n"
                        "  (was the rampart install completed via the bundle\n"
                        "  or an older rampart that did not stage this file?)\n",
                        rp_install_path);
                    exit(1);
                }

                {
                    /* New argv: [program, rp_install_path, <args after --install>] */
                    char **new_argv = (char **)malloc(
                        sizeof(char *) * (argc - argi + 3));
                    int k, n = 0;

                    new_argv[n++] = rampart_argv[0];
                    new_argv[n++] = rp_install_path;
                    if (is_upgrade)
                        new_argv[n++] = "--upgrade";
                    for (k = argi + 1; k < argc; k++)
                        new_argv[n++] = argv[k];

                    rampart_argv = new_argv;
                    rampart_argc = n;
                    /* Mirror the "skip past process name" step done before
                       this loop started -- the rest of main() works with
                       the post-shift argv/argc. */
                    argv      = new_argv + 1;
                    argc      = n - 1;
                    scriptarg = 0;        /* argv[0] is rp_install_path */
                }
                break;                    /* exit the option-parse loop */
            }
        }
        else if (*(opt+1) == '\0')
            /* option is just '-' */
            isstdin=1;
        else
        {
            /* short options */
            char *o=opt+1;
            while(*o)
            {
                switch(*o)
                {
                    case 'c':
                        command_string=1;
                        argi++;
                        if(argi==argc)
                        {
                            fprintf(stderr, "Option '-c' requires an argument\n");
                            exit(1);
                        }
                        scriptarg=argi;
                        break;
                    case 'g':
                        globalize=1;
                        break;
                    case 'b':
                        if(!duk_rp_globalbabel)
                        {
                            duk_rp_globalbabel=1;
                            main_babel_opt=strdup(BABEL_DEFAULT_OPTS);
                        }
                        break;
                    case 'v':
                        print_version(0);
                        break;
                    case '?':
                    case 'h':
                        /* Bundles: let the entry_script handle -h/-?. */
                        if(!server && !rp_has_zip_payload)
                            print_help(argv0);
                        break;
                    case 'C':
                        rp_color=0;
                        break;
                    case 't':
                        duk_rp_globaltranspile=1;
                        // bug fix: added missing break to prevent fall-through to -q case - 2026-02-27
                        break;
                    case 'q':
                        rp_quiet=1;
                        break;
                    case 'e':
                        exit_to_repl=1;
                        break;
                }
                o++;
            }
        }

    }
    /* first check if we have -c "script_src" */
    if(command_string && scriptarg)
    {
        if(strcmp("-",argv[scriptarg]))
            cmdline_src=argv[scriptarg];
        else
            isstdin=1;
        RP_script=strdup("stdin");
    }
    /* second check if we are using the server shortcut */
    else if(server)
    {
        char *p = argv[argc-1];
        cmdline_src=serverscript;
        if(*p !='-')
        {
            RP_script_path=realpath(p, NULL);
        }
        RP_script=strdup("built_in_server");
    }
/*
    else if (upgrade_check)
    {
        char *p = argv[argc-1];
        cmdline_src=upgradescript;
        if(*p !='-')
        {
            RP_script_path=realpath(p, NULL);
        }
        RP_script=strdup("built_in_upgrade_script");
    }
*/
    /* When a zip is appended to this rampart binary, look for an entry
       script at the zip root and arrange to load it later.  Splicing
       happens here (not in the later source-loading section) because
       process.argv is built from rampart_argv when the duktape context
       is created, which happens before that later section. */
    else if (rp_has_zip_payload)
    {
        static const char *entry_names[] = {
            "entry_script.js",
            "entry-script.js",
            "entryScript.js",
            "entryscript.js",
        };

        /* Two ways to choose the script in a bundle:
             (1) explicit ":zip:/path/foo.js" positional arg -> run that entry,
             (2) auto-run an entry_script.js / similar at the zip root.       */
        char *zip_arg = NULL;
        if (scriptarg >= 0
            && strncmp(argv[scriptarg], ":zip:/", 6) == 0
            && rp_zip_init() == 0)
        {
            const rp_zip_entry *e = rp_zip_resolve(argv[scriptarg] + 6);
            if (!e)
            {
                fprintf(stderr, "Error: '%s' not found in payload\n",
                        argv[scriptarg]);
                exit(1);
            }
            zip_arg = argv[scriptarg];
        }

        if (zip_arg)
        {
            /* Explicit zip-path script: leave argv as the user typed it
               (process.argv == ["./mybundle", ":zip:/...", arg1, ...]).
               RP_script is the in-zip name (no :zip:/ prefix); the late
               loader uses it as a direct rp_zip_lookup key. */
            const char *zname = zip_arg + 6;
            RP_script = strdup(zname);
            const char *slash = strrchr(zname, '/');
            if (slash)
            {
                size_t dlen = (size_t)(slash - zname);
                char *dir = (char *)malloc(dlen + 7); /* ":zip:/" + dir + NUL */
                memcpy(dir, ":zip:/", 6);
                memcpy(dir + 6, zname, dlen);
                dir[6 + dlen] = '\0';
                RP_script_path = dir;
            }
            else
            {
                RP_script_path = strdup(":zip:");
            }
        }
        else if (rp_zip_init() == 0)
        {
            for (size_t i = 0; i < sizeof(entry_names)/sizeof(*entry_names); i++)
            {
                if (rp_zip_resolve(entry_names[i]))
                {
                    RP_script      = strdup(entry_names[i]);
                    /* ":zip:" is the zip-root sentinel; "<scriptPath>/foo"
                       in user code naturally yields ":zip:/foo" which
                       rp_find_path_zip_vari and rp_sendfile_zip recognize. */
                    RP_script_path = strdup(":zip:");
                    /* Splice entry-script name into argv at index 1 so
                       `./mybundle a b` looks like `rampart entry_script.js a b`
                       to the script (process.argv consistency). */
                    {
                        char **new_argv = (char **)malloc(sizeof(char *) * (rampart_argc + 1));
                        if (new_argv)
                        {
                            new_argv[0] = rampart_argv[0];
                            new_argv[1] = (char *)entry_names[i];
                            for (int k = 1; k < rampart_argc; k++)
                                new_argv[k + 1] = rampart_argv[k];
                            rampart_argv = new_argv;
                            rampart_argc = rampart_argc + 1;
                        }
                    }
                    break;
                }
            }
        }
        /* Suppress positional-arg interpretation regardless of whether
           an entry script was found -- a malformed bundle should not
           accidentally try to stat user data as a script path. */
        scriptarg = -1;
    }
    else if (scriptarg>-1)
    {
        char p[PATH_MAX], *s;

        //script is either first arg or last
        if( stat(argv[scriptarg], &entry_file_stat) != 0 )
        {
            fprintf(stderr, "Error: Could not find entry file '%s': %s\n", argv[scriptarg], strerror(errno));
            // bug fix: added exit(1) after stat failure error message - 2026-02-27
            exit(1);
        }

        strcpy(p, argv[scriptarg]);

#if defined(__CYGWIN__) || defined(_WIN32)
        /* When invoked from PowerShell/CMD, argv contains Windows-style
           paths with backslashes.  Normalize to forward slashes so that
           strrchr(p,'/') below can split the directory from the filename. */
        {
            char *bp;
            for (bp = p; *bp; bp++)
                if (*bp == '\\') *bp = '/';
        }
#endif

        //a copy of the complete path/script.js
        RP_script=realpath(p, NULL);

        s=strrchr(p,'/');
        if (s)
        {
            char *dupp;

            *s='\0';
            dupp=strdup(p);
            s=realpath(dupp,p);
            free (dupp);
        }
        else
        {
            if( !(s=getcwd(p,PATH_MAX)) )
            {
                fprintf(stderr,"path to script is longer than allowed\n");
                exit(1);
            }
        }
        if (!s)
            s="";

        RP_script_path=strdup(s);
    }

    if(!RP_script_path)
        RP_script_path=realpath("./", NULL);

#ifdef __CYGWIN__
    /* Convert RP_script_path and RP_script to /c/... form */
    {
        char convpath[PATH_MAX];
        if (RP_script_path && rp_cygwin_to_posixpath(RP_script_path, convpath, sizeof(convpath)))
        {
            free(RP_script_path);
            RP_script_path = strdup(convpath);
        }
        if (RP_script && rp_cygwin_to_posixpath(RP_script, convpath, sizeof(convpath)))
        {
            free(RP_script);
            RP_script = strdup(convpath);
        }
    }
#endif

    {
        char *file_src=NULL, *free_file_src=NULL, *fn=NULL, *s;
        const char *babel_source_filename;
        FILE *entry_file;
        size_t src_sz=0;
        struct evdns_base *dnsbase=NULL;

        // initialize duktape stack for the main thread
        mainthr=rp_new_thread(RPTHR_FLAG_THR_SAFE, NULL);

        if (!mainthr)
        {
            fprintf(stderr,"could not create duktape context\n");
            return 1;
        }
        ctx = mainthr->ctx;
        main_ctx = ctx; //global var used elsewhere
        mainthr->self=pthread_self(); //not currently used

        /* for cleanup, an array of functions */
        duk_push_global_stash(ctx);
        duk_push_array(ctx);
        duk_put_prop_string(ctx, -2, "exitfuncs");
        duk_pop(ctx);

        /* setTimeout and related functions */
        duk_push_c_function(ctx,duk_rp_set_timeout, DUK_VARARGS);
        duk_put_global_string(ctx,"setTimeout");
        duk_push_c_function(ctx, duk_rp_clear_either, 1);
        duk_put_global_string(ctx,"clearTimeout");
        duk_push_c_function(ctx,duk_rp_set_interval, DUK_VARARGS);
        duk_put_global_string(ctx,"setInterval");
        duk_push_c_function(ctx, duk_rp_clear_either, 1);
        duk_put_global_string(ctx,"clearInterval");
        duk_push_c_function(ctx,duk_rp_set_metronome, DUK_VARARGS);
        duk_put_global_string(ctx,"setMetronome");
        duk_push_c_function(ctx, duk_rp_clear_either, 1);
        duk_put_global_string(ctx,"clearMetronome");
        /* setImmediate -- node compatibility, defers to next tick.
         * clearImmediate is just clearTimeout (same handle shape). */
        duk_push_c_function(ctx, duk_rp_set_immediate, DUK_VARARGS);
        duk_put_global_string(ctx, "setImmediate");
        duk_push_c_function(ctx, duk_rp_clear_either, 1);
        duk_put_global_string(ctx, "clearImmediate");

        /* set up object to hold timeout callback function */
        duk_push_global_stash(ctx);
        duk_push_object(ctx);//new object
        duk_put_prop_string(ctx, -2, "ev_callback_object");
        duk_pop(ctx);//global stash

        if(globalize )
        {
            duk_get_global_string(ctx, "rampart");
            duk_get_prop_string(ctx, -1, "globalize");
            duk_get_prop_string(ctx, -2, "utils");
            duk_call(ctx, 1);
            duk_pop_2(ctx); //return and rampart
        }

        if(cmdline_src)
        {
            file_src=strdup(cmdline_src);
            if(server)
                fn="built_in_server";
            else
                fn="command_line_script";
            goto have_src;
        }

        /* The early if/else chain (above) sets RP_script to the matched
           zip entry name when a bundled entry script is present.  Here
           we read its bytes from the zip and feed them to the loader. */
        if (rp_has_zip_payload && RP_script && !isstdin && !server && !cmdline_src)
        {
            const rp_zip_entry *e = rp_zip_resolve(RP_script);
            if (e)
            {
                unsigned char *zbuf = NULL;
                size_t zlen = 0;
                if (rp_zip_read(e, &zbuf, &zlen) == 0)
                {
                    file_src = (char *)zbuf;
                    fn = RP_script;
                    src_sz = zlen;
                    entry_file_stat.st_mtime = 1; /* stable cache key */
                    goto have_src;
                }
            }
        }

        /* scriptarg equiv was '-' */
        if(isstdin)
            goto dofile;

        if (scriptarg==-1)
        {
            /* check if we have incoming from stdin */
            if(!isatty(fileno(stdin)))
            {
                isstdin=1;
                goto dofile;
            }


            /* ********** set up event loop for repl *************** */

            /* set up main event base */
            mainthr->base = event_base_new();
            RPTHR_SET(mainthr, RPTHR_FLAG_BASE);
#if defined(DUK_RP_USE_WEAK_REFS)
            rp_weak_install_drain(ctx, mainthr->base);
#endif
#if defined(DUK_RP_USE_PROMISE_NATIVE)
            rp_mt_install_drain(ctx, mainthr->base);
#endif

            dnsbase = rp_evdns_base_new(mainthr->base,
                EVDNS_BASE_DISABLE_WHEN_INACTIVE);
            if(!dnsbase)
                RP_THROW(ctx, "rampart - error creating dnsbase");

            /* for unknown reasons, setting EVDNS_BASE_INITIALIZE_NAMESERVERS
               above results in dnsbase not exiting when event loop is otherwise empty */
            /* resolv.conf, or on Windows (Cygwin or native) the system's
               DNS servers -- see rampart-thread.c */
            rp_dns_base_add_system_nameservers(dnsbase);

            duk_push_global_stash(ctx);
            duk_push_pointer(ctx, dnsbase);
            duk_put_prop_string(ctx, -2, "dns_elbase");
            duk_pop(ctx);
            REMALLOC(thread_dnsbase, (nthread_dnsbase + 1) * sizeof(struct evdns_base *) );
            thread_dnsbase[nthread_dnsbase++]=dnsbase;
            mainthr->dnsbase=dnsbase;
            /* end dns */

            /* run things that need to be run before the loop starts */
            run_b4loop_funcs();

            int ret = repl(ctx);
            return ret;
        }
        else
        {
            dofile:

            if(isstdin)
            {
                size_t read=0;

                fn="stdin";
                /*
                REMALLOC(file_src,1024);
                while( (read=fread(file_src+src_sz, 1, 1024, stdin)) > 0 )
                {
                    src_sz+=read;
                    if(read<1024)
                        break;
                    REMALLOC(file_src,src_sz+1024);
                }
                */
                read=getdelim(&file_src, &read, '\0', stdin);
            }
            else if (!server)
            {
                if (stat(argv[scriptarg], &entry_file_stat))
                {
                    duk_push_error_object(ctx, DUK_ERR_ERROR, "Could not find entry file '%s': %s", argv[scriptarg], strerror(errno));
                    fprintf(stderr,"%s\n", duk_safe_to_stacktrace(ctx, -1));
                    duk_rp_exit(ctx, 1);
                }
                entry_file = fopen(argv[scriptarg], "r");
                if (entry_file == NULL)
                {
                    duk_push_error_object(ctx, DUK_ERR_ERROR, "Could not open entry file '%s': %s", argv[scriptarg], strerror(errno));
                    fprintf(stderr,"%s\n", duk_safe_to_stacktrace(ctx, -1));
                    duk_rp_exit(ctx, 1);
                }
                src_sz=entry_file_stat.st_size;
                file_src = NULL;
                CALLOC(file_src, src_sz +1 );

                if (fread(file_src, 1, entry_file_stat.st_size, entry_file) != entry_file_stat.st_size)
                {
                    duk_push_error_object(ctx, DUK_ERR_ERROR, "Could not read entry file '%s': %s", argv[scriptarg], strerror(errno));
                    fprintf(stderr,"%s\n", duk_safe_to_stacktrace(ctx, -1));
                    free(free_file_src);
                    duk_rp_exit(ctx, 1);
                }

                fn=argv[scriptarg];
                fclose(entry_file);
            }

            have_src:
            if(cmdline_src)
                src_sz=strlen(file_src);

            free_file_src=file_src;

            /* skip over #!/path/to/rampart */
            if(*file_src=='#' && *(file_src+1)=='!')
            {
                s=strchr(file_src,'\n');

                /* leave '\n' to preserve line numbering */
                if(!s)
                {
                    duk_push_error_object(ctx, DUK_ERR_ERROR, "Could not read beyond first line in entry file '%s'\n", fn);
                    fprintf(stderr,"%s\n", duk_safe_to_stacktrace(ctx, -1));
                    free(free_file_src);
                    duk_rp_exit(ctx, 1);
                }
                file_src=s;
            }
            /* ********** set up event loop *************** */
            /* set up main event base */
            mainthr->base = event_base_new();
            RPTHR_SET(mainthr, RPTHR_FLAG_BASE);
#if defined(DUK_RP_USE_WEAK_REFS)
            rp_weak_install_drain(ctx, mainthr->base);
#endif
#if defined(DUK_RP_USE_PROMISE_NATIVE)
            rp_mt_install_drain(ctx, mainthr->base);
#endif

            /* push babelized source to stack if available */
            if (! (babel_source_filename=duk_rp_babelize(ctx, fn, file_src, entry_file_stat.st_mtime, babel_setting_none, NULL)) )
            {
                /* No babel, normal compile */
                //int err, lineno;
                /* process basic template literals (backticks) */
                //char *tickified = tickify(file_src, src_sz, &err, &lineno);

                int is_tickified=0;
                RP_ParseRes res = rp_get_transpiled_cached(fn, file_src, entry_file_stat.st_mtime, &is_tickified);

                if(res.errmsg)
                {
                    // the transpiler.c transpile error messages currently suck.
                    // the tickify ones are fine.
                    // for transpiler.c let duktape report the error unless there is nothing for duktape to process
                    if(is_tickified || !res.transpiled ) {
                        fprintf(stderr, "%s\n", res.errmsg);
                        freeParseRes(&res);
                        exit(1);
                    }
                    /* else don't exit yet, let duktape do a better error message */
                }

                char *dbug = getenv("RPDEBUG");
                if(res.transpiled)
                {
                    free(free_file_src);
                    //file_src = free_file_src = tickified;
                    file_src = free_file_src = stealParseRes(&res);

                    if( dbug && !strcmp (dbug, "transpiler") )
                        fprintf(stderr, "%s",file_src);
                }
                else if( dbug && !strcmp (dbug, "transpiler") )
                    fprintf(stderr, "No Transpile\n");

                duk_push_string(ctx, file_src);
                /* push filename */
                duk_push_string(ctx, fn);
                freeParseRes(&res);
            }
            else
            {
                /* babel src on stack, push babel filename */
                duk_push_string(ctx, babel_source_filename);
                free((char*)babel_source_filename);
            }

            free(free_file_src);

            /*  add dns base for rampart-net
             *  if added before event loop starts, it won't block exit
             */
            dnsbase = rp_evdns_base_new(mainthr->base,
                EVDNS_BASE_DISABLE_WHEN_INACTIVE);
            if(!dnsbase)
                RP_THROW(ctx, "rampart - error creating dnsbase");

            /* for unknown reasons, setting EVDNS_BASE_INITIALIZE_NAMESERVERS
               above results in dnsbase not exiting when event loop is otherwise empty */
            /* resolv.conf, or on Windows (Cygwin or native) the system's
               DNS servers -- see rampart-thread.c */
            rp_dns_base_add_system_nameservers(dnsbase);

            duk_push_global_stash(ctx);
            duk_push_pointer(ctx, dnsbase);
            duk_put_prop_string(ctx, -2, "dns_elbase");
            duk_pop(ctx);
            REMALLOC(thread_dnsbase, (nthread_dnsbase + 1) * sizeof(struct evdns_base *) );
            thread_dnsbase[nthread_dnsbase++]=dnsbase;
            mainthr->dnsbase=dnsbase;
            /* end dns */

            /* run the script */
            if (duk_pcompile(ctx, 0) == DUK_EXEC_ERROR)
            {
                const char *errmsg;
                duk_get_prop_string(ctx, -1, "stack");
                errmsg = duk_get_string(ctx, -1);
                fprintf(stderr, "%s\n", errmsg);
                duk_rp_exit(ctx, 1);
            }

            if (duk_pcall(ctx, 0) == DUK_EXEC_ERROR)
            {
                const char *errmsg;
                duk_get_prop_string(ctx, -1, "stack");
                errmsg = duk_get_string(ctx, -1);
                fprintf(stderr, "%s\n", errmsg);
                duk_rp_exit(ctx, 1);
            }

            if (!mainthr->base)
            {
                fprintf(stderr,"Eventloop error: could not initialize event base\n");
                duk_rp_exit(ctx, 1);
            }

            /* sigint for libevent2: insert a one time event to register a sigint handler *
             * libeven2 otherwise erases our SIGINT and SIGTERM event handler set above   */
            struct event ev_sig;
            event_assign(&ev_sig, mainthr->base, -1,  0, evhandler, NULL);
            struct timeval to={0};
            event_add(&ev_sig, &to);

            /* run things that need to be run before the loop starts */
            run_b4loop_funcs();

            /* start event loop */
            int sent_finalizers=0;
            int nchildren=0;
            do {
                rp_in_main_loop = 1;
                event_base_loop(mainthr->base, 0);
                rp_in_main_loop = 0;
                /* If a JS callback called process.exit() during dispatch,
                   rp_request_exit set rp_exit_pending and loopbreak'd
                   above.  Skip the natural-drain logic and let
                   duk_rp_exit's wait-for-children block (now safely
                   outside event_base_loop) handle worker shutdown.   */
                if (rp_exit_pending) break;
                THRLOCK;
                sent_finalizers=0;
                //printf("ENTER main loop\n");
                // at this point, if children have no active events, they aint gonna get any
                // as main thread is done with all it's events
                sent_finalizers = rp_thread_close_children();
                //printf("END OF LOOP %d children\n", mainthr->nchildren);
                //printf("EXIT main loop with %d children and %s finalizers set\n", mainthr->nchildren, (sent_finalizers?"some":"no"));
                // we restart the main loop in case children insert an event before they are done
                nchildren=mainthr->nchildren;
                THRUNLOCK;
                usleep(50000);//nchildren can change during this sleep - just fyi
            } while (nchildren || sent_finalizers);
            /* Drain any cross-thread triggers that arrived between the
             * last dispatch-return and now (e.g., a worker firing one
             * final event just before its finalizer completed).  */
            if (!rp_exit_pending)
                event_base_loop(mainthr->base, EVLOOP_NONBLOCK);
            //printf("FINAL EXIT main loop with %d children and %s finalizers set\n", mainthr->nchildren, (sent_finalizers?"some":"no"));
        }
    }

    duk_rp_exit(ctx, rp_exit_pending ? rp_exit_code : 0);

    return 0;
}
