/* Copyright (C) 2026 Aaron Flin - All Rights Reserved
   Copyright (C) 2026 Benjamin Flin - All Rights Reserved
 * You may use, distribute or alter this code under the
 * terms of the MIT license
 * see https://opensource.org/licenses/MIT
 */
#include <ctype.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <sys/select.h>
#include <unistd.h>
#include <errno.h>
#include <dirent.h>
#include <utime.h>
#include <pwd.h>
#include <grp.h>
#include <signal.h>
#include <limits.h>
#include <fcntl.h>
#include <poll.h>
#ifdef __linux__
#include <sys/syscall.h>   /* SYS_close_range */
#endif
#include <sys/mman.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/mman.h>
#include <sys/ipc.h>
#include <sys/sem.h>
#include <time.h>
#include <langinfo.h>
#include <locale.h>
#include <wchar.h>
#include <wctype.h>
#include "rp_tz.h"

/* ENODATA is glibc-specific.  linenoise uses it as a sentinel for
   "Ctrl-C on an empty line, no input to deliver" — and defines a
   compat value (8088) on platforms without it (see linenoise.c).
   Mirror that here so the rampart side recognizes the same sentinel
   from `linenoise()`'s errno when reading replies. */
#ifndef ENODATA
#define ENODATA 8088
#endif

//getTotalMem, getFreeMem, uptime, getCpuInfo, setMaxMem
#ifdef __APPLE__
#include <mach/mach.h>
#include <mach/mach_host.h>
#include <mach/vm_statistics.h>
#include <mach/processor_info.h>
#include <sys/sysctl.h>
#elif defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__) || defined(__DragonFly__)
#include <sys/sysctl.h>
#include <sys/resource.h>      /* CPUSTATES on the BSDs */
#elif __linux__
#include <sys/sysinfo.h>
#endif

#include "event.h"
#include "event2/thread.h"
#include "rampart.h"
#include "rp_transpile.h"
#include "rp_zip.h"
#include "../linenoise.h"
#include "../core/module.h"
#include "../../extern/utf8proc/utf8proc.h"
#include "../../extern/tree-sitter/minify.h"

char modules_dir[PATH_MAX];
/*
    defined in main program here
    used here and in server module
*/

pthread_mutex_t loglock;
pthread_mutex_t errlock;
pthread_mutex_t pflock;
pthread_mutex_t pflock_err;
/* SIGCHLD disposition is process-wide.  Modules (sql, python) want SIG_IGN
 * so their helpers are auto-reaped; exec() needs SIG_DFL while it waits on
 * a child.  The lock guards only the count of waiting execs and the wanted
 * disposition, so concurrent execs overlap.  See duk_rp_exec_raw. */
static pthread_mutex_t exec_sigchld_lock = PTHREAD_MUTEX_INITIALIZER;
static int exec_waiters = 0;
static int sigchld_want_ign = 0;

/* call with exec_sigchld_lock held */
static void sigchld_apply(void)
{
    struct sigaction sa;

    memset(&sa, 0, sizeof(sa));
    sigemptyset(&sa.sa_mask);
    sa.sa_handler = (exec_waiters == 0 && sigchld_want_ign) ? SIG_IGN : SIG_DFL;
    sigaction(SIGCHLD, &sa, NULL);
}

void rp_sigchld_ignore(void)
{
    pthread_mutex_lock(&exec_sigchld_lock);
    sigchld_want_ign = 1;
    sigchld_apply();
    pthread_mutex_unlock(&exec_sigchld_lock);
}

static void exec_wait_begin(void)
{
    pthread_mutex_lock(&exec_sigchld_lock);
    if (exec_waiters++ == 0)
        sigchld_apply();
    pthread_mutex_unlock(&exec_sigchld_lock);
}

/* last waiter out restores SIG_IGN if wanted (Linux then reaps any
 * helper zombies left during the window) */
static void exec_wait_end(void)
{
    pthread_mutex_lock(&exec_sigchld_lock);
    if (--exec_waiters == 0)
        sigchld_apply();
    pthread_mutex_unlock(&exec_sigchld_lock);
}
FILE *access_fh;
FILE *error_fh;
int rp_print_simplified_errors=0;
int rp_print_error_lines=0;

/* Close-on-exec pipes -- see the long comment at rp_pipe() in rampart.h.
   Keeps pipes from leaking into unrelated subprocesses spawned by other
   threads (which once left exec() blocked in read() forever, waiting for
   an EOF a long-lived sql_helper was holding open). */
int rp_pipe_cloexec(int *fds)
{
#if defined(O_CLOEXEC) && (defined(__linux__) || defined(__FreeBSD__) || \
                           defined(__NetBSD__) || defined(__OpenBSD__))
    /* atomic: no window in which another thread's fork+exec could
       inherit a not-yet-flagged fd */
    return pipe2(fds, O_CLOEXEC);
#else
    {   /* macOS and anything without pipe2(): flag both ends right after */
        int r = pipe(fds), i;
        if (r == -1) return -1;
        for (i = 0; i < 2; i++)
        {
            int fl = fcntl(fds[i], F_GETFD);
            if (fl != -1) (void)fcntl(fds[i], F_SETFD, fl | FD_CLOEXEC);
        }
        return 0;
    }
#endif
}

/* Undo it for ONE fd, in the child between fork() and exec(), when the
   exec'd program is handed that fd by number. */
void rp_fd_keep_on_exec(int fd)
{
    int fl = fcntl(fd, F_GETFD);
    if (fl != -1) (void)fcntl(fd, F_SETFD, fl & ~FD_CLOEXEC);
}

//static int z_format_broken=0; // set if strftime %z is not correct (macos)

static time_t system_standard_time_offset=0;

// our local after it was set in initialization way below
static char locale_as_set[256];

#ifdef __APPLE__

//forkpty
#include <util.h>
#include <sys/ioctl.h>
// execvpe polyfill
int execvpe(const char *program, char **argv, char **envp)
{
    char **saved = environ;
    int rc;
    environ = envp;
    rc = execvp(program, argv);
    environ = saved;
    return rc;
}

#elif defined(__FreeBSD__)

#include <sys/ioctl.h>
#include <libutil.h>
// execvpe polyfill — only needed before FreeBSD 14
#if __FreeBSD_version < 1400000
int execvpe(const char *program, char **argv, char **envp)
{
    char **saved = environ;
    int rc;
    environ = envp;
    rc = execvp(program, argv);
    environ = saved;
    return rc;
}
#endif

#else // linux

//forkpty
#include <pty.h>
//also requires -lutil

#endif

static char *rp_types[RP_NTYPES] = {
    "String", "Array", "Nan", "Number",
    "Function", "Boolean", "Buffer", "Null",
    "Undefined", "Symbol", "Date", "Object",
    "Filehandle", "Vector",
    "Unknown"
};

int rp_gettype(duk_context *ctx, duk_idx_t idx)
{
    /* Symbol.iterator is also a string. */
    if (duk_is_symbol(ctx, idx))
        return RP_TYPE_SYMBOL;
    else if (duk_is_string(ctx, idx))
        return RP_TYPE_STRING;
    else if (duk_is_array(ctx, idx))
        return RP_TYPE_ARRAY;
    else if (duk_is_nan(ctx, idx))
        return RP_TYPE_NAN;
    else if (duk_is_number(ctx, idx))
        return RP_TYPE_NUMBER;
    else if (duk_is_function(ctx, idx))
        return RP_TYPE_FUNCTION;
    else if (duk_is_boolean(ctx, idx))
        return RP_TYPE_BOOLEAN;
    else if (duk_is_buffer_data(ctx, idx))
        return RP_TYPE_BUFFER;
    else if (duk_is_null(ctx, idx))
        return RP_TYPE_NULL;
    else if (duk_is_undefined(ctx, idx))
        return RP_TYPE_UNDEFINED;
    else if (duk_is_object(ctx, idx))
    {
        if(duk_has_prop_string(ctx, idx, "getMilliseconds") && duk_has_prop_string(ctx, idx, "getUTCDay") )
            return RP_TYPE_DATE;
        else if(duk_has_prop_string(ctx, idx, DUK_HIDDEN_SYMBOL("rp_is_fh")))
            return RP_TYPE_FILEHANDLE;
        else if(duk_has_prop_string(ctx, idx, DUK_HIDDEN_SYMBOL("rpvec")))
            return RP_TYPE_VECTOR;
        else /* function, array and date are also objects, so do this last */
           return RP_TYPE_OBJECT;
    }

    return RP_TYPE_UNKNOWN;
}


/* utility function for rampart object:
      var buf=rampart.utils.StringToBuffer(val); //fixed if string, same type if already buffer
        or
      var buf=rampart.utils.StringToBuffer(val,"[dynamic|fixed]"); //always converted to type
*/
#define BUFREADSZ 4096
#define HOMESUBDIR "/.rampart/"

/* **************************************************
   A compact way to format errors and a standard way
   to print errors from pcall()s.
   Can optionally print offending lines as well.
   ************************************************** */

// get a line or range of lines from a file
duk_ret_t rp_get_line(duk_context *ctx, const char *filename, int line_number, int nlines)
{

    FILE *file = rp_fopen(filename, "r");
    int start,end;
    duk_uarridx_t alen=0;

    if(nlines<0)nlines=0;

    start = line_number - nlines;
    end = line_number + nlines;

    if (file == NULL)
    {
        duk_push_undefined(ctx);
        return 0;
    }

    char *line = NULL;
    size_t len = 0;
    ssize_t read;
    int current_line = 1;

    if(nlines)
    {
        duk_push_array(ctx);
        while (start < 1)
        {
            duk_push_undefined(ctx);
            duk_put_prop_index(ctx, -2, alen);
            alen++;
            start++;
        }
    }
    while ((read = getline(&line, &len, file)) != -1)
    {
        if (current_line >= start)
        {
            int lci = strlen(line)-1;
            if(line[lci]=='\n')
                line[lci]='\0';
            duk_push_string(ctx, line);
            if(nlines)
                duk_put_prop_index(ctx, -2, alen++);
            free(line);
            line=NULL;
            if(!nlines)
            {
                // bug fix: close file before early return when nlines==0 - 2026-02-27
                rp_fclose(file);
                return 1;
            }
        }

        if (current_line == end )
        {
            break;
        }
        current_line++;
    }

    rp_fclose(file);

    if (line)
        free(line);

    if(nlines)
    {
        while(current_line < end)
        {
            duk_push_undefined(ctx);
            duk_put_prop_index(ctx, -2, alen);
            alen++;
            current_line++;
        }
        return 1;
    }

    // If we reached here, no lines were in range

    duk_push_undefined(ctx);
    return 0;
}

typedef struct {
    char *filename;
    char *funcname;
    int   line;
    int   type;
    int   is_c;
} rp_stack_entry;

typedef struct {
    rp_stack_entry **entries;
    char            *msg;
    int              nentries;
} rp_stack;

static void free_rp_stack_entry(rp_stack_entry *s)
{
    free(s->filename);
    free(s->funcname);
    free(s);
}

rp_stack * free_rp_stack(rp_stack *ss)
{
    int i=0;
    rp_stack_entry *s;

    if(!ss)
        return ss;

    for(;i<ss->nentries;i++)
    {
        s=ss->entries[i];
        free_rp_stack_entry(s);
    }
    free(ss->entries);
    free(ss->msg);
    free(ss);
    return NULL;
}

rp_stack *parse_stack_string_lines(rp_stack *stack, const char *s)
{
    const char *fn=NULL, *f=NULL;
    char *p;
    int fnl=0, fl=0, nl=1, line=0, t=-1;

    while(1)
    {
        if(nl)
        {
            // if we got "\n\0"
            const char *startline;

            if(*s=='\0')
                break;

            //"\n    at "
            p=strstr(s,"  at ");
            if(p)
            {
                s=p+5;
            }
            else
            {
                return NULL;
            }
            startline=s;
            f=s;
            //"myfunc"
            while(*s!='\0' && *s!=' ' && *s!='\n')s++;
            if(*s=='\n')
            {
                //no funcname, that was the file and line number without ()
                // do the whole line here
                fl=-1; //flag that this is malloced already
                f=strdup("[anon]");
                s--;
                while(isdigit(*s))s--;
                s++;
                line = strtol(s,NULL,10);
                s--;
                fn=startline;
                fnl=s-startline;
                while(*s && *s!='\n') s++;
                s--; //get the '\n' below
            }
            else //success
                fl=s-f;
            nl=0;
        }
        else
        {
            switch(*s)
            {
                case '(':
                    line=0;
                    s++;
                    // skip empty file/line entry
                    if(*s==')')
                    {
                        while(*s && *s!='\n') s++;

                        if(*s=='\0')
                            goto end;

                        nl=1;
                    }
                    else
                    {
                        fn=s;
                        /* a Windows drive letter ("C:/x.js:12") is not the
                           ':' before the line number */
                        if(isalpha((unsigned char)s[0]) && s[1]==':' && (s[2]=='/' || s[2]=='\\'))
                            s+=2;
                        while(*s && *s!=':' && *s!=')')  s++;
                        if(*s=='\0')
                            goto end;
                        fnl=s-fn;
                        if(*s==':')
                        {
                            s++;
                            line = strtol(s,&p,10);
                            s=(const char*)p;
                            s++;
                        }
                        while(*s && *s!=' ' && *s!='\n') s++;
                        if(*s=='\n')
                            continue;
                        s++;
                        t=0;
                        p=(char*)s;
                        while(t<8 && *p!='\0') p++,t++;
                        if(*p=='\0')
                            goto end;
                        if(t==8)
                        {
                            if(!strncmp("strict p", s, 8))
                                t=2;
                            if(!strncmp("prevents", s, 8))
                                t=1;
                            else if(!strncmp("internal", s, 8))
                                t=0;
                        }
                        else
                            t=-1;
                    }
                    break;
                case '\0':
                    nl=-1;
                    //fall through
                case '\n':
                {
                    char *fntemp;
                    rp_stack_entry *e;
                    int l;

                    if(*s=='\n') nl=1;
                    REMALLOC(stack->entries, sizeof(rp_stack_entry*) * (stack->nentries+1));
                    stack->entries[stack->nentries]=NULL;
                    REMALLOC(stack->entries[stack->nentries], sizeof(rp_stack_entry));
                    e=stack->entries[stack->nentries];
                    stack->nentries++;

                    fntemp = strndup(fn,fnl);
                    p=strstr(fntemp, "babel.js");
                    if(p)
                    {
                        p[0]='j';p[1]='s';p[2]='\0';
                        if (rp_access(fntemp, F_OK) == 0)
                        {
                            fn=fntemp;
                        }
                        else
                        {
                            free(fntemp);
                            fn=strndup(fn,fnl);
                        }
                    }
                    else
                        fn=fntemp;

                    l=strlen(fn);
                    if(fn[l-2]=='.' && fn[l-1]=='c')
                        e->is_c=1;
                    else
                        e->is_c=0;
                    e->filename=(char*)fn;
                    if(fl==-1)
                        e->funcname=(char*)f;
                    else
                        e->funcname=strndup(f,fl);
                    e->type=t;
                    e->line=line;
                    if(!e->line || !strlen(e->filename) || !strlen(e->funcname))
                        return NULL;
                    break;
                }
            }
        }

        if(nl == -1)
            break;
        s++;
    }
    end:
    return stack;
}

// parse error.stack into an object
// that is useful for compacting the output.
static rp_stack *parse_stack_string(const char *s, const char *msg)
{
    rp_stack *stack=NULL, *tstack=NULL;
    char *p;
    int msglen;

    REMALLOC(stack, sizeof(rp_stack));
    stack->nentries=0;
    stack->entries=NULL;
    stack->msg=NULL;

    p=(char*)s;
    if(!msg)
    {
        // best we can do is get first line
        while(*s!='\n'&& *s!='\0')s++;
        if(*s!='\n')
            return stack;
        msglen = s-p;
    }
    else
    {
        char *p2=(char*)msg;

        // msg MAY contains the first "    at func(file:line)" line
        while(*p2)p2++;// go to end
        if(p2>msg)
            p2--; //should now be at '\n'
        if(p2>msg && *p2=='\n') p2--;
        while(p2>msg && *p2 != '\n') p2--;
        if(*p2=='\n' && strstr(p2,"    at "))
            msglen=p2-msg;
        else
            msglen=strlen(msg);

        // add space for the initial "Error: " that is not in e.message
        p2=p;
        while(*p2!=' ' && *p2) p2++,msglen++;
        while(*p2==' ') p2++,msglen++;
        s+=msglen;
    }

    stack->msg=strndup(p,msglen);
    s++;

    tstack=parse_stack_string_lines(stack,s);
    if(!tstack)
        return free_rp_stack(stack);

    return tstack;
}

// main function that takes an error object and gives a newly formatted string
// if lines == 0, no text from file is printed.
// if rampart.utils.errorConfig({lines:0, simple:false}); -
//    then just return the duktape version of "stack"
static void rp_push_formatted_error(duk_context *ctx, duk_idx_t eidx, int nlines)
{
    // bug fix: init fn to "" (not NULL) to prevent NULL deref in .c suffix check below - 2026-02-27
    const char *fn="";
    char *stack=NULL;
    int ln=-1, i=0;
    rp_stack *ss=NULL;
    rp_stack_entry *e;

    // here nlines is changed to the number of lines before and after target line, or -1 for don't print
    if(nlines < 1)
        nlines=-1;
    else
        nlines = nlines/2; //if nlines was not odd will print nlines + 1 so that target is always in middle

    duk_get_prop_string(ctx, eidx, "stack"); //existence already checked

    if(nlines==-1 && !rp_print_simplified_errors) //we are making no transformations
    {
        return;
    }

    if( nlines !=-1 || rp_print_simplified_errors) //we only need to parse the stack if ...
    {
        stack = strdup(duk_get_string(ctx, -1));

        duk_pop(ctx);

        duk_get_prop_string(ctx, eidx, "message");
        ss=parse_stack_string(stack, duk_get_string(ctx, -1));
        duk_pop(ctx);

        if(ss)
        {

            if(nlines != -1) // if we are printing a file line
            {
                i=0;
                // get the desired filename (not a .c file) and line number
                for(i=0; i<ss->nentries; i++)
                {
                    e=ss->entries[i];
                    if(!e->is_c) //first not *.c
                    {
                        fn=e->filename;
                        ln=e->line;
                        break;
                    }
                }
            }

            // if we want simplified error messages
            if(rp_print_simplified_errors)
            {
                int l=sprintf(stack, "%s\n", ss->msg);
                for(i=0;i<ss->nentries;i++)
                {
                    e=ss->entries[i];
                    if(!e->is_c)
                        l+=sprintf(&stack[l], "    at %s (%s:%d)\n", e->funcname, e->filename, e->line);
                }
                stack[strlen(stack)-1]='\0'; //no new line
            }
        }
        else if(nlines != -1)
        { //we had a parse error somewhere, use properties from error object to get file, line
            // bug fix: use duk_get_lstring with bounds check to prevent NULL deref and out-of-bounds read - 2026-02-27
            duk_size_t l=0;
            if(duk_get_prop_string(ctx, eidx, "fileName"))
                fn=duk_get_lstring(ctx,-1, &l);
            duk_pop(ctx);
            ln=-1;
            // if l==0, no filename — leave ln=-1.
            // if l==1, it's a valid filename that can't be ".c" — set ln.
            // if l>=2, check for ".c" suffix — only set ln if it's not a .c file.
            if(l && (l < 2 || fn[l-2]!='.' || fn[l-1]!='c'))
            {
                if(duk_get_prop_string(ctx, eidx, "lineNumber"))
                    ln = duk_get_int(ctx,-1);
                duk_pop(ctx);
            }
        }

        duk_push_string(ctx, stack);
    }

    // only if we have a filename, line and are requested to print lines from file
    if(fn && ln>-1 && nlines > -1 )
    {
        if(rp_get_line(ctx, fn, ln, nlines))
        {
            // [ ..., stack_string, file_lines ]
            duk_pull(ctx, -2); // [ ..., file_lines, stack string ]
            duk_push_sprintf(ctx, "\n\nFile: %s\n", fn); // [ ..., file_lines, stack string, new format ]
            duk_concat(ctx, 2); // [ ..., file_lines, stack string+new format ]
            duk_pull(ctx, -2); //  [ ..., stack string+new format, file_lines ]

            if(nlines)
            { //an array of lines
                duk_uarridx_t i=0;
                duk_idx_t aidx=duk_normalize_index(ctx, -1);
                int width=1, highest=ln+ nlines + 1;

                while((highest/=10)) width++;

                for (i=0;i<nlines*2+1;i++)
                {
                    duk_get_prop_index(ctx, aidx, i);

                    if(duk_is_undefined(ctx, -1)) //empty lines when at start of file
                        duk_push_string(ctx, "");
                    else if(i == nlines)
                        duk_push_sprintf(ctx, "line %*d: -> |%s\n", width, ln-nlines+i, duk_get_string(ctx,-1));
                    else if (i == nlines*2)
                        duk_push_sprintf(ctx, "line %*d:    |%s", width, ln-nlines+i, duk_get_string(ctx,-1));
                    else
                        duk_push_sprintf(ctx, "line %*d:    |%s\n", width, ln-nlines+i, duk_get_string(ctx,-1));

                    duk_remove(ctx, -2);

                    if(i)
                        duk_concat(ctx, 2);
                }
            }
            else
                duk_push_sprintf(ctx, "line %d -> |%s", ln, duk_get_string(ctx,-1));

            duk_remove(ctx, -2);//the array/string
            duk_concat(ctx, 2); //stack+string+ source lines
        }
        else
        {
            //failed to open file or other error
            duk_pop(ctx);//undefined, stack at -1
        }
    }
    free_rp_stack(ss);
    if(stack)
        free(stack);
}

// push formatted error message, adds to stack, does not remove error object
// error string does not include a terminating newline
const char* rp_push_error(duk_context *ctx, duk_idx_t eidx, char *msg, int nlines)
{
    const char *errmsg;

    eidx = duk_normalize_index(ctx, eidx);


    if (duk_is_error(ctx, eidx) )
    {
        duk_get_prop_string(ctx, eidx, "stack");
        errmsg = duk_get_string(ctx, -1);
        errmsg = duk_push_sprintf(ctx, "%s%s%s", msg?msg:"", msg?"\n  ":"", errmsg);
        duk_remove(ctx, -2);
    }
    else if (duk_is_string(ctx, eidx))
    {
        errmsg = duk_get_string(ctx, eidx);
        errmsg = duk_push_sprintf(ctx, "%s%s%s", msg?msg:"", msg?"\n  ":"", errmsg);
    }
    else
        errmsg = duk_push_sprintf(ctx, "%s%sunknown error", msg?msg:"", msg?"\n  ":"");

    return errmsg;
}

static duk_ret_t rp_error_throw(duk_context *ctx)
{
    if (!duk_is_error(ctx, 0) )
        return 1;

    if(duk_get_prop_string(ctx, 0, "duktape_stack"))
    {
        duk_pop(ctx);
        return 1; //we've been here before
    }
    duk_pop(ctx);

    if(!duk_get_prop_string(ctx, 0, "stack"))
    {
        // afaik this won't happen
        duk_pop(ctx);
        return 1;
    }
    duk_put_prop_string(ctx, 0, "duktape_stack");

    duk_push_string(ctx, "stack");
    rp_push_formatted_error(ctx, 0, rp_print_error_lines);
    duk_def_prop(ctx, 0, DUK_DEFPROP_HAVE_VALUE|DUK_DEFPROP_ATTR_WEC|DUK_DEFPROP_FORCE);
    duk_pull(ctx,0);
    return 1;
}

/* **************************************************
   like duk_put_prop_string but makes it read only
   ************************************************** */

void duk_rp_put_prop_string_ro(duk_context *ctx, duk_idx_t idx, const char *s)
{
    idx = duk_normalize_index(ctx, idx);
    duk_push_string(ctx, s);
    duk_pull(ctx, -2);
    duk_def_prop(ctx, idx,
                 DUK_DEFPROP_HAVE_VALUE | DUK_DEFPROP_SET_ENUMERABLE | DUK_DEFPROP_CLEAR_WRITABLE | DUK_DEFPROP_FORCE);
}

/* **************************************************
   like duk_get_int_default but if string, converts
   string to number with strtol
   ************************************************** */
int duk_rp_get_int_default(duk_context *ctx, duk_idx_t i, int def)
{
    if (duk_is_number(ctx, i))
        return duk_get_int_default(ctx, i, def);
    if (duk_is_string(ctx, i))
    {
        char *end, *s = (char *)duk_get_string(ctx, i);
        int ret = (int)strtol(s, &end, 10);

        if (end == s)
            return (def);
        return (ret);
    }
    return (def);
}

/*  Find file searching standard directories
    check:
    1) if absolute (file starts with '/'), try that first
    2) if in a module, in that module's path (first arg starts with '/')
    3) in scriptPath/file -- NO SUBDIR
    4) in scriptPath/subdir/file
    5) in $HOME/subdir/file or /tmp/subdir/file
    6) in $RAMPART_PATH/subdir/file
    7) in rampart_dir/modules/file -- install dir and subdir
*/

#define nstandard_locs 4

typedef struct {
    char * loc;
    int    subpath;
} standard_locs_t;

#define NO_SUB 0
#define SUB_ONLY 1
#define PLUS_SUB 2

char *home_dir=NULL, homewsub[PATH_MAX], *rampart_path=NULL;

standard_locs_t standard_locs[nstandard_locs]={{0}};

static int have_standard_locs=0;

static void make_standard_locs()
{
    if(have_standard_locs)
        return;


    standard_locs[0].loc=RP_script_path;
    standard_locs[0].subpath=PLUS_SUB;

    /* F27: bounded — a $HOME longer than PATH_MAX would overflow homewsub */
    if(home_dir &&
       (size_t)snprintf(homewsub, sizeof(homewsub), "%s%s", home_dir, HOMESUBDIR) < sizeof(homewsub))
    {
        standard_locs[1].loc=homewsub;
    }
    else
        standard_locs[1].loc=NULL;
    standard_locs[1].subpath=SUB_ONLY;

    standard_locs[2].loc=rampart_path; // env RAMPART_PATH
    standard_locs[2].subpath=NO_SUB;

    standard_locs[3].loc=rampart_dir; //install dir of executable, minus the "/bin"
    standard_locs[3].subpath=PLUS_SUB; // plus_sub here allows running from souce build
                                       // i.e. /usr/local/src/rampart/build/src/rampart
                                       // from another directory/folder

    have_standard_locs=1;
}

/* Subdirectories searched under the "+sub" standard locations when
   resolving a module.  These are what module.c passes to rp_find_path();
   kept here beside standard_locs[] so the diagnostic below cannot drift
   from the search that actually runs. */
static const char *module_subdirs[] = { "modules/", "lib/rampart_modules/" };

/* Append one "\n    <a>[/<b>]" entry, bounded.  Returns the new length. */
static size_t _sp_append(char *buf, size_t sz, size_t l,
                         const char *a, const char *b)
{
    int n;

    if(l >= sz)
        return l;
    if(b)
        n = snprintf(buf + l, sz - l, "\n    %s%s%s",
                     a, (a[strlen(a)-1] == '/') ? "" : "/", b);
    else
        n = snprintf(buf + l, sz - l, "\n    %s", a);
    if(n < 0)
        return l;
    if((size_t)n >= sz - l)
        return sz - 1;      /* truncated */
    return l + (size_t)n;
}

/* Render the module search path, in the order it is actually walked, for
   use in "could not resolve" diagnostics.  `modpath` is the calling
   module's directory (module.path) or NULL at top level.  Returns buf. */
char *rp_module_search_path_str(char *buf, size_t sz, const char *modpath)
{
    size_t l = 0;
    int i, j;

    if(!buf || !sz)
        return buf;
    buf[0] = '\0';

    make_standard_locs();

    /* An absolute vararg (the caller's own directory) is checked before
       the standard locations -- see rp_find_path_vari(). */
    if(modpath && RP_IS_ABS_PATH(modpath))
        l = _sp_append(buf, sz, l, modpath, NULL);

    for(i=0; i<nstandard_locs; i++)
    {
        const char *loc = standard_locs[i].loc;

        if(!loc || !*loc)
            continue;

        if(standard_locs[i].subpath==NO_SUB || standard_locs[i].subpath==PLUS_SUB)
            l = _sp_append(buf, sz, l, loc, NULL);

        if(standard_locs[i].subpath==NO_SUB)
            continue;

        for(j=0; j<(int)(sizeof(module_subdirs)/sizeof(module_subdirs[0])); j++)
            l = _sp_append(buf, sz, l, loc, module_subdirs[j]);
    }

    return buf;
}

/* Point rampart at a different home directory at runtime.
 *
 * home_dir is captured once from $HOME at startup, but setuid() does NOT
 * change the environment: a server started as root and switched to an
 * unprivileged user would keep root's $HOME, so ~/.rampart lookups (module
 * search path, rampart-models' model store, etc.) would resolve to
 * /root/.rampart -- unreadable/unwritable for the user actually running.
 * rampart-server calls this right after dropping privileges.
 *
 * Sets $HOME too, so getenv("HOME") (utils.homedir(), scripts, child
 * processes) agrees, and rebuilds the module search paths that embed it.
 * Call before starting threads.  Returns 0 on success, -1 on bad input. */
int rp_set_home_dir(const char *newhome)
{
    static char home_buf[PATH_MAX];

    if(!newhome || !*newhome || strlen(newhome) >= sizeof(home_buf))
        return -1;

    strcpy(home_buf, newhome);
    home_dir = home_buf;
    setenv("HOME", home_buf, 1);

    /* recompute standard_locs[1] (== homewsub == $HOME + HOMESUBDIR) */
    have_standard_locs=0;
    make_standard_locs();

    return 0;
}

//#define rp_find_path(file, ...) rp_find_path_vari(file, __VA_ARGS__, NULL) - in rampart.h
//when using rp_find_path, the list is terminated with a null
RPPATH rp_find_path_vari(char *file, ...)
{
    int i=0;
    va_list args;
    RPPATH ret={{0}};
    char *arg=NULL, path[PATH_MAX];
    struct stat sb;
#ifdef __CYGWIN__
    char _cyg_convpath[PATH_MAX];
#endif

    //printf("looking for %s in paths\n", file);

    if(!file) return ret;
    //int n=1;

    if(file[0]=='.' && file[1] == '/')
    {
        file++;
        while( *file == '/') file++; // in case of ".//file.js"
    }
    if(RP_IS_ABS_PATH(file))
    {
        //printf("0: checking %s\n", file);
        /* disk-only search; the zip namespace is searched separately */
        if (stat(file, &sb) != -1)
        {
            ret.stat=sb;
            if(!realpath(file,ret.path))
                snprintf(ret.path, sizeof(ret.path), "%s", file); /* F26: bounded */
#ifdef __CYGWIN__
            else if(rp_cygwin_to_posixpath(ret.path, _cyg_convpath, sizeof(_cyg_convpath)))
                strcpy(ret.path, _cyg_convpath);
#endif
        }
        //go no further even if not found.
        return ret;
    }

    make_standard_locs();

    // normaly all args are relative subdirs
    // if we have an absolute one (like a module.path), check there first
    va_start(args, file);
    while((arg=va_arg(args, char *)))
    {
        if(arg && RP_IS_ABS_PATH(arg))
        {
            /* F26: bounded join; skip this candidate if it would overflow path[] */
            if (snprintf(path, sizeof(path), "%s/%s", arg, file) < (int)sizeof(path) &&
                stat(path, &sb) != -1)
            {
                ret.stat=sb;
                if(!realpath(path,ret.path))
                    snprintf(ret.path, sizeof(ret.path), "%s", file); /* F26: bounded */
#ifdef __CYGWIN__
                else if(rp_cygwin_to_posixpath(ret.path, _cyg_convpath, sizeof(_cyg_convpath)))
                    strcpy(ret.path, _cyg_convpath);
#endif
                return ret;
            }
        }
    }
    va_end(args);

    for(i=0;i<nstandard_locs; i++)
    {
        if(standard_locs[i].loc==NULL)
            continue;

        // check /standard_loc/file
        if(standard_locs[i].subpath==NO_SUB || standard_locs[i].subpath==PLUS_SUB)
        {
            /* F26: bounded join */
            if (snprintf(path, sizeof(path), "%s/%s", standard_locs[i].loc, file) < (int)sizeof(path) &&
                stat(path, &sb) != -1)
            {
                ret.stat=sb;
                if(!realpath(path,ret.path))
                    snprintf(ret.path, sizeof(ret.path), "%s", file); /* F26: bounded */
#ifdef __CYGWIN__
                else if(rp_cygwin_to_posixpath(ret.path, _cyg_convpath, sizeof(_cyg_convpath)))
                    strcpy(ret.path, _cyg_convpath);
#endif
                return ret;
            }
        }

        if(standard_locs[i].subpath==NO_SUB)
            continue;

        //PLUS_SUB && SUB_ONLY
        va_start(args, file);
        // check /standard_loc/subpath1/file, /standard_loc/subpath2/file, ..

        while((arg=va_arg(args, char *)))
        {
            if(*arg != '/') //relative paths
            {
                /* F26: bounded join (replaces the never-implemented "check length here") */
                int _plen;
                if(arg[strlen(arg)-1] != '/')
                    _plen = snprintf(path, sizeof(path), "%s/%s/%s", standard_locs[i].loc, arg, file);
                else
                    _plen = snprintf(path, sizeof(path), "%s/%s%s", standard_locs[i].loc, arg, file);

                if (_plen < (int)sizeof(path) && stat(path, &sb) != -1)
                {
                    ret.stat=sb;
                    if(!realpath(path,ret.path))
                        snprintf(ret.path, sizeof(ret.path), "%s", file); /* F26: bounded */
#ifdef __CYGWIN__
                    else if(rp_cygwin_to_posixpath(ret.path, _cyg_convpath, sizeof(_cyg_convpath)))
                        strcpy(ret.path, _cyg_convpath);
#endif
                    return ret;
                }
            }
        }
    }

    //not found
    ret.path[0]='\0';
    return ret;
}

/* Same shape as rp_find_path_vari, but searches the appended-zip namespace
   instead of the filesystem.  Returns RPPATH with path = ":zip:/<entry>" on
   hit, or empty path on miss.  Caller should consult rp_has_zip_payload
   before calling -- this function is a no-op when no zip is present.
   Variadic args:
     - relative subpaths (e.g. "modules/")           -> try "<sub>/<file>" in zip
     - args starting with ":zip:/<dir>"              -> try "<dir>/<file>" in zip
     - absolute disk paths (starting with "/")       -> skipped
   .so entries in the zip are skipped (native modules can't be dlopen'd from
   a buffer; resolve falls through to disk for those). */
RPPATH rp_find_path_zip_vari(char *file, ...)
{
    RPPATH ret={{0}};
    va_list args;
    char *arg, path[PATH_MAX];
    char *f;
    const rp_zip_entry *e = NULL;

    if (!file || !rp_has_zip_payload) return ret;
    if (rp_zip_init() != 0) return ret;

    /* strip "./" prefix the same way rp_find_path_vari does */
    f = file;
    if (f[0]=='.' && f[1]=='/')
    {
        f++;
        while (*f == '/') f++;
    }
    /* absolute disk paths are not zip-relative */
    if (RP_IS_ABS_PATH(f)) return ret;

    /* :zip:/ prefix on `file` itself = already-absolute zip path.  Strip
       the prefix and try direct lookup; do not fall through to variadic
       subpath search (the path already includes its location). */
    if (strncmp(f, ":zip:/", 6) == 0)
    {
        e = rp_zip_resolve(f + 6);
        if (e) goto found;
        return ret;
    }

    /* 1) try the bare name */
    e = rp_zip_resolve(f);

    /* 2) try each variadic subpath (zip-relative or :zip:/-prefixed) */
    if (!e)
    {
        va_start(args, file);
        while ((arg = va_arg(args, char *)))
        {
            if (!arg || !*arg) continue;
            if (RP_IS_ABS_PATH(arg)) continue; /* absolute disk path -- not zip */

            if (strncmp(arg, ":zip:/", 6) == 0)
            {
                const char *zsub = arg + 6;
                if (*zsub)
                    snprintf(path, PATH_MAX, "%s%s%s", zsub,
                             zsub[strlen(zsub)-1]=='/' ? "" : "/", f);
                else
                    snprintf(path, PATH_MAX, "%s", f);
            }
            else
            {
                snprintf(path, PATH_MAX, "%s%s%s", arg,
                         arg[strlen(arg)-1]=='/' ? "" : "/", f);
            }
            e = rp_zip_resolve(path);
            if (e) break;
        }
        va_end(args);
    }

    /* 3) try RP_script_path if it points at a zip subdir.  The disk
       resolver does the equivalent via standard_locs[0]; this gives
       top-level zip-loaded scripts a script-relative search root for
       things like require("./helper") when the script lives in a
       subdirectory of the zip. */
    if (!e && RP_script_path && strncmp(RP_script_path, ":zip:/", 6) == 0)
    {
        const char *zsub = RP_script_path + 6;
        if (*zsub)
            snprintf(path, PATH_MAX, "%s%s%s", zsub,
                     zsub[strlen(zsub)-1]=='/' ? "" : "/", f);
        else
            snprintf(path, PATH_MAX, "%s", f);
        e = rp_zip_resolve(path);
    }

    if (!e) return ret;
    found:

    /* a directory's own entry ("dir/") is not a file to load */
    if (e->name_len && e->name[e->name_len - 1] == '/') return ret;

    /* synthesize an RPPATH the rest of the loader will be happy with.
       .so entries are handled by load_so_module: extracted to /tmp,
       dlopen'd, unlinked immediately. */
    if (e->name_len + 6 + 1 > PATH_MAX) return ret;
    memcpy(ret.path, ":zip:/", 6);
    memcpy(ret.path + 6, e->name, e->name_len);
    ret.path[6 + e->name_len] = '\0';

    ret.stat.st_mtime = 1;             /* stable, never reload */
    ret.stat.st_mode  = S_IFREG | 0444;
    ret.stat.st_size  = e->uncomp_size;

    return ret;
}

/* rampart.utils.payloadList() -- array of names in the appended zip, or [] */
/* Push a rp_stat()-like attribute object for one zip entry. */
static void rp_push_zip_entry_attrs(duk_context *ctx, const rp_zip_entry *e)
{
    duk_push_object(ctx);

    duk_push_uint(ctx, e->uncomp_size);
    duk_put_prop_string(ctx, -2, "size");
    duk_push_uint(ctx, e->comp_size);
    duk_put_prop_string(ctx, -2, "compressedSize");
    duk_push_uint(ctx, e->method);
    duk_put_prop_string(ctx, -2, "method");
    duk_push_uint(ctx, e->crc32);
    duk_put_prop_string(ctx, -2, "crc32");
    duk_push_uint(ctx, e->mode);
    duk_put_prop_string(ctx, -2, "mode");

    if (e->mtime > 0)
    {
        (void)duk_get_global_string(ctx, "Date");
        duk_push_number(ctx, (double)e->mtime * 1000.0);
        duk_new(ctx, 1);
        duk_put_prop_string(ctx, -2, "mtime");
    }

    duk_push_boolean(ctx, S_ISREG(e->mode));
    duk_put_prop_string(ctx, -2, "isFile");
    duk_push_boolean(ctx, S_ISDIR(e->mode));
    duk_put_prop_string(ctx, -2, "isDirectory");
    duk_push_boolean(ctx, S_ISLNK(e->mode));
    duk_put_prop_string(ctx, -2, "isSymbolicLink");

    char perms[11];
    perms[0] = S_ISDIR(e->mode) ? 'd' : (S_ISLNK(e->mode) ? 'l' : '-');
    perms[1] = (e->mode & S_IRUSR) ? 'r' : '-';
    perms[2] = (e->mode & S_IWUSR) ? 'w' : '-';
    perms[3] = (e->mode & S_ISUID) ? 's' : ((e->mode & S_IXUSR) ? 'x' : '-');
    perms[4] = (e->mode & S_IRGRP) ? 'r' : '-';
    perms[5] = (e->mode & S_IWGRP) ? 'w' : '-';
    perms[6] = (e->mode & S_ISGID) ? 's' : ((e->mode & S_IXGRP) ? 'x' : '-');
    perms[7] = (e->mode & S_IROTH) ? 'r' : '-';
    perms[8] = (e->mode & S_IWOTH) ? 'w' : '-';
    perms[9] = (e->mode & S_ISVTX) ? 't' : ((e->mode & S_IXOTH) ? 'x' : '-');
    perms[10] = '\0';
    duk_push_string(ctx, perms);
    duk_put_prop_string(ctx, -2, "permissions");
}

static duk_ret_t duk_rp_payload_list(duk_context *ctx)
{
    duk_push_object(ctx);
    if (!rp_has_zip_payload || rp_zip_init() != 0)
        return 1;
    size_t n = rp_zip_count();
    char namebuf[PATH_MAX + 1];
    for (size_t i = 0; i < n; i++)
    {
        const rp_zip_entry *e = rp_zip_at(i);
        if (!e) break;
        if (e->name_len >= sizeof(namebuf)) continue;
        memcpy(namebuf, e->name, e->name_len);
        namebuf[e->name_len] = '\0';
        rp_push_zip_entry_attrs(ctx, e);
        duk_put_prop_string(ctx, -2, namebuf);
    }
    return 1;
}

/* Best-effort: apply a zip entry's mode and mtime to a freshly-extracted
   path.  Skip chmod for symlinks (POSIX chmod follows the link).  All
   errors silently swallowed -- we never want metadata fixup to abort a
   bulk extract. */
static void rp_apply_zip_metadata(const char *path, uint32_t mode,
                                  time_t mtime, int is_symlink)
{
    if (!is_symlink && (mode & 07777))
        (void)chmod(path, (mode_t)(mode & 07777));

    if (mtime > 0)
    {
        struct timespec ts[2];
        ts[0].tv_sec = mtime; ts[0].tv_nsec = 0;
        ts[1].tv_sec = mtime; ts[1].tv_nsec = 0;
        (void)utimensat(AT_FDCWD, path, ts,
                        is_symlink ? AT_SYMLINK_NOFOLLOW : 0);
    }
}

/* Reject path traversal: any path segment that is exactly ".." */
static int rp_path_has_dotdot(const char *p)
{
    while (*p)
    {
        const char *seg = p;
        while (*p && *p != '/') p++;
        if (p - seg == 2 && seg[0]=='.' && seg[1]=='.') return 1;
        if (*p) p++;
    }
    return 0;
}

/* rampart.utils.payloadExtract(destPath, [arrayOfFiles])
   Writes zip entries to disk under destPath.  If arrayOfFiles is given,
   only entries whose name equals an element OR begins with "<element>/"
   are extracted (each element first has its leading "./" and trailing "/"
   stripped, so "web_server", "./web_server", "web_server/", "./web_server/"
   all select the same set).  Returns the number of files written.
   Refuses to extract entries whose path contains a ".." segment or starts
   with "/" (zip-slip protection). */
static duk_ret_t duk_rp_payload_extract(duk_context *ctx)
{
    const char *destpath = REQUIRE_UTF8(ctx, 0,
        "payloadExtract: first arg must be a string (destination path)");
    if (!rp_has_zip_payload)
        RP_THROW(ctx, "payloadExtract: this rampart has no zip payload");
    if (rp_zip_init() != 0)
        RP_THROW(ctx, "payloadExtract: zip payload could not be initialized");

    /* Optional filter list -> array of normalized patterns */
    int has_filter = 0;
    char **patterns = NULL;
    size_t n_patterns = 0;
    if (!duk_is_undefined(ctx, 1) && !duk_is_null(ctx, 1))
    {
        if (!duk_is_array(ctx, 1))
            RP_THROW(ctx, "payloadExtract: second arg must be an array of strings or undefined");
        has_filter = 1;
        n_patterns = (size_t)duk_get_length(ctx, 1);
        patterns = (char **)calloc(n_patterns ? n_patterns : 1, sizeof(char *));
        if (!patterns) RP_THROW(ctx, "payloadExtract: out of memory");
        for (size_t i = 0; i < n_patterns; i++)
        {
            duk_get_prop_index(ctx, 1, (duk_uarridx_t)i);
            if (!duk_is_string(ctx, -1))
            {
                for (size_t j = 0; j < i; j++) free(patterns[j]);
                free(patterns);
                RP_THROW(ctx, "payloadExtract: filter[%zu] must be a string", i);
            }
            const char *raw = duk_get_string(ctx, -1);
            if (raw[0]=='.' && raw[1]=='/') raw += 2;
            while (*raw == '/') raw++;
            patterns[i] = strdup(raw);
            size_t l = strlen(patterns[i]);
            while (l > 0 && patterns[i][l-1] == '/') { patterns[i][--l] = '\0'; }
            duk_pop(ctx);
        }
    }

    /* Ensure destination root exists */
    if (rp_mkdir_parent(destpath, 0755) != 0 && errno != EEXIST)
    {
        if (patterns)
        {
            for (size_t i = 0; i < n_patterns; i++) free(patterns[i]);
            free(patterns);
        }
        RP_THROW(ctx, "payloadExtract: could not create '%s': %s",
                 destpath, strerror(errno));
    }

    int n_extracted = 0;
    char ename[PATH_MAX];
    char full[PATH_MAX];

    size_t n = rp_zip_count();
    for (size_t i = 0; i < n; i++)
    {
        const rp_zip_entry *e = rp_zip_at(i);
        if (!e) break;

        /* Filter */
        if (has_filter)
        {
            int matched = 0;
            for (size_t j = 0; j < n_patterns; j++)
            {
                size_t pl = strlen(patterns[j]);
                if (pl == 0) continue;
                if (e->name_len == pl && memcmp(e->name, patterns[j], pl) == 0)
                { matched = 1; break; }
                if (e->name_len > pl && memcmp(e->name, patterns[j], pl) == 0
                    && e->name[pl] == '/')
                { matched = 1; break; }
            }
            if (!matched) continue;
        }

        if (e->name_len >= sizeof(ename)) continue;
        memcpy(ename, e->name, e->name_len);
        ename[e->name_len] = '\0';

        /* zip-slip + absolute path rejection */
        if (ename[0] == '/') continue;
        if (rp_path_has_dotdot(ename)) continue;

        if (snprintf(full, sizeof(full), "%s/%s", destpath, ename) >= (int)sizeof(full))
            continue;

        /* Directory entry (trailing slash) -> mkdir, apply metadata. */
        size_t fl = strlen(full);
        if (fl > 0 && full[fl-1] == '/')
        {
            full[fl-1] = '\0';
            if (rp_mkdir_parent(full, 0755) != 0 && errno != EEXIST)
            {
                /* fail loud */
                if (patterns)
                {
                    for (size_t k = 0; k < n_patterns; k++) free(patterns[k]);
                    free(patterns);
                }
                RP_THROW(ctx, "payloadExtract: mkdir '%s' failed: %s",
                         full, strerror(errno));
            }
            rp_apply_zip_metadata(full, e->mode, e->mtime, 0);
            continue;
        }

        /* Make parent dirs */
        char *slash = strrchr(full, '/');
        if (slash && slash != full)
        {
            *slash = '\0';
            if (rp_mkdir_parent(full, 0755) != 0 && errno != EEXIST)
            {
                if (patterns)
                {
                    for (size_t k = 0; k < n_patterns; k++) free(patterns[k]);
                    free(patterns);
                }
                RP_THROW(ctx, "payloadExtract: mkdir '%s' failed: %s",
                         full, strerror(errno));
            }
            *slash = '/';
        }

        /* Symlink -> entry's content is the link target string. */
        if (S_ISLNK(e->mode))
        {
            unsigned char *tbuf = NULL;
            size_t tlen = 0;
            if (rp_zip_read(e, &tbuf, &tlen) != 0)
            {
                if (patterns)
                {
                    for (size_t k = 0; k < n_patterns; k++) free(patterns[k]);
                    free(patterns);
                }
                RP_THROW(ctx, "payloadExtract: read failed for symlink '%s'", ename);
            }
            (void)unlink(full); /* in case a stale link/file exists */
            int sl = symlink((char *)tbuf, full);
            free(tbuf);
            if (sl != 0)
            {
                if (patterns)
                {
                    for (size_t k = 0; k < n_patterns; k++) free(patterns[k]);
                    free(patterns);
                }
                RP_THROW(ctx, "payloadExtract: symlink '%s' failed: %s",
                         full, strerror(errno));
            }
            rp_apply_zip_metadata(full, e->mode, e->mtime, 1);
            n_extracted++;
            continue;
        }

        /* Read + write file body */
        unsigned char *zbuf = NULL;
        size_t zlen = 0;
        if (rp_zip_read(e, &zbuf, &zlen) != 0)
        {
            if (patterns)
            {
                for (size_t k = 0; k < n_patterns; k++) free(patterns[k]);
                free(patterns);
            }
            RP_THROW(ctx, "payloadExtract: read failed for '%s'", ename);
        }
        FILE *f = rp_fopen(full, "wb");
        if (!f)
        {
            free(zbuf);
            if (patterns)
            {
                for (size_t k = 0; k < n_patterns; k++) free(patterns[k]);
                free(patterns);
            }
            RP_THROW(ctx, "payloadExtract: could not open '%s' for writing: %s",
                     full, strerror(errno));
        }
        size_t wrote = fwrite(zbuf, 1, zlen, f);
        rp_fclose(f);
        free(zbuf);
        if (wrote != zlen)
        {
            unlink(full);
            if (patterns)
            {
                for (size_t k = 0; k < n_patterns; k++) free(patterns[k]);
                free(patterns);
            }
            RP_THROW(ctx, "payloadExtract: short write for '%s'", full);
        }
        rp_apply_zip_metadata(full, e->mode, e->mtime, 0);
        n_extracted++;
    }

    if (patterns)
    {
        for (size_t i = 0; i < n_patterns; i++) free(patterns[i]);
        free(patterns);
    }

    duk_push_int(ctx, n_extracted);
    return 1;
}

/* rampart.utils.payloadGet(path) -- fixed-buffer contents of the named entry.
   Throws if no zip payload, entry missing, or read fails. */
static duk_ret_t duk_rp_payload_get(duk_context *ctx)
{
    const char *path = REQUIRE_UTF8(ctx, 0, "payloadGet: argument must be a string");
    if (!rp_has_zip_payload)
        RP_THROW(ctx, "payloadGet: this rampart has no zip payload");
    if (rp_zip_init() != 0)
        RP_THROW(ctx, "payloadGet: zip payload could not be initialized");
    const rp_zip_entry *e = rp_zip_resolve(path);
    if (!e)
        RP_THROW(ctx, "payloadGet: '%s' not found in payload", path);
    unsigned char *zbuf = NULL;
    size_t zlen = 0;
    if (rp_zip_read(e, &zbuf, &zlen) != 0)
        RP_THROW(ctx, "payloadGet: failed to read '%s'", path);
    void *out = duk_push_fixed_buffer(ctx, (duk_size_t)zlen);
    if (zlen) memcpy(out, zbuf, zlen);
    free(zbuf);
    return 1;
}

/* rampart.utils.payloadOffset() -- byte offset where the appended zip
   begins.  Equal to the size of the bare (zip-free) rampart binary;
   useful for an installer that wants to slice the executable apart. */
static duk_ret_t duk_rp_payload_offset(duk_context *ctx)
{
    if (!rp_has_zip_payload)
        RP_THROW(ctx, "payloadOffset: this rampart has no zip payload");
    if (rp_zip_init() != 0)
        RP_THROW(ctx, "payloadOffset: zip payload could not be initialized");
    off_t off = rp_zip_payload_offset();
    if (off < 0)
        RP_THROW(ctx, "payloadOffset: payload not initialized");
    duk_push_number(ctx, (double)off);
    return 1;
}

/* ============================================================
 * Generic zip utilities -- operate on any zip file on disk.
 * Mirror payloadList / payloadGet / payloadExtract semantics.
 * ============================================================ */

/* rampart.utils.zipList(path) -- array of names in the named zip file.
   Throws if the file can't be opened or isn't a valid zip. */
static duk_ret_t duk_rp_zip_list(duk_context *ctx)
{
    const char *path = REQUIRE_UTF8(ctx, 0,
        "zipList: argument must be a string (zip path)");
    rp_zip_t *z = rp_zip_open(path);
    if (!z)
        RP_THROW(ctx, "zipList: could not open '%s' as a zip archive", path);

    duk_push_object(ctx);
    size_t n = rp_zip_h_count(z);
    char namebuf[PATH_MAX + 1];
    for (size_t i = 0; i < n; i++)
    {
        const rp_zip_entry *e = rp_zip_h_at(z, i);
        if (!e) break;
        if (e->name_len >= sizeof(namebuf)) continue;
        memcpy(namebuf, e->name, e->name_len);
        namebuf[e->name_len] = '\0';
        rp_push_zip_entry_attrs(ctx, e);
        duk_put_prop_string(ctx, -2, namebuf);
    }
    rp_zip_close(z);
    return 1;
}

/* rampart.utils.zipGet(path, entryName) -- fixed buffer of the named entry.
   Throws on bad zip / missing entry / unsupported method. */
static duk_ret_t duk_rp_zip_get(duk_context *ctx)
{
    const char *path = REQUIRE_UTF8(ctx, 0,
        "zipGet: first arg must be a string (zip path)");
    const char *fn = REQUIRE_UTF8(ctx, 1,
        "zipGet: second arg must be a string (entry name)");

    rp_zip_t *z = rp_zip_open(path);
    if (!z)
        RP_THROW(ctx, "zipGet: could not open '%s' as a zip archive", path);

    const rp_zip_entry *e = rp_zip_h_resolve(z, fn);
    if (!e)
    {
        rp_zip_close(z);
        RP_THROW(ctx, "zipGet: '%s' not found in '%s'", fn, path);
    }

    unsigned char *zbuf = NULL;
    size_t zlen = 0;
    if (rp_zip_h_read(z, e, &zbuf, &zlen) != 0)
    {
        rp_zip_close(z);
        RP_THROW(ctx, "zipGet: failed to read '%s' from '%s'", fn, path);
    }

    void *out = duk_push_fixed_buffer(ctx, (duk_size_t)zlen);
    if (zlen) memcpy(out, zbuf, zlen);
    free(zbuf);
    rp_zip_close(z);
    return 1;
}

/* rampart.utils.zipExtract(path, destPath [, arrayOfFiles])
   Same filter normalization rules as payloadExtract.  Returns the number
   of files written. */
static duk_ret_t duk_rp_zip_extract(duk_context *ctx)
{
    const char *path = REQUIRE_UTF8(ctx, 0,
        "zipExtract: first arg must be a string (zip path)");
    const char *destpath = REQUIRE_UTF8(ctx, 1,
        "zipExtract: second arg must be a string (destination path)");

    rp_zip_t *z = rp_zip_open(path);
    if (!z)
        RP_THROW(ctx, "zipExtract: could not open '%s' as a zip archive", path);

    /* Optional filter list -> array of normalized patterns */
    int has_filter = 0;
    char **patterns = NULL;
    size_t n_patterns = 0;
    if (!duk_is_undefined(ctx, 2) && !duk_is_null(ctx, 2))
    {
        if (!duk_is_array(ctx, 2))
        {
            rp_zip_close(z);
            RP_THROW(ctx, "zipExtract: third arg must be an array of strings or undefined");
        }
        has_filter = 1;
        n_patterns = (size_t)duk_get_length(ctx, 2);
        patterns = (char **)calloc(n_patterns ? n_patterns : 1, sizeof(char *));
        if (!patterns) { rp_zip_close(z); RP_THROW(ctx, "zipExtract: out of memory"); }
        for (size_t i = 0; i < n_patterns; i++)
        {
            duk_get_prop_index(ctx, 2, (duk_uarridx_t)i);
            if (!duk_is_string(ctx, -1))
            {
                for (size_t j = 0; j < i; j++) free(patterns[j]);
                free(patterns);
                rp_zip_close(z);
                RP_THROW(ctx, "zipExtract: filter[%zu] must be a string", i);
            }
            const char *raw = duk_get_string(ctx, -1);
            if (raw[0]=='.' && raw[1]=='/') raw += 2;
            while (*raw == '/') raw++;
            patterns[i] = strdup(raw);
            size_t l = strlen(patterns[i]);
            while (l > 0 && patterns[i][l-1] == '/') { patterns[i][--l] = '\0'; }
            duk_pop(ctx);
        }
    }

    if (rp_mkdir_parent(destpath, 0755) != 0 && errno != EEXIST)
    {
        if (patterns)
        {
            for (size_t i = 0; i < n_patterns; i++) free(patterns[i]);
            free(patterns);
        }
        rp_zip_close(z);
        RP_THROW(ctx, "zipExtract: could not create '%s': %s",
                 destpath, strerror(errno));
    }

    int n_extracted = 0;
    char ename[PATH_MAX];
    char full[PATH_MAX];

    size_t n = rp_zip_h_count(z);
    for (size_t i = 0; i < n; i++)
    {
        const rp_zip_entry *e = rp_zip_h_at(z, i);
        if (!e) break;

        if (has_filter)
        {
            int matched = 0;
            for (size_t j = 0; j < n_patterns; j++)
            {
                size_t pl = strlen(patterns[j]);
                if (pl == 0) continue;
                if (e->name_len == pl && memcmp(e->name, patterns[j], pl) == 0)
                { matched = 1; break; }
                if (e->name_len > pl && memcmp(e->name, patterns[j], pl) == 0
                    && e->name[pl] == '/')
                { matched = 1; break; }
            }
            if (!matched) continue;
        }

        if (e->name_len >= sizeof(ename)) continue;
        memcpy(ename, e->name, e->name_len);
        ename[e->name_len] = '\0';

        if (ename[0] == '/') continue;
        if (rp_path_has_dotdot(ename)) continue;

        if (snprintf(full, sizeof(full), "%s/%s", destpath, ename) >= (int)sizeof(full))
            continue;

        size_t fl = strlen(full);
        if (fl > 0 && full[fl-1] == '/')
        {
            full[fl-1] = '\0';
            if (rp_mkdir_parent(full, 0755) != 0 && errno != EEXIST)
            {
                if (patterns) { for (size_t k = 0; k < n_patterns; k++) free(patterns[k]); free(patterns); }
                rp_zip_close(z);
                RP_THROW(ctx, "zipExtract: mkdir '%s' failed: %s", full, strerror(errno));
            }
            rp_apply_zip_metadata(full, e->mode, e->mtime, 0);
            continue;
        }

        char *slash = strrchr(full, '/');
        if (slash && slash != full)
        {
            *slash = '\0';
            if (rp_mkdir_parent(full, 0755) != 0 && errno != EEXIST)
            {
                if (patterns) { for (size_t k = 0; k < n_patterns; k++) free(patterns[k]); free(patterns); }
                rp_zip_close(z);
                RP_THROW(ctx, "zipExtract: mkdir '%s' failed: %s", full, strerror(errno));
            }
            *slash = '/';
        }

        /* Symlink: entry's content is the target string. */
        if (S_ISLNK(e->mode))
        {
            unsigned char *tbuf = NULL;
            size_t tlen = 0;
            if (rp_zip_h_read(z, e, &tbuf, &tlen) != 0)
            {
                if (patterns) { for (size_t k = 0; k < n_patterns; k++) free(patterns[k]); free(patterns); }
                rp_zip_close(z);
                RP_THROW(ctx, "zipExtract: read failed for symlink '%s'", ename);
            }
            (void)unlink(full);
            int sl = symlink((char *)tbuf, full);
            free(tbuf);
            if (sl != 0)
            {
                if (patterns) { for (size_t k = 0; k < n_patterns; k++) free(patterns[k]); free(patterns); }
                rp_zip_close(z);
                RP_THROW(ctx, "zipExtract: symlink '%s' failed: %s", full, strerror(errno));
            }
            rp_apply_zip_metadata(full, e->mode, e->mtime, 1);
            n_extracted++;
            continue;
        }

        unsigned char *zbuf = NULL;
        size_t zlen = 0;
        if (rp_zip_h_read(z, e, &zbuf, &zlen) != 0)
        {
            if (patterns) { for (size_t k = 0; k < n_patterns; k++) free(patterns[k]); free(patterns); }
            rp_zip_close(z);
            RP_THROW(ctx, "zipExtract: read failed for '%s'", ename);
        }
        FILE *f = rp_fopen(full, "wb");
        if (!f)
        {
            free(zbuf);
            if (patterns) { for (size_t k = 0; k < n_patterns; k++) free(patterns[k]); free(patterns); }
            rp_zip_close(z);
            RP_THROW(ctx, "zipExtract: could not open '%s' for writing: %s",
                     full, strerror(errno));
        }
        size_t wrote = fwrite(zbuf, 1, zlen, f);
        rp_fclose(f);
        free(zbuf);
        if (wrote != zlen)
        {
            unlink(full);
            if (patterns) { for (size_t k = 0; k < n_patterns; k++) free(patterns[k]); free(patterns); }
            rp_zip_close(z);
            RP_THROW(ctx, "zipExtract: short write for '%s'", full);
        }
        rp_apply_zip_metadata(full, e->mode, e->mtime, 0);
        n_extracted++;
    }

    if (patterns)
    {
        for (size_t i = 0; i < n_patterns; i++) free(patterns[i]);
        free(patterns);
    }
    rp_zip_close(z);

    duk_push_int(ctx, n_extracted);
    return 1;
}

int rp_mkdir_parent(const char *path, mode_t mode)
{
    char _path[PATH_MAX], *p;
    mode_t old_umask;
    struct stat sb;

    if (!path || !*path)
    {
        errno = ENOENT;
        return -1;
    }
    if (strlen(path) >= sizeof(_path))
    {
        errno = ENAMETOOLONG;
        return -1;
    }
    old_umask=umask(0);
    errno=0;
    strcpy(_path, path);

    /* Move through the path string to recurisvely create directories */
    for (p = _path + 1; *p; p++)
    {
#ifdef _WIN32
        /* either separator; "C:" alone (the drive, at "C:/...") is not a directory to make */
        if ((*p == '/' || *p == '\\') && !(p == _path + 2 && _path[1] == ':'))
#else
        if (*p == '/')
#endif
        {
            char sep = *p;
            *p = '\0';

            if (mkdir(_path, mode) != 0)
            {
                if (errno != EEXIST)
                {
                    (void)umask(old_umask);
                    return -1;
                }
            }

            *p = sep;
        }
    }

    if (mkdir(path, mode) != 0)
    {
        /* EEXIST is fine only if what exists is a directory (as mkdir -p) */
        int e = errno;
        if (e == EEXIST && (stat(path, &sb) != 0 || !S_ISDIR(sb.st_mode)))
            e = EEXIST;
        else if (e == EEXIST)
            e = 0;
        if (e)
        {
            (void)umask(old_umask);
            errno = e;
            return -1;
        }
    }
    (void)umask(old_umask);
    return 0;
}

/* get path to a file to be written to the home in .rampart
   if path/file exists, also return stat
*/
RPPATH rp_get_home_path(char *file, char *subdir)
{
    char *home=getenv("HOME");
    char *sd= (subdir)?subdir:"";
    size_t plen;
    RPPATH ret={{0}};
    mode_t mode=0755;
#ifdef __CYGWIN__
    char _home_convpath[PATH_MAX];
    if (home && rp_cygwin_to_posixpath(home, _home_convpath, sizeof(_home_convpath)))
        home = _home_convpath;
#endif
#ifdef _WIN32
    /* the home directory found at startup ($HOME or %USERPROFILE%, '/' separators) */
    home = home_dir;
#endif

    if( !home || rp_access(home, W_OK)==-1 )
    {
         home="/tmp";
         /* SECURITY (F24): must be owner-only.  This dir can hold the compiled
            bytecode cache that the next run loads via duk_load_function (which
            is memory-unsafe on tampered input); a world-writable 0777 dir under
            shared /tmp is a local cache-poisoning -> code-execution vector. */
         mode=0700;
    }

    plen = strlen(home)+strlen(HOMESUBDIR)+strlen(sd)+strlen(file)+1;

    if(plen > PATH_MAX)
        return ret;

    strcpy(ret.path,home);
    strcat(ret.path,HOMESUBDIR);
    strcat(ret.path,sd);

    if( rp_mkdir_parent(ret.path,mode)==-1)
    {
        ret.path[0]='\0';
        return ret;
    }

    strcat(ret.path,file);
    if (rp_stat(ret.path, &ret.stat) == -1)
    {
        ret.stat=(struct stat){0};
    }

    return ret;
}

/* ********** some string functions *************************** */

/* return s+adds  s must be a malloced string or ->NULL*/
char *strcatdup(char *s, char *adds)
{
    int freeadds = 0, sl, al;
    if ((adds == (char *)NULL) || (*adds == '\0'))
    {
        if (s == (char *)NULL)
            s = strdup("");
        return (s);
    }

    if (s == (char *)NULL)
        sl = 0;
    else
        sl = strlen(s);

    /* if its the same string or a substring */
    if (adds >= s && adds < (s + sl))
    {
        adds = strdup(adds);
        freeadds = 1;
    }

    if (s != (char *)NULL)
    {
        al = strlen(adds);
        REMALLOC(s, al + sl + 1);
        strcpy(s + sl, adds);
    }
    else
        s = strdup(adds);

    if (freeadds)
        free(adds);

    return (s);
}

/* return s+c+adds  s must be a malloced string or ->NULL*/
char *strjoin(char *s, char *adds, char c)
{
    int freeadds = 0, sl, al=0;
    if ((adds == (char *)NULL) || (*adds == '\0'))
    {
        if (s == (char *)NULL)
            s = strdup("");
        return (s);
    }

    if (s == (char *)NULL)
        sl = 0;
    else
        sl = strlen(s);

    /* if its the same string or a substring */
    if (adds >= s && adds < (s + sl))
    {
        adds = strdup(adds);
        freeadds = 1;
    }

    al = strlen(adds);
    if (s != (char *)NULL)
    {
        REMALLOC(s, al + sl + 2);
        *(s + sl) = c;
        strcpy(s + sl + 1, adds);
    }
    else
    {
        REMALLOC(s, al + 2);
        *s = c;
        strcpy(s + 1, adds);
    }
    if (freeadds)
        free(adds);

    return (s);
}
/* *************safe json ************ */

static char * rp_to_json_safe(duk_context *ctx, duk_idx_t idx, char *r, char *path, int dohidden);

#define RP_SJ_MAX_PATH 4096

/* Safe-property-get for the enumeration loops below.  Some properties on
 * built-in objects are getters that throw if invoked without the right
 * `this` (e.g. `Map.prototype.size` requires a Map internal slot; reading
 * it off Map.prototype directly raises "object required, found undefined").
 * Before this wrapper, hitting any such property aborted the whole
 * safe-stringify with that error.  duk_safe_call lets the throw turn into
 * a marker on the stack instead.
 *
 * Stack on entry: [..., target, key]   (both consumed)
 * Stack on success exit: [..., value]
 * On throw, duk_safe_call leaves [..., error]; caller pops + replaces.
 */
static duk_ret_t _safe_get_prop(duk_context *ctx, void *udata) {
    (void)udata;
    duk_get_prop(ctx, -2);   /* fires getter if any */
    duk_remove(ctx, -2);     /* drop target */
    return 1;
}

static void store_ref(duk_context *ctx, duk_idx_t idx, char *path)
{
    void *p;
    char pstr[32];

    duk_get_global_string(ctx, DUK_HIDDEN_SYMBOL("jsonrefmap"));

    p=duk_get_heapptr(ctx, idx);

    snprintf(pstr, 32, "%p", p);

    duk_push_sprintf(ctx, "{\"_cyclic_ref\": \"%s\"}", path);
    duk_put_prop_string(ctx, -2, pstr);
    duk_pop(ctx);
}

static const char *get_ref(duk_context *ctx, duk_idx_t idx)
{
    void *p=duk_get_heapptr(ctx, idx);
    char pstr[32];
    const char *ret=NULL;

    snprintf(pstr, 32, "%p", p);

    duk_get_global_string(ctx, DUK_HIDDEN_SYMBOL("jsonrefmap"));
    if(duk_get_prop_string(ctx, -1, pstr))
    {
        ret=duk_get_string(ctx, -1);
    }
    duk_pop_2(ctx); //jsonrefmap and val/undefined

    return ret;
}

static char *rp_json_array(duk_context *ctx, duk_idx_t idx, char *r, char *path, int dohidden)
{
    duk_uarridx_t i=0, l=duk_get_length(ctx, idx);
    size_t plen = strlen(path), pleft= RP_SJ_MAX_PATH - (plen +1);
    const char *refpath;

    if( (refpath=get_ref(ctx, idx)) )
    {
        return strcatdup(r,(char*)refpath);
    }

    store_ref(ctx, idx, path);

    r = strcatdup(r, "[");
    while(i<l)
    {
        if(i)
            r = strcatdup(r, ", ");

        snprintf(&path[plen], pleft, "[%d]", (int)i );

        /* Safe property fetch — survives throwing index getters. */
        duk_dup(ctx, idx);
        duk_push_uint(ctx, i);
        if (duk_safe_call(ctx, _safe_get_prop, NULL, 2, 1) != 0) {
            duk_pop(ctx);  /* drop error */
            duk_push_string(ctx, "null");
            duk_json_decode(ctx, -1);  /* leaves null on stack */
        }
        r= rp_to_json_safe(ctx, -1, r, path, dohidden);
        duk_pop(ctx);
        i++;
    }

    path[plen]='\0';

    return strcatdup(r, "]");
}

static char *rp_json_object(duk_context *ctx, duk_idx_t idx, char *r, char *path, int dohidden)
{
    size_t plen = strlen(path), pleft= RP_SJ_MAX_PATH - (plen +1);
    size_t keylen=512;
    char key[keylen];
    const char *k, *refpath;
    int i=0;
    const char *name=NULL;

    if( (refpath=get_ref(ctx, idx)) )
    {
        return strcatdup(r,(char*)refpath);
    }

    store_ref(ctx, idx, path);
    if(rp_gettype(ctx, idx) == RP_TYPE_DATE)
    {
        duk_push_string(ctx, "toISOString");
        duk_call_prop(ctx, idx, 0);
        r= strcatdup(r, "\"");
        r = strcatdup(r, (char*)duk_get_string(ctx, -1));
        r= strcatdup(r, "\"");
        duk_pop(ctx);
    }
    else if(duk_is_function(ctx,idx))
    {
        r= strcatdup(r, "{\"_");
        if(duk_is_c_function(ctx,idx))
            r= strcatdup(r, "c_");
        else if(duk_is_bound_function(ctx,idx))
            r= strcatdup(r, "bound_ecmascript_");
        else if(duk_is_ecmascript_function(ctx,idx))
            r= strcatdup(r, "ecmascript_");
        r= strcatdup(r, "func\": true");

        if(duk_get_prop_string(ctx, idx, "name"))
        {
            name=duk_get_string(ctx, -1);
            if(name && strlen(name))
                r= strcatdup(r, " ,\"name\": \"");
        }
        duk_pop(ctx);

        if(!name || !strlen(name))
        {
            if(duk_get_prop_string(ctx, idx, "fname"))
            {
                name=duk_get_string(ctx, -1);
                if(name && strlen(name))
                    r= strcatdup(r, " ,\"fname\": \"");
            }
            duk_pop(ctx);
        }

        if(name && strlen(name))
        {
            //r= strcatdup(r, ",_func_name:\"");
            r= strcatdup(r, (char*)name);
            r= strcatdup(r, "\"");
        }
        duk_enum(ctx, idx, DUK_ENUM_NO_PROXY_BEHAVIOR|DUK_ENUM_INCLUDE_HIDDEN|DUK_ENUM_INCLUDE_SYMBOLS);

        /* key-only enum so throwing getters don't abort us; fetch value
           via _safe_get_prop below. */
        while(duk_next(ctx, -1, 0))
        {
            k=duk_get_string(ctx, -1);
            if(*k=='\xff')
            {
                if(dohidden)
                    snprintf(key, keylen, ", \"DUK_HIDDEN_SYMBOL(%s)\": ", k+1 );
                else
                {
                    duk_pop(ctx);   /* drop key */
                    continue;
                }
            }
            else
                snprintf(key, keylen, ", \"%s\": ", k );
            r= strcatdup(r, key);
            /* Fetch value safely. */
            duk_dup(ctx, idx);     /* target */
            duk_dup(ctx, -2);      /* dup key */
            if (duk_safe_call(ctx, _safe_get_prop, NULL, 2, 1) != 0) {
                duk_pop(ctx);  /* drop error */
                duk_push_string(ctx, "{\"_threw\": true}");
            }
            /* Recursively safe-stringify the value.  This produces:
                 - escaped JSON literals for strings (incl. newlines/
                   quotes/backslashes — Module.wrap's wrapper template
                   used to break the JSON output here).
                 - {"_..._func": true, ...} markers for nested functions
                   (e.g. EventEmitter.EventEmitter self-reference).
                 - recursive {} for nested objects.
                 - "null" for undefined.
               Previously safe-to-string was wedged inside literal "..."
               quotes, which broke whenever the value held a special
               char OR when the value was a function (encoded as ""). */
            r= rp_to_json_safe(ctx, -1, r, path, dohidden);
            duk_pop_2(ctx); /* key + value */
        }
        duk_pop(ctx);

        r= strcatdup(r, "}");
    }
    else
    {
        r = strcatdup(r, "{");
        duk_enum(ctx, idx, DUK_ENUM_NO_PROXY_BEHAVIOR);
        /* key-only enum + safe value fetch — see _safe_get_prop docstring. */
        while (duk_next(ctx, -1, 0))
        {
            k=duk_to_string(ctx, -1);
            snprintf(key, keylen, "\"%s\":", k );
            if(i)
                r = strcatdup(r, ", ");
            r=strcatdup(r, key);
            i++;

            snprintf(&path[plen], pleft, ".%s", k );

            duk_dup(ctx, idx);     /* target */
            duk_dup(ctx, -2);      /* dup key */
            if (duk_safe_call(ctx, _safe_get_prop, NULL, 2, 1) != 0) {
                duk_pop(ctx);  /* drop error */
                duk_push_string(ctx, "{\"_threw\": true}");
            }
            r= rp_to_json_safe(ctx, -1, r, path, dohidden);
            duk_pop_2(ctx);  /* key + value */
        }
        duk_pop(ctx); //enum
        r= strcatdup(r, "}");
    }
    path[plen]='\0';

    return r;
}

static char * rp_to_json_safe(duk_context *ctx, duk_idx_t idx, char *r, char *path, int dohidden)
{
    idx = duk_normalize_index(ctx, idx);

    if(duk_is_null(ctx,idx))
        return strcatdup(r,"null");
    else if(duk_is_undefined(ctx,idx))
        return strcatdup(r,"null");
    else if(duk_is_pointer(ctx, -1))
        return strcatdup(r,"{\"_c_pointer\":true}");
    else if(!duk_is_object(ctx, idx))
    {
        char *ret, *s;

        duk_dup(ctx, idx);
        s=(char*) duk_json_encode(ctx, -1);

        if(!s || !strlen(s))
        {
            duk_pop(ctx);
            return strcatdup(r,"null");
        }
        ret = strcatdup(r, s);
        duk_pop(ctx);
        return ret;
    }

    if(duk_is_array(ctx, idx))
        return rp_json_array(ctx, idx, r, path, dohidden);

    return rp_json_object(ctx, idx, r, path, dohidden);

}

char *str_rp_to_json_safe(duk_context *ctx, duk_idx_t idx, char *r, int dohidden)
{
    char path[RP_SJ_MAX_PATH];
    char *ret;
    path[0]='$';
    path[1]='\0';

    duk_push_global_object(ctx);
    duk_push_object(ctx);
    duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("jsonrefmap"));
    duk_pop(ctx);

    ret = rp_to_json_safe(ctx, idx, r, path, dohidden);

    duk_push_global_object(ctx);
    duk_del_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("jsonrefmap"));
    duk_pop(ctx);

    /* Duktape stores JS strings as CESU-8, so duk_json_encode + duk_get_string
       emit invalid-UTF-8 surrogate-pair bytes (ED A0-BF 80-BF, twice) for any
       code point above the BMP — emoji and other supplementary-plane chars.
       Recombine them into proper 4-byte UTF-8 so the output is a valid UTF-8
       stream for downstream consumers (webview IPC eval, HTTP bodies,
       terminals, UTF-8-declared files).  The strchr(ret, 0xED) fast-path
       skips the second allocation entirely for ASCII / Latin-1 / BMP-only
       payloads, which is the overwhelming common case. */
    if (ret && strchr(ret, 0xED)) {
        char *u = to_utf8(ret);
        free(ret);
        ret = u;
    }
    return ret;
}

duk_ret_t duk_rp_to_json_safe(duk_context *ctx)
{
    char *r = str_rp_to_json_safe(ctx, 0, NULL, 0);
    duk_push_string(ctx, r);
    free(r);
    return 1;
}

/* ***************buffer to string and string to buffer ******************* */

duk_ret_t duk_rp_strToBuf(duk_context *ctx)
{
    duk_size_t sz;
    const char *opt = duk_to_string(ctx, 1);

    /* Same trap as duk_rp_toHex(): a buffer *object* (Uint8Array, ArrayBuffer,
       node Buffer) is string-coerced by duk_to_*_buffer(), yielding the text
       "[object Uint8Array]" or throwing "cannot string coerce Symbol" on a
       leading 0x80-0x82/0xff.  Copy its bytes into the requested buffer type
       instead.  Plain buffers and strings still take the path below, where
       duk_to_*_buffer() converts between fixed/dynamic correctly. */
    if (duk_is_buffer_data(ctx, 0) && !duk_is_buffer(ctx, 0))
    {
        void *src = duk_get_buffer_data(ctx, 0, &sz);
        void *dst;

        if (!strcmp(opt, "dynamic"))
            dst = duk_push_dynamic_buffer(ctx, sz);
        else
            dst = duk_push_fixed_buffer(ctx, sz);

        if (sz && src)
            memcpy(dst, src, (size_t)sz);

        return 1;
    }

    /* a string becomes its UTF-8 bytes, not duktape's internal form */
    (void)duk_rp_utf8_lstring(ctx, 0, NULL);

    if (!strcmp(opt, "dynamic"))
        duk_to_dynamic_buffer(ctx, 0, &sz);
    else if (!strcmp(opt, "fixed"))
        duk_to_fixed_buffer(ctx, 0, &sz);
    else
        duk_to_buffer(ctx, 0, &sz);

    duk_pop(ctx);
    return 1;
}

/* ================================================================== *
 * charset detection and conversion to UTF-8
 * ------------------------------------------------------------------ *
 *
 * See rampart.h for why this lives in the core binary rather than in a
 * module.  The short version: TextDecoder (in the duktape fork),
 * rampart-totext.so, and JS callers holding an HTTP charset all need
 * it, and none of them can depend on the others.
 *
 * THE LADDER.  Detection is not one technique, it is four in order of
 * how much it can be trusted, and the cheap certain ones come first:
 *
 *   1. BOM             decisive, three byte comparisons
 *   2. declared        the caller was told by a header or a markup
 *                      declaration; believe it
 *   3. valid UTF-8     a full scan that also answers "is it ASCII";
 *                      valid text is passed through untouched, which is
 *                      the overwhelmingly common case
 *   4. windows-1252    the fallback, and deliberately not a guess
 *                      between Latin encodings
 *
 * WHY 1252 RATHER THAN ANY DETECTOR.
 * Statistical detection was measured before this was written:
 * it is reliable for multi-byte and Cyrillic text -- 0.99 confidence,
 * correct -- and unreliable for exactly the Latin family we fall back
 * on, calling both cp1252 and ISO-8859-1 German text "ISO-8859-9" at
 * 0.63, and a short line "ISO-8859-7" at 0.31.  Those encodings share
 * byte ranges and differ only in which letter each maps to, so no
 * amount of statistics separates them from a paragraph.
 *
 * windows-1252 is the right fallback because it is a SUPERSET of
 * ISO-8859-1 across the printable range: decoding Latin-1 as 1252 is
 * lossless, while decoding 1252 as Latin-1 turns curly quotes into C1
 * control characters -- the exact corruption that started this work
 * (RFC 2166, 18 stray bytes in 75 KB of ASCII).
 *
 * A caller that knows better passes `declared'.  That is why the
 * declaration rung exists and why HTTP headers and <meta charset> are
 * worth plumbing through: they beat any guess we could make here.
 * ================================================================== */

#include <iconv.h>

/* windows-1252, 0x80-0x9F only.  The rest of the range is identical to
 * ISO-8859-1, i.e. the byte IS the codepoint, so only the C1 window
 * needs a table.  Used when iconv is unavailable -- glibc loads its
 * converters from /usr/lib/gconv, and a stripped container can have
 * none, which must degrade rather than fail. */
static const unsigned short rp_cp1252_c1[32] = {
    0x20AC, 0x0081, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021,
    0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0x008D, 0x017D, 0x008F,
    0x0090, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014,
    0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0x009D, 0x017E, 0x0178
};

/* WHATWG Encoding Standard labels -> names iconv knows.  Not the whole
 * table: the encodings the standard actually defines, by their common
 * labels.  TextDecoder needs this to be conformant; totext gets it for
 * free.  NULL return means "not an encoding the standard defines",
 * which is what makes TextDecoder throw a RangeError. */
static const struct { const char *label; const char *iconv_name; }
rp_charset_labels[] = {
    { "utf-8", "UTF-8" }, { "utf8", "UTF-8" }, { "unicode-1-1-utf-8", "UTF-8" },
    { "utf-16le", "UTF-16LE" }, { "utf-16", "UTF-16LE" },
    { "utf-16be", "UTF-16BE" },
    { "windows-1252", "WINDOWS-1252" }, { "cp1252", "WINDOWS-1252" },
    { "ansi_x3.4-1968", "WINDOWS-1252" }, { "ascii", "WINDOWS-1252" },
    { "us-ascii", "WINDOWS-1252" }, { "iso-8859-1", "WINDOWS-1252" },
    { "iso8859-1", "WINDOWS-1252" }, { "latin1", "WINDOWS-1252" },
    { "l1", "WINDOWS-1252" }, { "cp819", "WINDOWS-1252" },
    /* the standard maps iso-8859-1 to windows-1252 deliberately; so do we */
    { "iso-8859-2", "ISO-8859-2" }, { "latin2", "ISO-8859-2" },
    { "iso-8859-3", "ISO-8859-3" }, { "iso-8859-4", "ISO-8859-4" },
    { "iso-8859-5", "ISO-8859-5" }, { "cyrillic", "ISO-8859-5" },
    { "iso-8859-6", "ISO-8859-6" }, { "arabic", "ISO-8859-6" },
    { "iso-8859-7", "ISO-8859-7" }, { "greek", "ISO-8859-7" },
    { "iso-8859-8", "ISO-8859-8" }, { "hebrew", "ISO-8859-8" },
    { "iso-8859-10", "ISO-8859-10" }, { "iso-8859-13", "ISO-8859-13" },
    { "iso-8859-14", "ISO-8859-14" },
    { "iso-8859-15", "ISO-8859-15" }, { "latin9", "ISO-8859-15" },
    { "iso-8859-16", "ISO-8859-16" },
    { "windows-1250", "WINDOWS-1250" }, { "cp1250", "WINDOWS-1250" },
    { "windows-1251", "WINDOWS-1251" }, { "cp1251", "WINDOWS-1251" },
    { "windows-1253", "WINDOWS-1253" }, { "windows-1254", "WINDOWS-1254" },
    { "windows-1255", "WINDOWS-1255" }, { "windows-1256", "WINDOWS-1256" },
    { "windows-1257", "WINDOWS-1257" }, { "windows-1258", "WINDOWS-1258" },
    { "koi8-r", "KOI8-R" }, { "koi8r", "KOI8-R" },
    { "koi8-u", "KOI8-U" }, { "koi8-ru", "KOI8-RU" },
    { "macintosh", "MACINTOSH" }, { "x-mac-cyrillic", "MAC-CYRILLIC" },
    { "shift_jis", "SHIFT_JIS" }, { "shift-jis", "SHIFT_JIS" },
    { "sjis", "SHIFT_JIS" }, { "windows-31j", "CP932" }, { "ms932", "CP932" },
    { "euc-jp", "EUC-JP" }, { "iso-2022-jp", "ISO-2022-JP" },
    { "euc-kr", "EUC-KR" }, { "windows-949", "CP949" },
    { "gbk", "GBK" }, { "gb18030", "GB18030" }, { "gb2312", "GBK" },
    { "big5", "BIG5" }, { "big5-hkscs", "BIG5-HKSCS" },
    { NULL, NULL }
};

const char *rp_charset_from_label(const char *label)
{
    char norm[64];
    size_t i, n = 0;

    if(!label) return NULL;
    /* the standard strips leading/trailing whitespace and lowercases */
    while(*label == ' ' || *label == '\t' || *label == '\n' ||
          *label == '\r' || *label == '\f') label++;
    for(i = 0; label[i] && n < sizeof(norm) - 1; i++)
    {
        char c = label[i];
        if(c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f')
            continue;
        norm[n++] = (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
    }
    norm[n] = 0;

    for(i = 0; rp_charset_labels[i].label; i++)
        if(!strcmp(norm, rp_charset_labels[i].label))
            return rp_charset_labels[i].iconv_name;
    return NULL;
}

/* Bytes in a valid UTF-8 sequence starting at buf[0], or 0 if the
 * sequence is invalid.  Rejects overlong forms, surrogates and values
 * past U+10FFFF: a decoder that accepts those is how invalid text gets
 * as far as a duktape string. */
static int rp_utf8_seq_len(const unsigned char *buf, size_t remaining)
{
    unsigned char b = buf[0];
    unsigned long cp;
    int len, k;

    if(b < 0x80) return 1;
    if(b < 0xC2) return 0;                 /* continuation, or overlong */
    else if(b < 0xE0) { len = 2; cp = b & 0x1F; }
    else if(b < 0xF0) { len = 3; cp = b & 0x0F; }
    else if(b < 0xF5) { len = 4; cp = b & 0x07; }
    else return 0;

    if(remaining < (size_t)len)
    {
        /* incomplete, not invalid -- but only if the bytes that are
         * there can belong to it ("caf\xE9." is Latin-1, not UTF-8 cut
         * short, and used to lose its last character) */
        for(k = 1; k < (int)remaining; k++)
            if((buf[k] & 0xC0) != 0x80) return 0;
        return -len;
    }

    for(k = 1; k < len; k++)
    {
        if((buf[k] & 0xC0) != 0x80) return 0;
        cp = (cp << 6) | (unsigned long)(buf[k] & 0x3F);
    }
    if(len == 3 && cp < 0x800) return 0;                    /* overlong */
    if(len == 4 && (cp < 0x10000 || cp > 0x10FFFF)) return 0;
    if(cp >= 0xD800 && cp <= 0xDFFF) return 0;              /* surrogate */
    return len;
}

/* A surrogate pair written as two 3-byte sequences (CESU-8), which is
 * what rampart wrote for a character above U+FFFF made in JS until every
 * output path produced UTF-8.  Such bytes are still text: they are
 * accepted here and rewritten as the 4-byte form by rp_charset_to_utf8,
 * instead of sending the whole input down the windows-1252 path.
 * Returns 6 for a pair, -1 for a pair cut off by the end of the input
 * (a chunk boundary: the high half and at least one byte of the low
 * half are there), 0 for anything else.  A lone surrogate is 0, and so
 * is a high half that ends the input exactly: that stays invalid, as
 * test/charset-test.js requires. */
static int rp_cesu8_pair_len(const unsigned char *b, size_t remaining)
{
    if(remaining < 3 || b[0] != 0xED || (b[1] & 0xF0) != 0xA0 || (b[2] & 0xC0) != 0x80)
        return 0;
    if(remaining > 3 && b[3] != 0xED) return 0;
    if(remaining > 4 && (b[4] & 0xF0) != 0xB0) return 0;
    if(remaining > 5 && (b[5] & 0xC0) != 0x80) return 0;
    if(remaining >= 6) return 6;
    return remaining > 3 ? -1 : 0;
}

/* Rewrite the pairs in text[0..len) in place; returns the new length. */
static size_t rp_cesu8_pairs_to_utf8(unsigned char *t, size_t len)
{
    unsigned char *in = t, *end = t + len, *out;

    while(1)
    {
        in = (size_t)(end - in) >= 6 ? memchr(in, 0xED, (size_t)(end - in) - 5) : NULL;
        if(!in) return len;
        if(rp_cesu8_pair_len(in, (size_t)(end - in)) == 6) break;
        in++;
    }
    out = in;
    while(in < end)
    {
        if(*in == 0xED && rp_cesu8_pair_len(in, (size_t)(end - in)) == 6)
        {
            unsigned char b1 = in[1], b2 = in[2], b4 = in[4], b5 = in[5];
            /* b1 + 1 adds back the 0x10000 that UTF-16 subtracts */
            out[0] = 0xF0 | ((b1 + 1) & 0x1C) >> 2;
            out[1] = 0x80 | ((b1 + 1) & 0x03) << 4 | (b2 & 0x3C) >> 2;
            out[2] = 0x80 | (b2 & 0x03) << 4 | (b4 & 0x0F);
            out[3] = b5;
            in += 6; out += 4;
        }
        else
            *out++ = *in++;
    }
    return (size_t)(out - t);
}

void rp_charset_detect(const unsigned char *buf, size_t len,
                       const char *declared, rp_charset_info *out)
{
    size_t i = 0;
    int ascii = 1;

    out->is_ascii = 0;
    out->tail_at  = len;

    if(len >= 3 && buf[0] == 0xEF && buf[1] == 0xBB && buf[2] == 0xBF)
    { out->charset = "UTF-8";    out->source = RP_CS_SRC_BOM; return; }
    if(len >= 2 && buf[0] == 0xFF && buf[1] == 0xFE)
    { out->charset = "UTF-16LE"; out->source = RP_CS_SRC_BOM; return; }
    if(len >= 2 && buf[0] == 0xFE && buf[1] == 0xFF)
    { out->charset = "UTF-16BE"; out->source = RP_CS_SRC_BOM; return; }

    if(declared && *declared)
    {
        const char *nm = rp_charset_from_label(declared);
        if(nm) { out->charset = nm; out->source = RP_CS_SRC_DECLARED; return; }
        /* an unrecognised label is not a reason to mangle the text;
         * fall through and look at the bytes */
    }

    while(i < len)
    {
        int n;
        if(buf[i] < 0x80) { i++; continue; }
        ascii = 0;
        n = rp_utf8_seq_len(buf + i, len - i);
        if(n == 0)
        {
            int c = rp_cesu8_pair_len(buf + i, len - i);
            if(c > 0) { i += (size_t)c; continue; }
            if(c < 0) { out->tail_at = i; break; }   /* cut off: a chunk boundary */
        }
        if(n <= 0)
        {
            /* A truncated sequence at the very end is not evidence of a
             * different encoding -- it is a chunk boundary.  It is also
             * NOT something the caller may be handed: a string ending
             * mid-character throws from the first operation that touches
             * it, which is the whole failure this code exists to stop.
             * Record where it starts and let the conversion decide --
             * replaced with U+FFFD, or kept as `tail' when streaming. */
            if(n < 0 && (i + (size_t)(-n)) >= len) { out->tail_at = i; break; }
            out->charset = "WINDOWS-1252";
            out->source  = RP_CS_SRC_ASSUMED;
            return;
        }
        i += (size_t)n;
    }

    out->charset  = "UTF-8";
    out->source   = RP_CS_SRC_VALID_UTF8;
    out->is_ascii = ascii;
}

/* windows-1252 -> UTF-8 without iconv.  Only used when iconv_open()
 * fails, which on glibc means the gconv modules are missing. */
static int rp_cp1252_to_utf8(const unsigned char *buf, size_t len,
                             rp_charset_result *out)
{
    size_t i, n = 0, cap = len * 3 + 1;
    char *o = malloc(cap);

    if(!o) return -1;
    for(i = 0; i < len; i++)
    {
        unsigned long cp = buf[i];
        if(cp >= 0x80 && cp <= 0x9F) cp = rp_cp1252_c1[cp - 0x80];
        if(cp < 0x80) o[n++] = (char)cp;
        else if(cp < 0x800)
        {
            o[n++] = (char)(0xC0 | (cp >> 6));
            o[n++] = (char)(0x80 | (cp & 0x3F));
        }
        else
        {
            o[n++] = (char)(0xE0 | (cp >> 12));
            o[n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            o[n++] = (char)(0x80 | (cp & 0x3F));
        }
    }
    o[n] = 0;
    out->text = o;
    out->len  = n;
    return 0;
}

int rp_charset_to_utf8(const unsigned char *buf, size_t len,
                       const char *from, int flags,
                       rp_charset_result *out, const char **err)
{
    rp_charset_info info;
    iconv_t cd;
    char *obuf, *op;
    const char *ip;
    size_t ileft, oleft, ocap;

    memset(out, 0, sizeof(*out));
    if(err) *err = NULL;

    rp_charset_detect(buf, len, from, &info);
    out->charset = info.charset;
    out->source  = info.source;

    /* Already UTF-8 and valid: hand back a copy and touch nothing.  The
     * common case, and the one that must stay cheap. */
    if(info.source == RP_CS_SRC_VALID_UTF8 ||
       (info.source == RP_CS_SRC_BOM && !strcmp(info.charset, "UTF-8")))
    {
        size_t skip = (info.source == RP_CS_SRC_BOM) ? 3 : 0;
        size_t good = (info.tail_at < len) ? info.tail_at : len;
        size_t keep, extra = 0;

        if(skip > good) skip = good;
        keep = good - skip;

        /* an incomplete final sequence: kept for the next chunk when
         * streaming, otherwise replaced, exactly as iconv's EINVAL is
         * handled on the converting path below */
        if(info.tail_at < len && !(flags & RP_CS_STREAM))
        {
            if(flags & RP_CS_FATAL)
            { if(err) *err = "incomplete sequence at end of input"; return -1; }
            extra = 3;
        }

        out->text = malloc(keep + extra + 1);
        if(!out->text) { if(err) *err = "out of memory"; return -1; }
        memcpy(out->text, buf + skip, keep);
        keep = rp_cesu8_pairs_to_utf8((unsigned char *)out->text, keep);
        if(extra)
        {
            out->text[keep]     = (char)0xEF;
            out->text[keep + 1] = (char)0xBF;
            out->text[keep + 2] = (char)0xBD;
            out->repairs = 1;
        }
        else if(info.tail_at < len)
            out->tail = len - info.tail_at;
        out->text[keep + extra] = 0;
        out->len = keep + extra;
        return 0;
    }

    cd = iconv_open("UTF-8", info.charset);
    if(cd == (iconv_t)-1)
    {
        /* No converter.  windows-1252 we can still do ourselves, which
         * covers the case this was written for. */
        if(!strcmp(info.charset, "WINDOWS-1252"))
        {
            if(rp_cp1252_to_utf8(buf, len, out) < 0)
            { if(err) *err = "out of memory"; return -1; }
            return 0;
        }
        if(err) *err = "no converter for this charset";
        return -1;
    }

    ocap  = len * 2 + 16;
    obuf  = malloc(ocap);
    if(!obuf) { iconv_close(cd); if(err) *err = "out of memory"; return -1; }
    op    = obuf;
    oleft = ocap;
    ip    = (const char *)buf;
    ileft = len;

    while(ileft)
    {
        size_t r = iconv(cd, (char **)&ip, &ileft, &op, &oleft);
        if(r != (size_t)-1) break;

        if(errno == E2BIG)
        {
            size_t used = (size_t)(op - obuf);
            char *bigger;
            ocap *= 2;
            bigger = realloc(obuf, ocap);
            if(!bigger)
            { free(obuf); iconv_close(cd); if(err) *err = "out of memory"; return -1; }
            obuf  = bigger;
            op    = obuf + used;
            oleft = ocap - used;
            continue;
        }
        if(errno == EINVAL)
        {
            /* An incomplete sequence at the end.  A streaming caller
             * must keep these bytes for the next chunk; anyone else
             * gets them replaced. */
            if(flags & RP_CS_STREAM) { out->tail = ileft; break; }
            errno = EILSEQ;
        }
        if(errno == EILSEQ)
        {
            if(flags & RP_CS_FATAL)
            {
                free(obuf); iconv_close(cd);
                if(err) *err = "undecodable byte in input";
                return -1;
            }
            /* U+FFFD, as the Encoding Standard requires */
            if(oleft < 4)
            {
                size_t used = (size_t)(op - obuf);
                char *bigger;
                ocap *= 2;
                bigger = realloc(obuf, ocap);
                if(!bigger)
                { free(obuf); iconv_close(cd); if(err) *err = "out of memory"; return -1; }
                obuf = bigger; op = obuf + used; oleft = ocap - used;
            }
            *op++ = (char)0xEF; *op++ = (char)0xBF; *op++ = (char)0xBD;
            oleft -= 3;
            ip++; ileft--;
            out->repairs++;
            continue;
        }
        free(obuf); iconv_close(cd);
        if(err) *err = "conversion failed";
        return -1;
    }

    iconv_close(cd);
    if(oleft < 1)
    {
        size_t used = (size_t)(op - obuf);
        char *bigger = realloc(obuf, ocap + 1);
        if(!bigger) { free(obuf); if(err) *err = "out of memory"; return -1; }
        obuf = bigger; op = obuf + used;
    }
    *op = 0;
    out->text = obuf;
    out->len  = (size_t)(op - obuf);
    return 0;
}

void rp_charset_result_free(rp_charset_result *r)
{
    if(r && r->text) { free(r->text); r->text = NULL; r->len = 0; }
}

/* ------------------------------------------------------------------ *
 * JS bindings
 * ------------------------------------------------------------------ */

static const char *rp_charset_source_name(rp_charset_source s)
{
    switch(s)
    {
        case RP_CS_SRC_BOM:        return "bom";
        case RP_CS_SRC_DECLARED:   return "declared";
        case RP_CS_SRC_VALID_UTF8: return "utf-8";
        case RP_CS_SRC_ASSUMED:    return "assumed";
        default:                   return "unknown";
    }
}

/* bytes from a buffer or a string argument at idx */
static const unsigned char *rp_charset_arg(duk_context *ctx, duk_idx_t idx,
                                           size_t *len)
{
    if(duk_is_buffer_data(ctx, idx))
        return (const unsigned char *)duk_get_buffer_data(ctx, idx, len);
    if(duk_is_string(ctx, idx))
        return (const unsigned char *)duk_rp_utf8_lstring(ctx, idx, len);
    return NULL;
}

/* utils.detectCharset(buffer|string [, declaredLabel])
 *   -> {charset, source, ascii} */
static duk_ret_t duk_rp_detect_charset(duk_context *ctx)
{
    size_t len = 0;
    const unsigned char *buf = rp_charset_arg(ctx, 0, &len);
    const char *declared = duk_is_string(ctx, 1) ? duk_get_string(ctx, 1) : NULL;
    rp_charset_info info;

    if(!buf) RP_THROW(ctx, "detectCharset: a buffer or string is required");

    rp_charset_detect(buf, len, declared, &info);
    duk_push_object(ctx);
    duk_push_string(ctx, info.charset);
    duk_put_prop_string(ctx, -2, "charset");
    duk_push_string(ctx, rp_charset_source_name(info.source));
    duk_put_prop_string(ctx, -2, "source");
    duk_push_boolean(ctx, info.is_ascii);
    duk_put_prop_string(ctx, -2, "ascii");
    return 1;
}

/* utils.toUtf8(buffer|string [, {charset, fatal, stream, details}])
 *   -> string, or {text, charset, source, repairs, tail} with details */
static duk_ret_t duk_rp_to_utf8(duk_context *ctx)
{
    size_t len = 0;
    const unsigned char *buf = rp_charset_arg(ctx, 0, &len);
    const char *from = NULL, *err = NULL;
    int flags = 0, details = 0;
    rp_charset_result res;

    if(!buf) RP_THROW(ctx, "toUtf8: a buffer or string is required");

    if(duk_is_object(ctx, 1) && !duk_is_null(ctx, 1))
    {
        if(duk_get_prop_string(ctx, 1, "charset"), duk_is_string(ctx, -1))
            from = duk_get_string(ctx, -1);
        duk_pop(ctx);
        if(duk_get_prop_string(ctx, 1, "fatal"), duk_to_boolean(ctx, -1))
            flags |= RP_CS_FATAL;
        duk_pop(ctx);
        if(duk_get_prop_string(ctx, 1, "stream"), duk_to_boolean(ctx, -1))
            flags |= RP_CS_STREAM;
        duk_pop(ctx);
        if(duk_get_prop_string(ctx, 1, "details"), duk_to_boolean(ctx, -1))
            details = 1;
        duk_pop(ctx);
    }
    else if(duk_is_string(ctx, 1))
        from = duk_get_string(ctx, 1);

    if(rp_charset_to_utf8(buf, len, from, flags, &res, &err) < 0)
        RP_THROW(ctx, "toUtf8: %s", err ? err : "conversion failed");

    if(!details)
    {
        duk_push_lstring(ctx, res.text, res.len);
        rp_charset_result_free(&res);
        return 1;
    }

    duk_push_object(ctx);
    duk_push_lstring(ctx, res.text, res.len);
    duk_put_prop_string(ctx, -2, "text");
    duk_push_string(ctx, res.charset);
    duk_put_prop_string(ctx, -2, "charset");
    duk_push_string(ctx, rp_charset_source_name(res.source));
    duk_put_prop_string(ctx, -2, "source");
    duk_push_number(ctx, (double)res.repairs);
    duk_put_prop_string(ctx, -2, "repairs");
    duk_push_number(ctx, (double)res.tail);
    duk_put_prop_string(ctx, -2, "tail");
    rp_charset_result_free(&res);
    return 1;
}

/* bufferToString(buffer [, {charset}|"charset"])
 *
 * THE FOOTGUN THIS FIXES.  duk_buffer_to_string() hands back whatever
 * bytes it was given, and a duktape string holding invalid UTF-8 throws
 * a bare "internal error" from the first String.replace() that touches
 * it -- naming neither the cause nor the input.  That is a landmine
 * handed to the caller by the function they naturally reach for.
 *
 * With no second argument the bytes are checked and, if they are not
 * valid UTF-8, decoded as windows-1252 (see rp_charset_detect).  Valid
 * UTF-8 and pure ASCII are passed through untouched, which is the
 * common case and stays a single scan.  A surrogate pair written as two
 * 3-byte sequences (CESU-8, from rampart before its output was UTF-8)
 * counts as valid and comes back as the one 4-byte character. */
duk_ret_t duk_rp_bufToStr(duk_context *ctx)
{
    size_t len = 0;
    const unsigned char *buf = NULL;
    const char *from = NULL, *err = NULL;
    rp_charset_result res;

    if(duk_is_buffer_data(ctx, 0))
        buf = (const unsigned char *)duk_get_buffer_data(ctx, 0, &len);

    if(!buf)
    {
        /* not a buffer: preserve the old behaviour exactly */
        duk_buffer_to_string(ctx, 0);
        return 1;
    }

    if(duk_is_string(ctx, 1))
        from = duk_get_string(ctx, 1);
    else if(duk_is_object(ctx, 1) && !duk_is_null(ctx, 1))
    {
        duk_get_prop_string(ctx, 1, "charset");
        if(duk_is_string(ctx, -1)) from = duk_get_string(ctx, -1);
        duk_pop(ctx);
    }

    if(rp_charset_to_utf8(buf, len, from, 0, &res, &err) < 0)
        RP_THROW(ctx, "bufferToString: %s", err ? err : "conversion failed");

    duk_push_lstring(ctx, res.text, res.len);
    rp_charset_result_free(&res);
    return 1;
}


static double _get_total_mem()
{
    double total_memory = 0;

#ifdef __APPLE__
    int mib[2] = {CTL_HW, HW_MEMSIZE};
    int64_t memsize;
    size_t len = sizeof(memsize);
    if (sysctl(mib, 2, &memsize, &len, NULL, 0) == 0)
        total_memory = (double)memsize;
#elif defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__) || defined(__DragonFly__)
    /* FreeBSD: hw.physmem fits 64-bit on amd64; use unsigned long. */
    unsigned long physmem = 0;
    size_t len = sizeof(physmem);
    int mib[2] = {CTL_HW, HW_PHYSMEM};
    if (sysctl(mib, 2, &physmem, &len, NULL, 0) == 0)
        total_memory = (double)physmem;
#elif defined(_WIN32)
    MEMORYSTATUSEX ms;
    ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms))
        total_memory = (double)ms.ullTotalPhys;
#elif __linux__
    struct sysinfo info;
    if (sysinfo(&info) == 0)
        total_memory = (double)info.totalram * info.mem_unit;
#endif
    return total_memory;
}

duk_ret_t duk_process_get_total_mem(duk_context *ctx)
{
    duk_push_number(ctx, _get_total_mem()/1048576);
    return 1;
}

/* --------------- getFreeMem --------------- */
static double _get_free_mem()
{
    double free_memory = 0;

#ifdef __APPLE__
    mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
    vm_statistics64_data_t vmstat;
    if (host_statistics64(mach_host_self(), HOST_VM_INFO64,
                          (host_info64_t)&vmstat, &count) == KERN_SUCCESS) {
        /* "Free" by node's reckoning = truly free + inactive + speculative;
           macOS aggressively keeps pages in inactive/speculative even when
           they're available for reuse. */
        long page = sysconf(_SC_PAGESIZE);
        if (page <= 0) page = 4096;
        free_memory = ((double)vmstat.free_count
                     + (double)vmstat.inactive_count
                     + (double)vmstat.speculative_count) * (double)page;
    }
#elif defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__) || defined(__DragonFly__)
    u_int free_pages = 0;
    size_t len = sizeof(free_pages);
    long page = sysconf(_SC_PAGESIZE);
    if (page <= 0) page = 4096;
    if (sysctlbyname("vm.stats.vm.v_free_count", &free_pages, &len, NULL, 0) == 0)
        free_memory = (double)free_pages * (double)page;
#elif defined(_WIN32)
    MEMORYSTATUSEX ms;
    ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms))
        free_memory = (double)ms.ullAvailPhys;
#elif __linux__
    struct sysinfo info;
    if (sysinfo(&info) == 0)
        free_memory = (double)info.freeram * info.mem_unit;
#endif
    return free_memory;
}

duk_ret_t duk_process_get_free_mem(duk_context *ctx)
{
    duk_push_number(ctx, _get_free_mem()/1048576);
    return 1;
}

/* --------------- system uptime --------------- */
/* Seconds since the operating system booted.  Matches the node `os.
   uptime()` API contract (NOT `process.uptime()` — see below).
   Implementation: sysinfo(2) on Linux, KERN_BOOTTIME on BSDs, fall
   back to CLOCK_MONOTONIC tv_sec (typically since-boot too). */
static double _get_system_uptime_secs(void)
{
    double up = 0;

#if defined(_WIN32)
    up = (double)(GetTickCount64() / 1000);
#elif defined(__linux__)
    struct sysinfo info;
    if (sysinfo(&info) == 0)
        up = (double)info.uptime;
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__) || defined(__DragonFly__)
    struct timeval boottime;
    size_t len = sizeof(boottime);
    int mib[2] = {CTL_KERN, KERN_BOOTTIME};
    struct timespec now;
    if (sysctl(mib, 2, &boottime, &len, NULL, 0) == 0
        && clock_gettime(CLOCK_REALTIME, &now) == 0
        && boottime.tv_sec > 0)
        up = (double)(now.tv_sec - boottime.tv_sec);
#endif

    if (up <= 0) {
        struct timespec ts;
        if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0)
            up = (double)ts.tv_sec;
    }
    return up;
}

/* --------------- process uptime --------------- */
/* Seconds since *this* rampart process started.  Matches node's
   `process.uptime()` contract: every other JS runtime (node, deno,
   bun, browsers) means "process lifetime" by this name.

   The origin is stamped once, from rp_process_uptime_init() below,
   which duk_process_init() calls when the first duktape context is
   built at startup.  It must NOT be stamped lazily on first use: the
   normal way to call process.uptime() is late in a script, to find
   out how long you have been running, and a lazy origin makes that
   first call return 0 and silently discards everything before it.

   The origin is process-wide, not per-context.  duk_init_context()
   runs again for every thread, but the _proc_start_set guard keeps
   the startup value, so threads report the parent-process lifetime
   -- matching node, whose worker_threads also see the parent's
   uptime via process.uptime().

   fork() is the other direction: a forked child is a new OS process,
   and node's process-spawning APIs (child_process.fork, cluster)
   each start a fresh process whose uptime begins at its own start.
   The pthread_atfork child handler below re-stamps to match, so a
   child reports its own age rather than inheriting the parent's. */
static struct timespec _proc_start_ts;
static int             _proc_start_set = 0;

/* async-signal-safe: clock_gettime() is on the POSIX AS-safe list, which
   is what a pthread_atfork child handler is limited to. */
static void _proc_uptime_atfork_child(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0)
    {
        _proc_start_ts  = ts;
        _proc_start_set = 1;
    }
}

static void rp_process_uptime_init(void)
{
    struct timespec ts;

    if (_proc_start_set)
        return;                 /* already stamped; later contexts/threads no-op */

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return;                 /* leave unset; the lazy fallback below still applies */

    _proc_start_ts  = ts;
    _proc_start_set = 1;

    pthread_atfork(NULL, NULL, _proc_uptime_atfork_child);
}

static double _get_process_uptime_secs(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return 0.0;
    /* Fallback only: reached if rp_process_uptime_init() never ran or its
       clock_gettime() failed.  Poor (first call reads 0) but not garbage. */
    if (!_proc_start_set) {
        _proc_start_ts = ts;
        _proc_start_set = 1;
    }
    return (double)(ts.tv_sec  - _proc_start_ts.tv_sec)
         +         (ts.tv_nsec - _proc_start_ts.tv_nsec) / 1e9;
}

duk_ret_t duk_process_uptime(duk_context *ctx)
{
    duk_push_number(ctx, _get_process_uptime_secs());
    return 1;
}

duk_ret_t duk_process_system_uptime(duk_context *ctx)
{
    duk_push_number(ctx, _get_system_uptime_secs());
    return 1;
}

/* --------------- getCpuInfo --------------- */
/* Returns array of { model, speed (MHz), times: {user, nice, sys, idle, irq} }.
   Times are in milliseconds, matching node's os.cpus() convention. */
static int _push_cpu_info(duk_context *ctx)
{
    long hz = sysconf(_SC_CLK_TCK);
    double mul = (hz > 0) ? (1000.0 / (double)hz) : 10.0;
    duk_push_array(ctx);
    int n_cpu = 0;

#ifdef __APPLE__
    {
        char model[256] = {0};
        size_t modlen = sizeof(model) - 1;
        sysctlbyname("machdep.cpu.brand_string", model, &modlen, NULL, 0);

        uint64_t freq_hz = 0;
        size_t freqlen = sizeof(freq_hz);
        /* hw.cpufrequency_max is missing on Apple Silicon; fall back to
           hw.cpufrequency, and to 0 if neither responds. */
        if (sysctlbyname("hw.cpufrequency_max", &freq_hz, &freqlen, NULL, 0) != 0) {
            freqlen = sizeof(freq_hz);
            sysctlbyname("hw.cpufrequency", &freq_hz, &freqlen, NULL, 0);
        }
        int mhz = (int)(freq_hz / 1000000);

        processor_cpu_load_info_t cpuload;
        mach_msg_type_number_t infoCount = 0;
        natural_t processor_count = 0;
        if (host_processor_info(mach_host_self(), PROCESSOR_CPU_LOAD_INFO,
                                &processor_count,
                                (processor_info_array_t *)&cpuload,
                                &infoCount) == KERN_SUCCESS) {
            for (natural_t i = 0; i < processor_count; i++) {
                duk_push_object(ctx);
                duk_push_string(ctx, model[0] ? model : "unknown");
                duk_put_prop_string(ctx, -2, "model");
                duk_push_int(ctx, mhz);
                duk_put_prop_string(ctx, -2, "speed");
                duk_push_object(ctx);
                duk_push_number(ctx, (double)cpuload[i].cpu_ticks[CPU_STATE_USER]   * mul);
                duk_put_prop_string(ctx, -2, "user");
                duk_push_number(ctx, 0.0); /* macOS doesn't expose nice */
                duk_put_prop_string(ctx, -2, "nice");
                duk_push_number(ctx, (double)cpuload[i].cpu_ticks[CPU_STATE_SYSTEM] * mul);
                duk_put_prop_string(ctx, -2, "sys");
                duk_push_number(ctx, (double)cpuload[i].cpu_ticks[CPU_STATE_IDLE]   * mul);
                duk_put_prop_string(ctx, -2, "idle");
                duk_push_number(ctx, 0.0); /* macOS doesn't expose irq separately */
                duk_put_prop_string(ctx, -2, "irq");
                duk_put_prop_string(ctx, -2, "times");
                duk_put_prop_index(ctx, -2, (duk_uarridx_t)i);
            }
            vm_deallocate(mach_task_self(),
                          (vm_address_t)cpuload,
                          (vm_size_t)(infoCount * sizeof(integer_t)));
            n_cpu = (int)processor_count;
        }
    }
#elif defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__) || defined(__DragonFly__)
    {
        int ncpu = 0;
        size_t len = sizeof(ncpu);
        if (sysctlbyname("hw.ncpu", &ncpu, &len, NULL, 0) != 0 || ncpu < 1)
            ncpu = (int)sysconf(_SC_NPROCESSORS_ONLN);
        if (ncpu < 1) ncpu = 1;

        char model[256] = {0};
        size_t modlen = sizeof(model) - 1;
        sysctlbyname("hw.model", model, &modlen, NULL, 0);

        int mhz = 0;
        size_t freqlen = sizeof(mhz);
        /* dev.cpu.0.freq is in MHz on FreeBSD. */
        sysctlbyname("dev.cpu.0.freq", &mhz, &freqlen, NULL, 0);

        /* kern.cp_times: long[CPUSTATES * ncpu]; CPUSTATES is 5 on
           {Free,Open,Net,Dragon}BSD with layout USER, NICE, SYS, INTR, IDLE. */
        size_t cp_len = sizeof(long) * (size_t)CPUSTATES * (size_t)ncpu;
        long *cp_times = (long*)malloc(cp_len);
        if (cp_times && sysctlbyname("kern.cp_times", cp_times, &cp_len, NULL, 0) == 0) {
            for (int i = 0; i < ncpu; i++) {
                long *t = &cp_times[i * CPUSTATES];
                duk_push_object(ctx);
                duk_push_string(ctx, model[0] ? model : "unknown");
                duk_put_prop_string(ctx, -2, "model");
                duk_push_int(ctx, mhz);
                duk_put_prop_string(ctx, -2, "speed");
                duk_push_object(ctx);
                duk_push_number(ctx, (double)t[CP_USER] * mul);
                duk_put_prop_string(ctx, -2, "user");
                duk_push_number(ctx, (double)t[CP_NICE] * mul);
                duk_put_prop_string(ctx, -2, "nice");
                duk_push_number(ctx, (double)t[CP_SYS]  * mul);
                duk_put_prop_string(ctx, -2, "sys");
                duk_push_number(ctx, (double)t[CP_IDLE] * mul);
                duk_put_prop_string(ctx, -2, "idle");
                duk_push_number(ctx, (double)t[CP_INTR] * mul);
                duk_put_prop_string(ctx, -2, "irq");
                duk_put_prop_string(ctx, -2, "times");
                duk_put_prop_index(ctx, -2, (duk_uarridx_t)i);
            }
            n_cpu = ncpu;
        }
        if (cp_times) free(cp_times);
    }
#elif __linux__
    {
        FILE *f = fopen("/proc/stat", "r");
        if (f) {
            char line[512];
            duk_uarridx_t idx = 0;
            while (fgets(line, sizeof(line), f)) {
                int cpu_n;
                unsigned long long user, nice, sys, idle, iowait, irq, softirq;
                /* /proc/stat's first line is the aggregate `cpu ` (no
                   number).  Without this guard, sscanf would skip the
                   leading whitespace and parse the first per-cpu
                   number as cpu_n, double-counting one entry. */
                if (line[0] != 'c' || line[1] != 'p' || line[2] != 'u'
                    || line[3] < '0' || line[3] > '9')
                    continue;
                if (sscanf(line, "cpu%d %llu %llu %llu %llu %llu %llu %llu",
                           &cpu_n, &user, &nice, &sys, &idle, &iowait, &irq, &softirq) >= 5) {
                    duk_push_object(ctx);
                    duk_push_string(ctx, "unknown"); duk_put_prop_string(ctx, -2, "model");
                    duk_push_int(ctx, 0); duk_put_prop_string(ctx, -2, "speed");
                    duk_push_object(ctx);
                    duk_push_number(ctx, (double)user * mul); duk_put_prop_string(ctx, -2, "user");
                    duk_push_number(ctx, (double)nice * mul); duk_put_prop_string(ctx, -2, "nice");
                    duk_push_number(ctx, (double)sys  * mul); duk_put_prop_string(ctx, -2, "sys");
                    duk_push_number(ctx, (double)idle * mul); duk_put_prop_string(ctx, -2, "idle");
                    duk_push_number(ctx, (double)irq  * mul); duk_put_prop_string(ctx, -2, "irq");
                    duk_put_prop_string(ctx, -2, "times");
                    duk_put_prop_index(ctx, -2, idx++);
                    n_cpu++;
                }
            }
            fclose(f);
        }
        /* Fill in model + speed from /proc/cpuinfo (best-effort). */
        if (n_cpu > 0) {
            f = fopen("/proc/cpuinfo", "r");
            if (f) {
                char line[512];
                char *model = NULL;
                double mhz = 0;
                duk_uarridx_t idx = 0;
                while (fgets(line, sizeof(line), f)) {
                    if (strncmp(line, "model name", 10) == 0) {
                        char *p = strchr(line, ':');
                        if (p) {
                            p++;
                            while (*p == ' ' || *p == '\t') p++;
                            char *end = p + strlen(p);
                            while (end > p && (end[-1] == '\n' || end[-1] == ' ')) end--;
                            free(model);
                            model = strndup(p, end - p);
                        }
                    } else if (strncmp(line, "cpu MHz", 7) == 0) {
                        char *p = strchr(line, ':');
                        if (p) mhz = strtod(p + 1, NULL);
                    } else if (line[0] == '\n' || strncmp(line, "processor", 9) == 0) {
                        if (idx > 0 && (model || mhz > 0)) {
                            duk_get_prop_index(ctx, -1, idx - 1);
                            if (model) {
                                duk_push_string(ctx, model);
                                duk_put_prop_string(ctx, -2, "model");
                            }
                            if (mhz > 0) {
                                duk_push_int(ctx, (int)(mhz + 0.5));
                                duk_put_prop_string(ctx, -2, "speed");
                            }
                            duk_pop(ctx);
                        }
                        if (strncmp(line, "processor", 9) == 0) idx++;
                    }
                }
                if (idx > 0 && (model || mhz > 0) && (idx - 1) < (duk_uarridx_t)n_cpu) {
                    duk_get_prop_index(ctx, -1, idx - 1);
                    if (model) {
                        duk_push_string(ctx, model);
                        duk_put_prop_string(ctx, -2, "model");
                    }
                    if (mhz > 0) {
                        duk_push_int(ctx, (int)(mhz + 0.5));
                        duk_put_prop_string(ctx, -2, "speed");
                    }
                    duk_pop(ctx);
                }
                free(model);
                fclose(f);
            }
        }
    }
#endif

    /* Fallback: one stub entry per logical CPU. */
    if (n_cpu == 0) {
        long n = sysconf(_SC_NPROCESSORS_ONLN);
        if (n < 1) n = 1;
        for (long i = 0; i < n; i++) {
            duk_push_object(ctx);
            duk_push_string(ctx, "unknown"); duk_put_prop_string(ctx, -2, "model");
            duk_push_int(ctx, 0);            duk_put_prop_string(ctx, -2, "speed");
            duk_push_object(ctx);
            duk_push_number(ctx, 0); duk_put_prop_string(ctx, -2, "user");
            duk_push_number(ctx, 0); duk_put_prop_string(ctx, -2, "nice");
            duk_push_number(ctx, 0); duk_put_prop_string(ctx, -2, "sys");
            duk_push_number(ctx, 0); duk_put_prop_string(ctx, -2, "idle");
            duk_push_number(ctx, 0); duk_put_prop_string(ctx, -2, "irq");
            duk_put_prop_string(ctx, -2, "times");
            duk_put_prop_index(ctx, -2, (duk_uarridx_t)i);
        }
    }
    return 1;
}

duk_ret_t duk_process_get_cpu_info(duk_context *ctx)
{
    return _push_cpu_info(ctx);
}

duk_ret_t duk_process_set_max_mem(duk_context *ctx)
{
#ifdef __APPLE__
    /* macOS aliases RLIMIT_AS to RLIMIT_RSS and does not enforce it;
       bare-metal Darwin silently no-ops, Virtualization.framework guests
       (VMAPPLE kernel) reject finite values with EINVAL. Fail loudly so
       callers know the limit is not being applied. */
    RP_THROW(ctx, "process.setMaxMem - not supported on macOS: the kernel does not enforce per-process memory limits (RLIMIT_AS is a no-op on Darwin)");
#endif
    double mb=0;
    const char *perc;
    struct rlimit limit;

    if(duk_is_string(ctx, 0))
    {
        char *end;
        double pc;

        perc = duk_get_string(ctx, 0);
        if(perc[strlen(perc)-1] != '%')
        RP_THROW(ctx, "process.setMaxMem - string argument must be a percentage greater than 0 and less than \"100%\"");
        pc = strtod(perc, &end);
        if(pc==0.0)
            RP_THROW(ctx, "process.setMaxMem - string argument must be a percentage greater than 0 and less than \"100%\"");
        if(pc > 100.0)
            RP_THROW(ctx, "process.setMaxMem - string argument must be a percentage greater than 0 and less than \"100%\"");

        mb = pc * _get_total_mem()/104857600;
    }
    else if (duk_is_number(ctx,0))
        mb = duk_get_number(ctx, 0);
    else
        RP_THROW(ctx, "process.setMaxMem - argument must be a number(MB) or a string ending in '%'(percentage of total system memory)");

    // Set the limit for virtual memory
    limit.rlim_cur = (rlim_t)(mb * 1048576.0);
    limit.rlim_max = (rlim_t)(mb * 1048576.0);

    if (setrlimit(RLIMIT_AS, &limit) != 0) {
        RP_THROW(ctx, "process.setMaxMem - Failed to set Max");
    }

    duk_push_number(ctx, mb);
    return 1;
}


static int rp_exit_silent_cb(void) { return 0; }  /* silent unwind */

duk_ret_t duk_process_exit(duk_context *ctx)
{
    int exitval=duk_get_int_default(ctx,0,0);

    /* If we're inside the main event_base_loop (called from a JS callback
       dispatched by setInterval/setTimeout/server/ws/etc):
         1. Set rp_exit_pending and loopbreak so main()'s do-while breaks
            out and duk_rp_exit runs from outside any event_base_loop.
         2. Arm duk_cancel(0, silent_cb) so the bytecode-interrupt path
            in this pthread unwinds the calling JS frame silently via
            DUK_LJ_TYPE_RETURN — code after process.exit() in the same
            callback (and in callers up to entry_act) does NOT run, and
            try/catch around the call sees nothing (it's a return-style
            unwind, not a throw).  Workers run on other pthreads with
            their own TLS slot and are unaffected. */
    if(rp_in_main_loop)
    {
        rp_request_exit(exitval);
        duk_cancel(ctx, 0, rp_exit_silent_cb);
        return 0;
    }

    /* Top-level script, REPL .exit, error paths — not nested inside
       event_base_loop, so the original synchronous teardown is safe. */
    duk_rp_exit(ctx, exitval);
    return 0;
}

duk_ret_t duk_process_getpid(duk_context *ctx)
{
    duk_push_int(ctx, (duk_int_t)getpid());
    return 1;
}

duk_ret_t duk_process_getppid(duk_context *ctx)
{
    duk_push_int(ctx, (duk_int_t)getppid());
    return 1;
}

duk_ret_t duk_process_setproctitle(duk_context *ctx)
{
    const char *proctitle = REQUIRE_UTF8(ctx, 0, "setProcTitle: argument must be a String");

    if(strlen(proctitle) > 255)
        RP_THROW(ctx, "setProcTitle: String length must be less than 255 characters");

    setproctitle("%s", proctitle);
    return 0;
}

duk_ret_t duk_rp_realpath(duk_context *ctx)
{
    const char *path = REQUIRE_UTF8(ctx, 0, "realPath requires a String as its sole parameter");
    char respath[PATH_MAX];

    errno=0;
    if(!realpath(path,respath))
        RP_THROW(ctx, "realPath: %s\n", strerror(errno));

#ifdef __CYGWIN__
    {
        char convpath[PATH_MAX];
        if (rp_cygwin_to_posixpath(respath, convpath, sizeof(convpath)))
            strcpy(respath, convpath);
    }
#endif

    duk_push_string(ctx, respath);
    return 1;
}


/* Byte offset of the first sequence in s[0..len) that duktape's string
   walker (duk_unicode_decode_xutf8) would reject, or -1 if the bytes are
   safe.  Duktape accepts "extended UTF-8" and consumes continuation
   bytes WITHOUT validating them, so only three shapes ever fail: a bare
   continuation byte (0x80-0xBF) in lead position, 0xFF as a lead, and a
   lead whose sequence runs past the end of the string.  This check
   mirrors those rules exactly -- no more, no less -- so a string that
   passes can never make a JS string operation throw, and a string that
   duktape tolerates is never altered. */
ssize_t duk_rp_utf8_invalid_at(const char *s, duk_size_t len)
{
    const unsigned char *p = (const unsigned char *)s;
    duk_size_t i = 0;

    while (i < len)
    {
        unsigned char c = p[i];

        if (c < 0x80)
        {
            /* ascii fast path: word-at-a-time (memcpy handles alignment) */
            while (i + sizeof(size_t) <= len)
            {
                size_t w;
                memcpy(&w, p + i, sizeof(size_t));
                if (w & ((size_t)0x8080808080808080ULL))
                    break;
                i += sizeof(size_t);
            }
            if (i < len && p[i] < 0x80)
                i++;
        }
        else if (c < 0xc0 || c == 0xff)
            return (ssize_t)i;              /* bare continuation / 0xff lead */
        else
        {
            /* lead byte: 0xC0-0xFE, 1-6 continuation bytes (duktape
               consumes them blindly; we do the same) */
            int n = (c < 0xe0) ? 1 : (c < 0xf0) ? 2 : (c < 0xf8) ? 3 :
                    (c < 0xfc) ? 4 : (c < 0xfe) ? 5 : 6;
            if (i + 1 + (duk_size_t)n > len)
                return (ssize_t)i;          /* truncated at end */
            i += 1 + (duk_size_t)n;
        }
    }
    return -1;
}

/* Push s[0..len) as a JS string.  When the bytes pass
   duk_rp_utf8_invalid_at() -- the overwhelmingly common case -- this is
   exactly duk_push_lstring: no copy, no allocation.  Otherwise a
   sanitized copy is pushed in which each offending byte (or truncated
   trailing sequence) becomes U+FFFD, so the result is always safe for
   every JS string operation.  For text crossing a boundary rampart does
   not control: SQL fields, file reads, network bodies. */
const char *duk_rp_push_lstring_safe(duk_context *ctx, const char *s, duk_size_t len)
{
    ssize_t bad;
    const unsigned char *p;
    char *out = NULL, *o;
    duk_size_t i;
    const char *ret;

    if (!s || !len)
        return duk_push_lstring(ctx, s ? s : "", 0);

    bad = duk_rp_utf8_invalid_at(s, len);
    if (bad < 0)
        return duk_push_lstring(ctx, s, len);

    /* worst case every byte becomes 3-byte U+FFFD */
    REMALLOC(out, len * 3);
    memcpy(out, s, (size_t)bad);
    o = out + bad;
    p = (const unsigned char *)s;
    i = (duk_size_t)bad;
    while (i < len)
    {
        unsigned char c = p[i];

        if (c < 0x80)
            *o++ = (char)c, i++;
        else if (c < 0xc0 || c == 0xff)
        {
            memcpy(o, "\xef\xbf\xbd", 3);       /* U+FFFD */
            o += 3;
            i++;
        }
        else
        {
            int n = (c < 0xe0) ? 1 : (c < 0xf0) ? 2 : (c < 0xf8) ? 3 :
                    (c < 0xfc) ? 4 : (c < 0xfe) ? 5 : 6;
            if (i + 1 + (duk_size_t)n > len)
            {
                memcpy(o, "\xef\xbf\xbd", 3);   /* truncated tail */
                o += 3;
                i = len;
            }
            else
            {
                memcpy(o, p + i, (size_t)(1 + n));
                o += 1 + n;
                i += 1 + (duk_size_t)n;
            }
        }
    }
    ret = duk_push_lstring(ctx, out, (duk_size_t)(o - out));
    free(out);
    return ret;
}

void duk_rp_toHex(duk_context *ctx, duk_idx_t idx, int ucase)
{
    unsigned char *buf,*end;
    char *out=NULL,*p;
    duk_size_t sz;
    if (ucase)
        ucase=7;
    else
        ucase=39;

    idx=duk_normalize_index(ctx, idx);

    /* A Uint8Array, ArrayBuffer or node Buffer is a buffer *object*, not a
       plain buffer.  duk_to_buffer() string-coerces such objects, so hexify()
       used to return the hex of the literal text "[object Uint8Array]" -- a
       silently wrong answer -- and threw "cannot string coerce Symbol" when the
       first byte happened to look like a duktape symbol marker (0x80-0x82,
       0xff).  Take the bytes directly whenever the value already has buffer
       data; only genuine strings/numbers need coercing. */
    if(!duk_is_buffer_data(ctx, idx))
    {
        (void)duk_rp_utf8_lstring(ctx, idx, NULL); /* a string: its UTF-8 bytes */
        duk_to_buffer(ctx,idx,&sz);
    }

    buf=(unsigned char *)duk_get_buffer_data(ctx,idx,&sz);

    end=buf+sz;
    REMALLOC(out,sz*2);

    p=out;
    /* conver to lowercase hex */
    while(buf<end)
    {
        int nibval;

        nibval=*buf/16 + 48;
        if(nibval>57) nibval+=ucase;
        *p=nibval;
        p++;

        nibval=*buf%16 +48;
        if(nibval>57) nibval+=ucase;
        *p=nibval;
        p++;

        buf++;
    }
    duk_push_lstring(ctx,out,sz*2);
    duk_replace(ctx,idx);
    free(out);
}

duk_ret_t duk_rp_hexify(duk_context *ctx)
{
    if(duk_get_boolean(ctx,1))
    {
        duk_pop(ctx);
        duk_rp_toHex(ctx,0,1);
    }
    else
    {
        duk_pop(ctx);
        duk_rp_toHex(ctx,0,0);
    }
    return 1;
}

#define hextonib(bval) ({\
    int bv=(bval);\
    if(bv>96)bv-=32;\
    if(bv>64&&bv<71) bv-=55;\
    else if(bv>47&&bv<58)bv-=48;\
    else RP_THROW(ctx,"hexToBuf(): invalid input");\
    (unsigned char) bv;\
})

void duk_rp_hexToBuf(duk_context *ctx, duk_idx_t idx)
{
    const char *s=duk_require_string(ctx,idx);
    size_t len=strlen(s);
    unsigned char *buf;

    len++; /* if have an extra nibble, round up */
    len/=2;

    buf=(unsigned char*)duk_push_fixed_buffer(ctx,(duk_size_t)len);

    while(*s)
    {
        unsigned char bval;

        bval=16*hextonib((int)*s);
        s++;

        if(*s)
        {
            bval+=hextonib((int)*s);
            s++;
        }
        *buf=bval;
        buf++;
    }
}

duk_ret_t duk_rp_dehexify(duk_context *ctx)
{
    duk_rp_hexToBuf(ctx,0);
    return 1;
}



/* ********************* process.exit, process.env and others********************** *
   process.args is in main
*/
void duk_process_init(duk_context *ctx)
{
    int i=0;
    char *env;

    /* Stamp the process.uptime() origin.  Guarded internally so only the
       first context (built at startup) sets it; per-thread contexts and
       forked children are handled there. */
    rp_process_uptime_init();

    home_dir=getenv("HOME");
#ifdef __CYGWIN__
    {
        static char _homedir_conv[PATH_MAX];
        if (home_dir && rp_cygwin_to_posixpath(home_dir, _homedir_conv, sizeof(_homedir_conv)))
            home_dir = _homedir_conv;
    }
#endif
#ifdef _WIN32
    /* HOME is usually unset on Windows; use the profile directory, with
       '/' separators like every other path rampart builds */
    {
        static char _homedir_win[PATH_MAX];
        if (!home_dir)
            home_dir = getenv("USERPROFILE");
        if (home_dir)
        {
            snprintf(_homedir_win, sizeof(_homedir_win), "%s", home_dir);
            home_dir = rpc_slashify(_homedir_win);
        }
    }
#endif

    if ( !home_dir || rp_access(home_dir, R_OK)==-1 )
    {
        home_dir="/tmp";
        if(rp_access(home_dir, R_OK)==-1)
            home_dir=NULL;
    }

    rampart_path=getenv("RAMPART_PATH");
    if(rampart_path && rp_access(rampart_path, R_OK)==-1)
        rampart_path=NULL;

    duk_push_global_object(ctx);
    /* get global symbol "process" */
    if(!duk_get_prop_string(ctx,-1,"process"))
    {
        duk_pop(ctx);
        duk_push_object(ctx);
    }

    duk_push_object(ctx); /* process.env */

    while ( (env=environ[i]) != NULL )
    {
        int len;
        char *val=strchr(env,'=');

        if(val)
        {
            len=val-env;
            val++;
            duk_push_lstring(ctx,env,(duk_size_t)len);
            duk_push_string(ctx,val);
            duk_put_prop(ctx,-3);
        }
        i++;
    }
#ifdef _WIN32
    /* Windows environment variable names are case-insensitive ("Path" and
       "PATH" are the same variable), so make process.env lookups, sets and
       deletes match an existing name regardless of case, as Node does.  The
       object keeps the names as Windows spells them. */
    if( duk_peval_string(ctx,
        "(function(env){\n"
        "  var has = Object.prototype.hasOwnProperty;\n"
        "  function name(t, p) {\n"
        "    if (typeof p != 'string' || has.call(t, p)) return p;\n"
        "    var u = p.toUpperCase();\n"
        "    for (var k in t) if (k.toUpperCase() === u) return k;\n"
        "    return p;\n"
        "  }\n"
        "  return new Proxy(env, {\n"
        "    get: function(t, p) { return t[name(t, p)]; },\n"
        "    set: function(t, p, v) { t[name(t, p)] = v; return true; },\n"
        "    has: function(t, p) { return name(t, p) in t; },\n"
        "    deleteProperty: function(t, p) { return delete t[name(t, p)]; }\n"
        "  });\n"
        "})") == 0 )
    {
        duk_pull(ctx, -2);           /* [ ..., wrapfn, env ] */
        duk_call(ctx, 1);            /* [ ..., proxy ] */
    }
    else
        duk_pop(ctx);                /* the error; keep the plain object */
#endif
    duk_put_prop_string(ctx,-2,"env");

    duk_push_c_function(ctx, duk_process_get_total_mem, 0);
    duk_put_prop_string(ctx,-2,"getTotalMem");
    duk_push_c_function(ctx, duk_process_get_free_mem, 0);
    duk_put_prop_string(ctx,-2,"getFreeMem");
    duk_push_c_function(ctx, duk_process_uptime, 0);
    duk_put_prop_string(ctx,-2,"uptime");
    /* systemUptime: seconds since OS boot.  Was historically called
       'uptime' but that name collides with node's process.uptime()
       which means process-lifetime — uptime() now returns the
       node-compatible meaning. */
    duk_push_c_function(ctx, duk_process_system_uptime, 0);
    duk_put_prop_string(ctx,-2,"systemUptime");
    duk_push_c_function(ctx, duk_process_get_cpu_info, 0);
    duk_put_prop_string(ctx,-2,"getCpuInfo");
    duk_push_c_function(ctx, duk_process_set_max_mem,1);
    duk_put_prop_string(ctx,-2,"setMaxMem");

    duk_push_int(ctx, (int)sysconf(_SC_NPROCESSORS_ONLN));
    duk_put_prop_string(ctx,-2,"nCpu");

    duk_push_c_function(ctx,duk_process_exit,1);
    duk_put_prop_string(ctx,-2,"exit");
    duk_push_c_function(ctx,duk_process_getpid,0);
    duk_put_prop_string(ctx,-2,"getpid");
    duk_push_c_function(ctx,duk_process_getppid,0);
    duk_put_prop_string(ctx,-2,"getppid");
    duk_push_c_function(ctx,duk_process_setproctitle,1);
    duk_put_prop_string(ctx,-2,"setProcTitle");

    {   /* add process.argv */
        int i=0;
        char *s;
        RPPATH rp={{0}};
        char *module_name[]={
            "rampart-server.so",
            "rampart-sql.so",
            "rampart-lmdb.so",
            "rampart-redis.so",
            "rampart-cmark.so",
            "rampart-curl.so",
            "rampart-python.so",
            "rampart-robots.so",
            "rampart-crypto.so",
            "rampart-html.so",
            "rampart-net.so",
            NULL
        };


        duk_push_array(ctx); /* process.argv */

        for (i=0;i<rampart_argc;i++)
        {
#ifdef __CYGWIN__
            /* argv0 has been converted to /c/... form in main() */
            duk_push_string(ctx, (i == 0) ? argv0 : rampart_argv[i]);
#else
            duk_push_string(ctx,rampart_argv[i]);
#endif
            duk_put_prop_index(ctx,-2,(duk_uarridx_t)i);
        }
        duk_put_prop_string(ctx,-2,"argv");

#ifdef __CYGWIN__
        duk_push_string(ctx, argv0);
#else
        duk_push_string(ctx,rampart_argv[0]);
#endif
        duk_put_prop_string(ctx,-2,"argv0");

        duk_push_string(ctx,RP_script_path);
        duk_put_prop_string(ctx,-2,"scriptPath");

        if(RP_script)
        {
            duk_push_string(ctx,RP_script);
            duk_put_prop_string(ctx,-2,"script");

            s=strrchr(RP_script, '/');
            if(s)
            {
                duk_push_string(ctx, s+1);
                duk_put_prop_string(ctx,-2,"scriptName");
            }
            else
            {
                duk_push_string(ctx,RP_script);
                duk_put_prop_string(ctx,-2,"scriptName");
            }
        }
        else
        {
            duk_push_string(ctx,"");
            duk_put_prop_string(ctx,-2,"script");

            duk_push_string(ctx, "");
            duk_put_prop_string(ctx,-2,"scriptName");
        }

        duk_push_string(ctx, rampart_dir); //set from executable path - '/bin$' if present
        duk_put_prop_string(ctx, -2, "installPath");

        duk_push_string(ctx, rampart_bin); //set from executable path - including '/bin' if present
        duk_put_prop_string(ctx, -2, "installPathBin");

        duk_push_string(ctx, rampart_exec);
        duk_put_prop_string(ctx, -2, "installPathExec");

        // find a module, any module
        i=0;
        while(module_name[i])
        {
            rp=rp_find_path(module_name[i], "modules/", "lib/rampart_modules/");

            if(strlen(rp.path))
                break;
            i++;
        }
        if(strlen(rp.path))
        {
            s=strrchr(rp.path,'/');
            s[0]='\0';
            strcpy(modules_dir, rp.path);
        }
        else if (rp_has_zip_payload && rp_zip_init() == 0)
        {
            /* No on-disk module found, but we have a bundle.  Check the
               appended zip for any of the same module names; if found,
               expose ":zip:" as modulesPath so idioms like
                   process.modulesPath + "/rampart-foo.js"
               (notably rampart-sqlUpdate.js's launchUpdater) resolve into
               the bundle instead of falling through to a nonexistent
               on-disk path.  Modules ship at the zip root, so a direct
               resolve by bare name works. */
            i=0;
            modules_dir[0]='\0';
            while (module_name[i])
            {
                if (rp_zip_resolve(module_name[i]) != NULL)
                {
                    strcpy(modules_dir, ":zip:");
                    break;
                }
                i++;
            }
        }
        else
            modules_dir[0]='\0';

        duk_push_string(ctx, modules_dir);
        duk_put_prop_string(ctx, -2, "modulesPath");
    }

    duk_put_prop_string(ctx,-2,"process");
    duk_pop(ctx);
}


/* **************************************************************************
   This url(en|de)code is public domain from https://www.geekhideout.com/urlcode.shtml
   ************************************************************************** */

/* Converts a hex character to its integer value */

static char from_hex(char ch)
{
    return isdigit(ch) ? ch - '0' : tolower(ch) - 'a' + 10;
}

/* Converts an integer value to its hex character*/
static char to_hex(char code)
{
    static char hex[] = "0123456789abcdef";
    return hex[code & 15];
}

/* Returns a url-encoded version of str */
/* IMPORTANT: be sure to free() the returned string after use */
char *duk_rp_url_encode(char *str, int len)
{
    char *pstr = str, *buf = NULL, *pbuf = NULL;

    if (len < 0)
        len = strlen(str);

    /* size from len: str may hold a NUL before len (strlen would under-allocate) */
    REMALLOC(buf, (size_t)len * 3 + 1);
    pbuf = buf;

    while (len)
    {
        /* ASCII only: isalnum() is true for bytes over 127 in some locales (macOS) */
        if ((!(*pstr & 0x80) && isalnum((unsigned char)*pstr)) || *pstr == '-' || *pstr == '_' || *pstr == '.' || *pstr == '~')
            *pbuf++ = *pstr;
        else if (*pstr == ' ')
            *pbuf++ = '+';
        else
            *pbuf++ = '%', *pbuf++ = to_hex(*pstr >> 4), *pbuf++ = to_hex(*pstr & 15);
        pstr++;
        len--;
    }
    *pbuf = '\0';
    return buf;
}

/* Returns a url-decoded version of str.  New length is put in *len */
/* IMPORTANT: be sure to free() the returned string after use */
char *duk_rp_url_decode(char *str, int *len)
{
    int i=*len;
    char *pstr = str, *buf = NULL, *pbuf = NULL;

    if (i < 0)
        i = strlen(str);

    /* decoding never lengthens: i bytes in, at most i bytes out.  Sizing
       from strlen(str) instead overflowed whenever str held a NUL before
       *len (e.g. an empty query element). */
    REMALLOC(buf, (size_t)i + 1);
    pbuf = buf;

    *len=0;
    while (i)
    {
        if (*pstr == '%' && i > 2)
        {
            *pbuf++ = from_hex(pstr[1]) << 4 | from_hex(pstr[2]);
            pstr += 2;
            i -= 2;
        }
        else if (*pstr == '+')
        {
            *pbuf++ = ' ';
        }
        else
        {
            *pbuf++ = *pstr;
        }
        pstr++;
        (*len)++;
        i--;
    }
    *pbuf = '\0';
    return buf;
}
/* **************************************************************************
   END url(en|de)code, public domain from https://www.geekhideout.com/urlcode.shtml
   ************************************************************************** */

/* **************** object to http query string ********************************* */

const char *duk_curl_to_strOrJSON(duk_context *ctx, duk_idx_t idx)
{
    if (duk_is_object(ctx, idx))
    {
        const char *s;
        duk_dup(ctx, idx);
        s = duk_rp_json_encode_utf8(ctx, -1);
        return s;
    }
    /* expecting a translation (as above) or a copy on the stack */
    duk_dup(ctx, idx);
    return duk_rp_to_utf8_string(ctx, -1);
}


/* *****************************************************
   serialize object to query string
   return val needs to be freed
   ***************************************************** */
char *duk_rp_object2querystring(duk_context *ctx, duk_idx_t qsidx, int atype)
{
    int i = 0;
    char *ret = (char *)NULL, *s;

    i = 0;
    if (duk_is_object(ctx, qsidx) && !duk_is_array(ctx, qsidx))
    {

        duk_enum(ctx, qsidx, DUK_ENUM_SORT_ARRAY_INDICES);
        while (duk_next(ctx, -1, 1))
        {
            const char *stv; /* value from stack */
            stv = duk_rp_to_utf8_string(ctx, -2);
            //s=curl_easy_escape(curl,stv,0);
            s = duk_rp_url_encode((char *)stv,-1);
            if (i)
                ret = strjoin(ret, s, '&');
            else
                ret = strdup(s);
            /* don't free s just yet */

            if (atype != ARRAYJSON && duk_is_array(ctx, -1))
            {
                int j = 0;
                char *v = (char *)NULL;
                while (duk_has_prop_index(ctx, -1, j))
                {

                    duk_get_prop_index(ctx, -1, j);
                    stv = duk_curl_to_strOrJSON(ctx, -1);
                    v = duk_rp_url_encode((char *)stv,-1);
                    duk_pop_2(ctx); /* get_prop_index and strOrJson both leave items on stack */
                    switch (atype)
                    {

                        /* var1[]=a&var1[]=b */
                    case ARRAYBRACKETREPEAT:
                    {
                        if (!j)
                        {
                            s = strcatdup(s, "%5B%5D");
                            ret = strcatdup(ret, "%5B%5D");
                        }
                        /* no break, fall through */
                    }

                    /* var1=a&var1=b */
                    case ARRAYREPEAT:
                    {
                        if (j)
                            ret = strjoin(ret, s, '&');

                        ret = strjoin(ret, v, '=');
                        break;
                    }

                    case ARRAYCOMMA:
                        /* var1=a,b */
                        {
                            if (j)
                                ret = strjoin(ret, v, ',');
                            else
                                ret = strjoin(ret, v, '=');

                            break;
                        }
                    }
                    free(v);
                    j++;
                }
                free(s);
            }
            else
            {
                free(s);
                //curl_free(s);
                stv = duk_curl_to_strOrJSON(ctx, -1);

                //s=curl_easy_escape(curl,stv,0);
                s = duk_rp_url_encode((char *)stv,-1);
                ret = strjoin(ret, s, '=');
                duk_pop(ctx); /* duk_curl_to_strOrJSON */
                //curl_free(s);
                free(s);
            }

            i = 1;
            duk_pop_2(ctx);
        } /* while */
    }

    return (ret);
}

/* ************** query to object **************** */

void duk_rp_push_lstring_or_jsonob(duk_context *ctx, char *s, size_t l)
{

    if(
        ( *s=='{' && *(s+l-1)=='}')
        ||
        ( *s=='[' && *(s+l-1)==']')
    )
    {
        duk_get_global_string(ctx,"JSON");
        duk_get_prop_string(ctx,-1,"parse");
        duk_remove(ctx,-2);
        duk_push_lstring(ctx,s,l);
        if(duk_pcall(ctx,1) != 0)
        {
            duk_pop(ctx);//remove error
            duk_push_lstring(ctx,s,l); //put string back as is
        }
        return;
    }
    duk_push_lstring(ctx,s,l);
}

/* Get obj[key] only when it is obj's OWN property, pushing the value and
   returning 1; otherwise push nothing and return 0.
   A key naming an inherited property ("__proto__", "toString", ... ) used
   to resolve up the prototype chain, and the value that came back was then
   written into -- modifying Object.prototype or another shared object for
   the whole heap. */
static duk_bool_t q_get_own(duk_context *ctx, duk_idx_t obj_idx, const char *key, duk_size_t keyl)
{
    duk_idx_t oi = duk_normalize_index(ctx, obj_idx);

    duk_push_lstring(ctx, key, keyl);
    duk_get_prop_desc(ctx, oi, 0);      /* pops key, pushes descriptor|undefined */
    if(!duk_is_object(ctx, -1))
    {
        duk_pop(ctx);
        return 0;
    }
    if(duk_get_prop_string(ctx, -1, "value"))
    {
        duk_remove(ctx, -2);            /* drop descriptor, leave value */
        return 1;
    }
    duk_pop_2(ctx);                     /* undefined, descriptor */
    duk_push_lstring(ctx, key, keyl);   /* accessor: read it normally */
    duk_get_prop(ctx, oi);
    return 1;
}

static void pushqelem(duk_context *ctx, char *s, size_t l)
{
    char *key, *eq=(char *)memmem(s,l,"=",1);
    int keyl;

    if (eq)
    {
        int vall;
        char *val;
        duk_size_t arrayi;

        keyl=eq-s;
        vall=l-(keyl+1);

        key = duk_rp_url_decode(s,&keyl); //keyl may be shorter after
        val=duk_rp_url_decode(eq+1,&vall);


        if( keyl > 2 && *(key+keyl-1)==']' && *(key+keyl-2)=='[')
        {   /* its an array with brackets */
            keyl-=2;

            /* put in array from the beginning */
            if(!q_get_own(ctx,-1,key,keyl))
                duk_push_array(ctx);

            arrayi=duk_get_length(ctx,-1);
            duk_rp_push_lstring_or_jsonob(ctx,val,vall);
            duk_put_prop_index(ctx,-2,(duk_uarridx_t)arrayi);
            duk_put_prop_lstring(ctx,-2,key,keyl);
            //printf("array: '%.*s'='%.*s'\n", keyl,key,vall,val);
            goto done;
        }
        //objects, i.e. "?myvar[mykey]=myval"
        if( keyl > 3 && *(key+keyl-1)==']' )
        {
            char *p=key+keyl-3;
            while (p > key)
            {
                if( *p == '[')
                    break;
                p--;
            }
            if( *p == '[')
            {
                *p='\0';
                p++;
                *(key+keyl-1)='\0';
                //"myvar\0mykey\0=myval - where key="myvar", p="mykey", val="myval"
                if(!q_get_own(ctx,-1,key,strlen(key)))
                    duk_push_object(ctx);
                //if it was already loaded as an array, conver to object
                if(duk_is_array(ctx, -1)) {
                    duk_size_t len = duk_get_length(ctx, -1);

                    duk_push_object(ctx);
                    for(arrayi=0; arrayi<len; arrayi++) {
                        duk_get_prop_index(ctx, -2, arrayi);
                        duk_put_prop_index(ctx, -2, arrayi);
                    }
                    duk_remove(ctx, -2);
                }
                //if not an array or object, put it in object as "0"
                else if (!duk_is_object(ctx, -1))
                {
                    duk_push_object(ctx);
                    duk_pull(ctx, -2);
                    duk_put_prop_string(ctx, -2, "0");
                }

                duk_rp_push_lstring_or_jsonob(ctx,val,vall);
                duk_put_prop_string(ctx, -2, p); // {mykey:"myval"}
                duk_put_prop_string(ctx, -2,key);// { myvar: {mykey:"myval"} }
                goto done;
            }
            // no goto done;
        }

        /* check if exists already, if so, make array or use array */
        if(!q_get_own(ctx,-1, key, keyl))
        {
            duk_rp_push_lstring_or_jsonob(ctx,val,vall);
        }
        else
        {
            if(duk_is_object(ctx, -1))
            {
                arrayi=0;
                while (duk_has_prop_index(ctx, -1, arrayi)) {
                    arrayi++;
                    if(arrayi > 4095)
                    {
                        arrayi=0;
                        break;
                    }
                }
            }
            else if(!duk_is_array(ctx,-1))
            {   /* make array and push prev value to index 0 */
                duk_push_array(ctx);
                duk_pull(ctx,-2);
                duk_put_prop_index(ctx,-2,0);
                arrayi=1;
            }
            else
                arrayi=duk_get_length(ctx,-1);

            duk_rp_push_lstring_or_jsonob(ctx,val,vall);
            duk_put_prop_index(ctx,-2,(duk_uarridx_t)arrayi);
        }
        duk_put_prop_lstring(ctx,-2,key,keyl);

        done:
        free(key);
        free(val);
        return;
    }

    // no equals '=' in
    keyl = l;
    key = duk_rp_url_decode(s,&keyl);

    duk_push_true(ctx);
    duk_put_prop_lstring(ctx, -2, key, keyl);

    free(key);

}

void duk_rp_querystring2object(duk_context *ctx, char *q)
{
    char *s=q;

    duk_push_object(ctx);
    /* The old loop incremented before testing, so an empty query read
       past the end of the string (and a leading '&' was taken as data). */
    if(!q)
        return;
    while(*s)
    {
        char *e=s;

        while(*e && *e!='&')
            e++;
        if(e>s)
            pushqelem(ctx,s,(size_t)(e-s));
        if(!*e)
            break;
        s=e+1;
    }
}

duk_ret_t duk_rp_query2o(duk_context *ctx)
{
    char *s= (char *)duk_require_string(ctx,0);
    duk_rp_querystring2object(ctx,s);
    return 1;
}

/* *****************************************
   for use directly in JS
   rampart.objectToQuery({...});
******************************************** */
duk_ret_t duk_rp_object2q(duk_context *ctx)
{
    char *s;
    const char *arraytype=NULL;
    duk_idx_t obj_idx=0, str_idx;
    int atype=ARRAYREPEAT;

    if(duk_is_object(ctx, 0) && !duk_is_function(ctx, 0))
        obj_idx=0;
    else if (duk_is_object(ctx, 1) && !duk_is_array(ctx, -1) && !duk_is_function(ctx, 1))
        obj_idx=1;
    else
        RP_THROW(ctx, "objectToQuery - object required but not provided");

    str_idx =!obj_idx;

    if(duk_is_string(ctx, str_idx))
        arraytype=duk_get_string(ctx, str_idx);

    if (arraytype)
    {
        if (!strcmp("bracket", arraytype))
            atype = ARRAYBRACKETREPEAT;
        else if (!strcmp("comma", arraytype))
            atype = ARRAYCOMMA;
        else if (!strcmp("json", arraytype))
            atype = ARRAYJSON;
    }

    s = duk_rp_object2querystring(ctx, obj_idx, atype);
    duk_push_string(ctx, s);
    free(s);
    return 1;
}

/* export functions in an object to global */
duk_ret_t duk_rp_globalize(duk_context *ctx)
{

    if( duk_is_array(ctx,1) )
    {
        duk_enum(ctx,1,DUK_ENUM_ARRAY_INDICES_ONLY);
        while (duk_next(ctx, -1, 1))
        {
            const char *pname=duk_get_string(ctx,-1);
            duk_get_prop_string(ctx,0,pname);
            duk_put_global_string(ctx,pname);
            duk_pop_2(ctx);
        }
    }
    else
    {
        duk_enum(ctx,0,0);
        while (duk_next(ctx, -1, 1))
        {
            const char *pname=duk_get_string(ctx,-2);
            duk_put_global_string(ctx,pname);
            duk_pop(ctx);
        }
    }
    return 0;
}

/* file utils */

#define getfh_nonull_lock(ctx,idx,func,lock) ({\
    FILE *f=NULL;\
    lock=NULL;\
    if(duk_get_prop_string(ctx, idx, "stream")){\
        const char *s=REQUIRE_STRING(ctx,-1, "error: %s({stream:\"streamName\"},...): streamName must be stdout, stderr, stdin, accessLog or errorLog", func);\
        if (!strcmp(s,"stdout")) {f=stdout;lock=&pflock;}\
        else if (!strcmp(s,"stderr")) {f=stderr;lock=&pflock_err;}\
        else if (!strcmp(s,"stdin")) {f=stdin;lock=NULL;}\
        else if (!strcmp(s,"accessLog")) {f=access_fh;lock=&loglock;}\
        else if (!strcmp(s,"errorLog")) {f=error_fh;lock=&errlock;}\
        else RP_THROW(ctx,"error: %s({stream:\"streamName\"},...): streamName must be stdout, stderr, stdin, accessLog or errorLog", func);\
        duk_pop(ctx);\
    } else {\
        duk_pop(ctx);\
        if( !duk_get_prop_string(ctx,idx,DUK_HIDDEN_SYMBOL("filehandle")) )\
            RP_THROW(ctx,"error %s(): argument is not a file handle",func);\
        f=duk_get_pointer(ctx,-1);\
        duk_pop(ctx);\
        if(f==NULL)\
            RP_THROW(ctx,"error %s(): file handle was previously closed",func);\
    }\
    f;\
})

/* rampart.utils.readFile({
       filename: "./filename", //required
       offset: -20,            //default 0.     Negative number is from end of file.
       length: 50,             //default 0.     If less than 1, length is calculated from position from end of file.
       retString: true         //default false. Normally returns a buffer. String may be truncated if file contains nulls.
   });
    ALSO may be called as:
    rampart.utils.readFile("./filename",-20,50,true,{object_of_params});
    items in object_of_params override primitive parameters
*/
duk_ret_t duk_rp_read_file(duk_context *ctx)
{
    const char *filename=NULL;
    pthread_mutex_t *lock_p=NULL;
    FILE *fp=NULL;
    int64_t offset=0;
    int64_t length=0;
    duk_idx_t obj_idx=-1;
    int retstring=0;
    int close=1;
    void *buf=NULL;
    struct stat filestat;
    size_t off;
    size_t nbytes;

    /* get options in any order*/
    {
        int gotoffset=0;
        duk_idx_t i=0;

        while(i<5)
        {

            if (duk_is_string(ctx,i) )
                filename = duk_rp_utf8_string(ctx, i);
            else if (duk_is_number(ctx,i) )
            {
                if (gotoffset)
                    length=(int64_t) duk_get_number(ctx, i);
                else
                {
                    offset=(int64_t) duk_get_number(ctx, i);
                    gotoffset=1;
                }
            }
            else if (duk_is_boolean(ctx, i))
                retstring=duk_get_boolean(ctx, i);
            else if (duk_is_object(ctx, i))
                obj_idx=i;
            else
                break;
            i++;
        }
    }

    if ( obj_idx != -1)
    {
/* use fread if you want to use filehandle.  This is redundant.
        if( duk_has_prop_string(ctx,obj_idx,DUK_HIDDEN_SYMBOL("filehandle")) )
        {
            fp = getfh_nonull_lock(ctx,obj_idx,"readFile",lock_p);
            close=0;
            rewind(fp);
        }
        else
*/
        {
            if(duk_get_prop_string(ctx, obj_idx, "file"))
            {
                /*
                if(duk_is_object(ctx, -1) && duk_has_prop_string(ctx,-1,DUK_HIDDEN_SYMBOL("filehandle")) )
                {
                    close=0;
                    fp = getfh_nonull_lock(ctx, -1,"readFile",lock_p);
                    rewind(fp);
                }
                else
                */
                    filename = REQUIRE_UTF8(ctx, -1, "readFile() - option 'file' must be a String or filehandle");
            }
            duk_pop(ctx);

            if(duk_get_prop_string(ctx, obj_idx, "offset"))
                offset=(int64_t) REQUIRE_NUMBER(ctx, -1, "readFile() - option 'offset' must be a Number");
            duk_pop(ctx);

            if(duk_get_prop_string(ctx, obj_idx, "length"))
                length = (long) REQUIRE_NUMBER(ctx, -1, "readFile() - option 'length' must be a Number");
            duk_pop(ctx);

            if(duk_get_prop_string(ctx, obj_idx, "returnString"))
                retstring=REQUIRE_BOOL(ctx,-1, "readFile() - option 'returnString' must be a Boolean");

            // remove this eventually
            if(duk_get_prop_string(ctx, obj_idx, "retString"))
                retstring=REQUIRE_BOOL(ctx,-1, "readFile() - option 'retString' must be a Boolean");
        }
    }

    if (!filename && !fp)
        RP_THROW(ctx, "readFile() - error, no file name or handle provided");

    if(fp)
    {
        if (rp_fstat(fp, &filestat) == -1)
            RP_THROW(ctx, "readFile(\"%s\") - error accessing: %s", filename, strerror(errno));
    }
    else
    {
        if (rp_stat(filename, &filestat) == -1)
            RP_THROW(ctx, "readFile(\"%s\") - error accessing: %s", filename, strerror(errno));
    }

    if(offset < 0)
        offset = (int64_t)filestat.st_size + offset;

    if(length < 1)
        length = ((int64_t)filestat.st_size + length) - offset;
    else if( filestat.st_size < offset + length)
        length = filestat.st_size - offset;

    if( length < 0 )
        RP_THROW(ctx, "readFile(\"%s\") - negative length puts end of read before offset or start of file", filename);

    if(filename)
    {
        fp = rp_fopen(filename, "r");
        if (fp == NULL)
            RP_THROW(ctx, "readFile(\"%s\") - error opening: %s", filename, strerror(errno));
    }

    if(offset)
    {
        if (fseek(fp, offset, SEEK_SET))
        {
            rp_fclose(fp);
            RP_THROW(ctx, "readFile(\"%s\") - error seeking file: %s", filename, strerror(errno));
        }
    }

    if(retstring)
        REMALLOC(buf, length+1);
    else
        buf = duk_push_fixed_buffer(ctx, length);

    off = 0;

    int zip_fh = rp_fstat_is_zip(fp);
    if(!lock_p && !zip_fh)
    {
        if (flock(fileno(fp), LOCK_SH) == -1)
            RP_THROW(ctx, "error readFile(): could not get read lock");
    }

    while ((nbytes = fread(buf + off, 1, length - off, fp)) != 0)
    {
        off += nbytes;
    }

    if(!lock_p && !zip_fh)
    {
        if (flock(fileno(fp), LOCK_UN) == -1)
            RP_THROW(ctx, "error readFile(): could not get read lock");
    }

    if (ferror(fp))
        RP_THROW(ctx, "readFile(\"%s\") - error reading file: %s", filename, strerror(errno));

    if(close)
        rp_fclose(fp);

    if(retstring)
    {
        unsigned char *s = (unsigned char *)buf,
                      *end = (unsigned char *)buf + off, *e;

        /* empty read (empty file, or zero-size stat e.g. procfs):
         * nothing to trim -- the code below indexed buf[-1] and walked
         * uninitialized bytes here (ASan heap-buffer-overflow) */
        if (off == 0)
        {
            duk_push_lstring(ctx, "", 0);
            free(buf);
            return 1;
        }

        //find first valid utf-8 char (bounded: a file of nothing but
        //continuation bytes must not walk past the buffer)
        while(s < end && *s>127 && *s < 192)
            s++;

        if (s == end)                   /* no valid start byte at all */
        {
            duk_push_lstring(ctx, "", 0);
            free(buf);
            return 1;
        }

        //find last complete utf-8 char (bounded below by s)
        e = end - 1;
        if(*e>127)
        {
            while(e > s && *e > 127 && *e < 192)
                e--;
                //printf("*e=%d, offset=%d\n", (int)*e, (int)( (uint64_t)(buf+off) - (uint64_t)e));
            if( ! (
                (*e > 239 && (e + 4 == buf+off )) ||
                (*e > 223 && *e < 240 && (e + 3 == buf+off )) ||
                (*e > 191 && *e < 224 && (e + 2 == buf+off )) )
            )
                *e='\0';
            else
                *((char*)buf+off)='\0';
        }
        else
            *((char*)buf+off)='\0';

        duk_push_string(ctx, (const char*)s);
        free(buf);
    }
    return 1;
}

duk_ret_t duk_rp_readln_finalizer(duk_context *ctx)
{
    /* Object being finalized is at -1. We may have two resources to
     * release: (a) saved termios if we put a tty/pty into canonical
     * mode at construction; (b) a FILE* if we opened it ourselves
     * (RTYPE_FILE) — for stdin / caller-supplied handles we MUST
     * NOT fclose. The `owns_fp` flag distinguishes those. */

    /* (a) Restore termios on the original fd, if saved. */
    int restore_fd = -1;
    if (duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("orig_termios_fd")))
        restore_fd = duk_get_int(ctx, -1);
    duk_pop(ctx);
    if (duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("orig_termios")))
    {
        struct termios *orig = duk_get_pointer(ctx, -1);
        duk_pop(ctx);
        if (orig)
        {
            if (restore_fd >= 0)
                tcsetattr(restore_fd, TCSAFLUSH, orig);
            free(orig);
        }
        duk_push_pointer(ctx, NULL);
        duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("orig_termios"));
    }
    else
    {
        duk_pop(ctx);
    }

    /* (b) Close fp only if we own it. */
    int owns_fp = 0;
    if (duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("owns_fp")))
        owns_fp = duk_to_boolean(ctx, -1);
    duk_pop(ctx);

    if (duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("filepointer")))
    {
        FILE *fp = duk_get_pointer(ctx, -1);
        duk_pop(ctx);
        if (fp && owns_fp)
        {
            rp_fclose(fp);
        }
    }
    else
    {
        duk_pop(ctx);
    }
    duk_push_pointer(ctx, NULL);
    duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("filepointer"));
    return 0;
}

static duk_ret_t readline_next_fifo(duk_context *ctx)
{
    FILE *fp;
    char *buf=NULL;
#define READFIFO_BUFSIZE 256
    size_t bufsize=READFIFO_BUFSIZE;
    int to=-1, toret, fd;
    struct timeval timeout, *timeoutp=NULL;
    uint64_t timemarker, tmcur, elapsed;
    struct timespec ts;
    fd_set read_fds;

    duk_push_this(ctx);

    duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("fd"));
    fd = duk_get_int(ctx, -1);
    duk_pop(ctx);

    duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("filepointer"));
    fp = duk_get_pointer(ctx, -1);
    duk_pop(ctx);

    duk_get_prop_string(ctx, -1, "_timeout");
    to = duk_get_int_default(ctx,  -1, -1);
    duk_pop(ctx);

    REMALLOC(buf, bufsize);

    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) & ~O_NONBLOCK);

    FD_ZERO(&read_fds);
    FD_SET(fd, &read_fds);

    if(to>-1)
    {
        timeout.tv_sec = (time_t)to/1000;
        timeout.tv_usec = 1000 * ((long)(to) - (long)timeout.tv_sec*1000);
        timeoutp=&timeout;
    }

    clock_gettime(CLOCK_REALTIME, &ts);

    toret=select(fd + 1, &read_fds, NULL, NULL, timeoutp);

    timemarker = ts.tv_sec *1000 + ts.tv_nsec/1000000;

    if (toret == -1)
    {
        free(buf);
        RP_THROW(ctx, "Error in fifo timeout");
    }
    else if (toret == 0)
    {
        duk_push_null(ctx);
        free(buf);
    }
    else
    {
        int i=0,c,remto;

        if (!fp)
        {
            fp = fdopen(fd, "r");
            if (fp == NULL)
            {
                free(buf);
                RP_THROW(ctx, "readline: error opening file: %s", strerror(errno));
            }
            duk_push_pointer(ctx, fp);
            duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("filepointer"));
        }

        while(1)
        {
            c=getc(fp);

            if(c!=EOF)
            {
                buf[i]=c;

                i++;
                if(c=='\n')
                    break;
            }

            clock_gettime(CLOCK_REALTIME, &ts);
            tmcur = ts.tv_sec *1000 + ts.tv_nsec/1000000;
            elapsed = tmcur - timemarker;

            if(elapsed > to)
                break;

            remto = to-elapsed;

            timeout.tv_sec = (time_t)remto/1000;
            timeout.tv_usec = 1000 * ((long)(remto) - (long)timeout.tv_sec*1000);

            toret=select(fd+1, &read_fds, NULL, NULL, timeoutp);

            if (toret == -1)
            {
                free(buf);
                RP_THROW(ctx, "Error in fifo timeout");
            }
            else if (toret == 0)
                break;

            if(i >= bufsize)
            {
                bufsize+=READFIFO_BUFSIZE;
                REMALLOC(buf, bufsize);
            }

        }

        duk_push_lstring(ctx, buf, (duk_size_t)i);
        free(buf);
    }
    return 1;
}


//TODO: add read lock if not stdin ??
static duk_ret_t readline_next(duk_context *ctx)
{
    FILE *fp;

    duk_push_this(ctx);
    duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("filepointer"));
    fp = duk_get_pointer(ctx, -1);
    duk_pop(ctx);

    // already at the end of the iterator
    if (fp == NULL)
    {
        duk_push_null(ctx);
        return 1;
    }

    {
        char *line = NULL;
        size_t len = 0;
        int nread;

        errno = 0;

        nread = getline(&line, &len, fp);

        if (errno)
        {
            free(line);
            duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("filename"));
            RP_THROW(ctx, "readln(): error reading file %s: %s", duk_get_string(ctx, -1), strerror(errno));
        }

        if (nread == -1)
            duk_push_null(ctx);
        else
            duk_push_string(ctx, line);

        free(line);
        return 1;
    }
}


#define getfh(ctx,idx,func) ({\
    FILE *f;\
    if( !duk_get_prop_string(ctx,idx,DUK_HIDDEN_SYMBOL("filehandle")) )\
        RP_THROW(ctx,"%s: argument is not a file handle",func);\
    f=duk_get_pointer(ctx,-1);\
    duk_pop(ctx);\
    f;\
})

#define RTYPE_STDIN 0
#define RTYPE_HANDLE 1
#define RTYPE_FILE 2
#define RTYPE_FOPEN_BUFFER 3
/* if type is not 0, check for fifo and if so, set type to fd
   if fifo also sets f to NULL
   All failures throw js exceptions
*/

#define getreadfile(ctx,idx,fname,filename,type) ({\
    FILE *f=NULL;\
    if(duk_is_object(ctx, idx)){\
        if(duk_get_prop_string(ctx, idx, "stream")){\
            const char *s=REQUIRE_STRING(ctx,-1, "error: readline({stream:\"streamName\"},...): streamName must be stdin");\
            if (strcmp(s,"stdin")!=0)\
                RP_THROW(ctx, "error: %s(stream) - must be stdin\n",fname);\
            filename="stdin";\
            f=stdin;\
            type=RTYPE_STDIN;\
        } else if(duk_has_prop_string(ctx, idx, DUK_HIDDEN_SYMBOL("cookie"))) {\
            type=RTYPE_FOPEN_BUFFER;/* no locking with fopenBuffer */\
            f=getfh(ctx, idx, fname);\
            if(!f)\
                RP_THROW(ctx, "%s - first argument must be a string, filehandle or rampart.utils.stdin", fname);\
        } else {\
            f=getfh(ctx, idx, fname);\
            if(!f)\
                RP_THROW(ctx, "%s - first argument must be a string, filehandle or rampart.utils.stdin", fname);\
            type=RTYPE_HANDLE;\
        }\
        duk_pop(ctx);\
    } else {\
        filename = REQUIRE_UTF8(ctx, idx, "%s - first argument must be a string or rampart.utils.stdin", fname);\
        if(type){/* look for fifo */\
            struct stat sb;\
            if(rp_stat(filename,&sb))\
                RP_THROW(ctx, "%s: error opening '%s': %s", fname, filename, strerror(errno));\
            if((sb.st_mode & S_IFMT) == S_IFIFO){\
                type=open(filename, O_RDONLY | O_NONBLOCK);\
                if(type==-1)\
                    RP_THROW(ctx, "%s: error opening '%s': %s", fname, filename, strerror(errno));\
            } else {\
                f = rp_fopen(filename, "r");\
                if (f == NULL)\
                    RP_THROW(ctx, "%s: error opening '%s': %s", fname, filename, strerror(errno));\
            }\
        } else {\
            f = rp_fopen(filename, "r");\
            if (f == NULL)\
                RP_THROW(ctx, "%s: error opening '%s': %s", fname, filename, strerror(errno));\
            type=RTYPE_FILE;\
        }\
    }\
    f;\
})

static duk_ret_t readline_var_next(duk_context *ctx)
{
    const char *cp, *start;
    size_t len=0, pos=0, linelen=0;

    duk_push_this(ctx);

    duk_get_prop_string(ctx, 0, DUK_HIDDEN_SYMBOL("datapointer"));
    cp = duk_get_pointer(ctx, -1);

    duk_get_prop_string(ctx, 0, DUK_HIDDEN_SYMBOL("datasize"));
    len = (size_t)duk_get_int(ctx, -1);

    duk_get_prop_string(ctx, 0, DUK_HIDDEN_SYMBOL("datapos"));
    pos = (size_t)duk_get_int(ctx, -1);

    cp+=pos;
    start=cp;
    if(pos>=len) {
        duk_push_null(ctx);
        return 1;
    }

    while(pos<len &&  *cp!='\n')
        cp++;

    cp++;

    linelen=cp-start;
    pos+=linelen;

    duk_push_int(ctx, (int)pos);
    duk_put_prop_string(ctx, 0, DUK_HIDDEN_SYMBOL("datapos"));

    duk_push_lstring(ctx, start, (duk_size_t)linelen);
    return 1;
}

duk_ret_t readline_var(duk_context *ctx)
{
    duk_size_t bsize=0;
    const char *in = REQUIRE_STR_OR_BUF(ctx, 0, &bsize, "");

    duk_push_object(ctx);
    duk_push_c_function(ctx,readline_var_next,0);
    duk_put_prop_string(ctx, -2, "next");
    duk_push_pointer(ctx, (void*)in);
    duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("datapointer"));
    duk_push_int(ctx, (int)bsize);
    duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("datasize"));
    duk_push_int(ctx, 0);
    duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("datapos"));

    return 1;
}


duk_ret_t duk_rp_readline(duk_context *ctx)
{
    const char *filename="";
    FILE *f;
    int type=1;
    int owns_fp=0;

    if(duk_is_object(ctx, 0))
    {
        if(duk_get_prop_string(ctx, 0, "file"))
        {
            //just remove the object and let the value of property "file" fall to pos 0
            duk_replace(ctx,0);
            goto readfile;
        }
        duk_pop(ctx);
        if(duk_get_prop_string(ctx, 0, "data"))
        {
            if(duk_is_buffer(ctx, -1) || duk_is_string(ctx, -1) )
            {
                duk_replace(ctx,0);
                return readline_var(ctx);
            } else RP_THROW(ctx, "readline({data:arg}) - arg must be a Buffer or String");
            duk_pop(ctx);
        }

    }

    readfile:
    f=getreadfile(ctx, 0, "readLine", filename, type);
    /* a file named by path was opened here and is ours to close.  (type
       is not RTYPE_FILE in that case: it was passed in non-zero to ask for
       the fifo check, and getreadfile leaves it alone for a regular file,
       so the finalizer was never attached and every readLine(path) kept
       its descriptor until the process ran out of them.) */
    owns_fp = (f != NULL && duk_is_string(ctx, 0));

    duk_push_object(ctx);

    duk_push_string(ctx,filename);
    duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("filename"));

    duk_push_pointer(ctx,f);
    duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("filepointer"));

    /* Mark fp ownership: RTYPE_FILE means we opened a file by path
     * and must fclose it on finalize. For stdin / caller-supplied
     * handles / fopenBuffer we MUST NOT fclose. */
    duk_push_boolean(ctx, owns_fp);
    duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("owns_fp"));

    /* If the underlying fd is a terminal (real tty, pty, or
     * /dev/tty opened by path), put it into canonical "cooked" mode
     * for the duration of this readLine handle. getline() relies on
     * the kernel's line discipline for ERASE / KILL / line buffering
     * — without ICANON, backspace echoes as ^? and the user can't
     * edit their input. We save the prior termios and restore it on
     * finalize so the terminal state outlives this script cleanly.
     *
     * isatty() correctly skips pipes / redirected files / regular
     * files / fifos — none of those have a termios to set, and
     * cooked mode is meaningless without a terminal. */
    if (f != NULL)
    {
        int fd = fileno(f);
        if (fd >= 0 && isatty(fd))
        {
            struct termios cur;
            if (tcgetattr(fd, &cur) == 0)
            {
                struct termios cooked = cur;
                /* OR in the canonical-mode + echo flags. We don't
                 * touch input/output flags or c_cc — the user's
                 * existing erase/kill characters and CR/LF
                 * translation stay as configured. */
                cooked.c_lflag |= ICANON | ECHO | ECHOE | ECHOK | ISIG | IEXTEN;
                if (tcsetattr(fd, TCSANOW, &cooked) == 0)
                {
                    struct termios *saved = malloc(sizeof(struct termios));
                    if (saved)
                    {
                        *saved = cur;
                        duk_push_pointer(ctx, saved);
                        duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("orig_termios"));
                        duk_push_int(ctx, fd);
                        duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("orig_termios_fd"));
                    }
                }
            }
        }
    }

    if(f==NULL && type!=RTYPE_FOPEN_BUFFER) //its a fifo
    {
        int to=-1;
        if(!duk_is_undefined(ctx, 1))
            to=REQUIRE_POSINT(ctx, 1, "readline: second argument must be a positive integer (timeout for fifo read)");

        duk_push_int(ctx, to);
        duk_put_prop_string(ctx, -2, "_timeout");

        duk_push_int(ctx, type);
        duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("fd"));

        duk_push_c_function(ctx,readline_next_fifo,0);
    }
    else
        duk_push_c_function(ctx,readline_next,0);

    duk_put_prop_string(ctx, -2, "next");

    /* Attach finalizer for any case that owns cleanup work: either
     * we own the FILE* (RTYPE_FILE), or we saved termios state to
     * restore. The other types (RTYPE_STDIN / RTYPE_HANDLE / fifo
     * / fopenBuffer) only need cleanup on the termios path. */
    if (owns_fp ||
        duk_has_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("orig_termios")))
    {
        duk_push_c_function(ctx,duk_rp_readln_finalizer,1);
        duk_set_finalizer(ctx, -2);
    }

    return 1;
}

#define DUK_PUT(ctx, type, key, value, idx) \
    {                                       \
        duk_push_##type(ctx, value);        \
        duk_put_prop_string(ctx, idx, key); \
    }

#define DUK_PUT_NUMBER(ctx, key, value, idx)   \
    {                                          \
        duk_push_number(ctx, (double) value);  \
        duk_put_prop_string(ctx, idx, key);    \
    }

#define push_is_test(propname, test) do{\
    duk_push_boolean(ctx, test(path_stat.st_mode));\
    duk_put_prop_string(ctx, -2, propname);\
} while(0)


/**
 *  Filesystem stat
 *  @typedef {Object} StatObject
 *  @property {int} dev - id of device containing file
 *  @property {int} ino - inode number
 *  @property {int} mode - the file mode
 *  @property {int} nlink - the number of hard links
 *  @property {int} uid - the user id of the owner
 *  @property {int} gid - the group id of the owner
 *  @property {int} rdev - device id if special file
 *  @property {int} size - total size in bytes
 *  @property {int} blksize - the blocksize for the system I/O
 *  @property {int} blocks - the number of blocks
 *  @property {Date} atime - time of last access
 *  @property {Date} mtime - time of last modification
 *  @property {Date} ctime - time of last status
 *
 *  @param {string} The path name
 *  @returns {StatObject} a javascript object of the following form:
 *  stat: {
 *    dev: int,
 *    ino: int,
 *    mode: int,
 *    nlink: int,
 *    uid: int,
 *    gid: int,
 *    rdev: int,
 *    size: int,
 *    blksize: int,
 *    blocks: int,
 *    atime: Date,
 *    mtime: Date,
 *    ctime: Date,
 *  }
 **/
duk_ret_t duk_rp_stat_lstat(duk_context *ctx, int islstat)
{
    const char *path = duk_rp_utf8_string(ctx, 0);
    struct stat path_stat;
    struct passwd *pw;
    struct group  *gr;
    char permissions[11];

    int err,
        //safestat = duk_get_boolean_default(ctx,1,0);
        safestat=1;

    if (islstat)
        err=rp_lstat(path, &path_stat);
    else
        err=rp_stat(path, &path_stat);

    if (err)
    {
        if(safestat)
        {
            duk_push_false(ctx);
            return 1;
        }
        RP_THROW(ctx, "stat(): error getting status '%s': %s", path, strerror(errno));
    }

    pw = getpwuid(path_stat.st_uid);
    gr = getgrgid(path_stat.st_gid);

    // lstat
    if(islstat)
    {
        char buf[PATH_MAX];
        int dirfd;

        if(getcwd(buf, PATH_MAX))
        {
#if defined (__APPLE__) || defined(__FreeBSD__)
             dirfd= open(buf, 0);
#else
             dirfd= open(buf, O_NOATIME|O_PATH);
#endif
             if(dirfd != -1)
             {

                duk_push_object(ctx);
                if ( faccessat(dirfd, path, R_OK, AT_SYMLINK_NOFOLLOW) != -1)
                    duk_push_true(ctx);
                else
                    duk_push_false(ctx);
                duk_put_prop_string(ctx, -2, "readable");

                if ( faccessat(dirfd, path, W_OK, AT_SYMLINK_NOFOLLOW) != -1)
                    duk_push_true(ctx);
                else
                    duk_push_false(ctx);
                duk_put_prop_string(ctx, -2, "writable");

                close(dirfd);

            }
        }

        if ( rp_access(path, X_OK) != -1)
            duk_push_true(ctx);
        else
            duk_push_false(ctx);
        duk_put_prop_string(ctx, -2, "executable");

        if(S_ISLNK(path_stat.st_mode)) {
            ssize_t len = readlink(path, buf, PATH_MAX);
            if(len > 0) {
                buf[len] = '\0';
#ifdef __CYGWIN__
                {
                    char convpath[PATH_MAX];
                    if(rp_cygwin_to_posixpath(buf, convpath, sizeof(convpath)))
                        duk_push_string(ctx, convpath);
                    else
                        duk_push_lstring(ctx, buf, (duk_size_t)len);
                }
#else
                duk_push_lstring(ctx, buf, (duk_size_t)len);
#endif
                duk_put_prop_string(ctx, -2, "link");
            }
        }

    }
    else //stat
    {
        duk_push_object(ctx);
        if ( rp_access(path, R_OK) != -1)
            duk_push_true(ctx);
        else
            duk_push_false(ctx);
        duk_put_prop_string(ctx, -2, "readable");

        if ( rp_access(path, W_OK) != -1)
            duk_push_true(ctx);
        else
            duk_push_false(ctx);
        duk_put_prop_string(ctx, -2, "writable");

        if ( rp_access(path, X_OK) != -1)
            duk_push_true(ctx);
        else
            duk_push_false(ctx);
        duk_put_prop_string(ctx, -2, "executable");
    }
    pw = getpwuid(path_stat.st_uid);
    gr = getgrgid(path_stat.st_gid);

    if(pw)
        duk_push_string(ctx, pw->pw_name);
    else
        duk_push_sprintf(ctx, "%d", (int) path_stat.st_uid);

    duk_put_prop_string(ctx, -2, "owner");

    if(gr)
        duk_push_string(ctx, gr->gr_name);
    else
        duk_push_sprintf(ctx, "%d", (int) path_stat.st_gid);

    duk_put_prop_string(ctx, -2, "group");


    DUK_PUT_NUMBER(ctx,  "dev", path_stat.st_dev, -2);
    DUK_PUT_NUMBER(ctx,  "ino", path_stat.st_ino, -2);
    DUK_PUT_NUMBER(ctx,  "mode", path_stat.st_mode, -2);
    DUK_PUT_NUMBER(ctx,  "nlink", path_stat.st_nlink, -2);
    DUK_PUT_NUMBER(ctx,  "uid", path_stat.st_uid, -2);
    DUK_PUT_NUMBER(ctx,  "gid", path_stat.st_gid, -2);
    DUK_PUT_NUMBER(ctx,  "rdev", path_stat.st_rdev, -2);
    DUK_PUT_NUMBER(ctx,  "size", path_stat.st_size, -2);
    DUK_PUT_NUMBER(ctx,  "blksize", RP_ST_BLKSIZE(path_stat), -2);
    DUK_PUT_NUMBER(ctx,  "blocks", RP_ST_BLOCKS(path_stat), -2);

    int64_t atime, mtime, ctime;

    /* Sub-second precision in atime/mtime/ctime — without it, polling
       watchers (chokidar's setFsWatchFileListener gates on
       `currmtime > prev.mtimeMs`) miss changes that land in the same
       wall-second as the install. */
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__)
    atime = (int64_t)path_stat.st_atimespec.tv_sec * 1000 + (int64_t)(path_stat.st_atimespec.tv_nsec / 1000000);
    mtime = (int64_t)path_stat.st_mtimespec.tv_sec * 1000 + (int64_t)(path_stat.st_mtimespec.tv_nsec / 1000000);
    ctime = (int64_t)path_stat.st_ctimespec.tv_sec * 1000 + (int64_t)(path_stat.st_ctimespec.tv_nsec / 1000000);
#elif defined(__linux__)
    atime = (int64_t)path_stat.st_atim.tv_sec * 1000 + (int64_t)(path_stat.st_atim.tv_nsec / 1000000);
    mtime = (int64_t)path_stat.st_mtim.tv_sec * 1000 + (int64_t)(path_stat.st_mtim.tv_nsec / 1000000);
    ctime = (int64_t)path_stat.st_ctim.tv_sec * 1000 + (int64_t)(path_stat.st_ctim.tv_nsec / 1000000);
#else
    atime = (int64_t)path_stat.st_atime * 1000;
    mtime = (int64_t)path_stat.st_mtime * 1000;
    ctime = (int64_t)path_stat.st_ctime * 1000;
#endif

    // atime
    (void)duk_get_global_string(ctx, "Date");
    duk_push_number(ctx, atime);
    duk_new(ctx, 1);
    duk_put_prop_string(ctx, -2, "atime");

    // mtime
    (void)duk_get_global_string(ctx, "Date");
    duk_push_number(ctx, mtime);
    duk_new(ctx, 1);
    duk_put_prop_string(ctx, -2, "mtime");

    // ctime
    (void)duk_get_global_string(ctx, "Date");
    duk_push_number(ctx, ctime);
    duk_new(ctx, 1);
    duk_put_prop_string(ctx, -2, "ctime");

    push_is_test("isBlockDevice",S_ISBLK);
    push_is_test("isCharacterDevice",S_ISCHR);
    push_is_test("isDirectory",S_ISDIR);
    push_is_test("isFIFO",S_ISFIFO);
    push_is_test("isFile",S_ISREG);
    push_is_test("isSocket",S_ISSOCK);
    if(islstat)
        push_is_test("isSymbolicLink", S_ISLNK);

    if(islstat)
        permissions[0] = (S_ISDIR(path_stat.st_mode)) ? 'd' : (S_ISLNK(path_stat.st_mode) ? 'l' : '-');
    else
        permissions[0] = (S_ISDIR(path_stat.st_mode)) ? 'd' : '-';
    permissions[1] = (path_stat.st_mode & S_IRUSR) ? 'r' : '-';
    permissions[2] = (path_stat.st_mode & S_IWUSR) ? 'w' : '-';
    permissions[3] = (path_stat.st_mode & S_ISUID) ? 's' : ((path_stat.st_mode & S_IXUSR) ? 'x' : '-');
    permissions[4] = (path_stat.st_mode & S_IRGRP) ? 'r' : '-';
    permissions[5] = (path_stat.st_mode & S_IWGRP) ? 'w' : '-';
    permissions[6] = (path_stat.st_mode & S_ISGID) ? 's' : ((path_stat.st_mode & S_IXGRP) ? 'x' : '-');
    permissions[7] = (path_stat.st_mode & S_IROTH) ? 'r' : '-';
    permissions[8] = (path_stat.st_mode & S_IWOTH) ? 'w' : '-';
    permissions[9] = (path_stat.st_mode & S_ISVTX) ? 't' : ((path_stat.st_mode & S_IXOTH) ? 'x' : '-');
    permissions[10] = '\0';

    duk_push_string(ctx, permissions);
    duk_put_prop_string(ctx, -2, "permissions");

    return 1;
}

duk_ret_t duk_rp_stat(duk_context *ctx)
{
    return duk_rp_stat_lstat(ctx, 0);
}

duk_ret_t duk_rp_lstat(duk_context *ctx)
{
    return duk_rp_stat_lstat(ctx, 1);
}

duk_ret_t duk_rp_trim(duk_context *ctx)
{
    if (duk_is_string(ctx,0))
    {
        duk_trim(ctx,0);
        return 1;
    }
    RP_THROW(ctx, "trim(): string is required");
    return 0;
}

/* rampart.utils.setenv(name, value[, overwrite=true])
   Thin POSIX setenv(3) wrapper.  Wanted by JS code that needs to inject
   an env var BEFORE require()-triggered dlopen of a native module reads
   it (e.g. rampart-gm.js sets MAGICK_CONFIGURE_PATH before loading
   rampart-graphicsmagick.so so libGraphicsMagick's constructor sees it
   on macOS 12+ dyld 4, where the constructor fires earlier than older
   dyld 3 versions and beats a setenv done from inside duk_open_module).
   Pair with rampart.utils.getenv. */
duk_ret_t duk_rp_setenv(duk_context *ctx)
{
    const char *name = duk_rp_require_utf8_string(ctx, 0);
    const char *value = duk_rp_require_utf8_string(ctx, 1);
    int overwrite = duk_is_undefined(ctx, 2) ? 1 : duk_to_boolean(ctx, 2);
    if (!*name || strchr(name, '='))
        RP_THROW(ctx, "setenv(): name must be non-empty and contain no '='");
    if (setenv(name, value, overwrite) != 0)
        RP_THROW(ctx, "setenv(): %s", strerror(errno));
    return 0;
}

duk_ret_t duk_rp_getenv(duk_context *ctx)
{
    const char *name = duk_rp_require_utf8_string(ctx, 0);
    const char *value = getenv(name);
    if (value) duk_push_string(ctx, value);
    else duk_push_undefined(ctx);
    return 1;
}

duk_ret_t duk_rp_unsetenv(duk_context *ctx)
{
    const char *name = duk_rp_require_utf8_string(ctx, 0);
    if (!*name || strchr(name, '='))
        RP_THROW(ctx, "unsetenv(): name must be non-empty and contain no '='");
    if (unsetenv(name) != 0)
        RP_THROW(ctx, "unsetenv(): %s", strerror(errno));
    return 0;
}

duk_ret_t duk_rp_minify(duk_context *ctx)
{
    duk_size_t src_len;
    const char *src;

    if (!duk_is_string(ctx, 0))
        RP_THROW(ctx, "minify(): a string argument is required");

    src = duk_get_lstring(ctx, 0, &src_len);

    MinifyResult res = minify(src, (size_t)src_len);

    if (res.error && !res.code)
    {
        char *err = res.error;
        minify_result_free(&res);
        RP_THROW(ctx, "minify(): %s", err);
    }

    duk_push_lstring(ctx, res.code, res.code_len);
    minify_result_free(&res);
    return 1;
}

struct exec_thread_waitpid_arg
{
    pid_t pid;
    unsigned int timeout;
    int signal;
    volatile unsigned int killed;
};

struct exec_outbuf
{
    char *buf;
    int size, nread, fd;
};

/* read what is available on b->fd: 2 = got data, 1 = nothing yet (EAGAIN/EINTR),
   0 = EOF, -1 = error */
static int exec_read_some(struct exec_outbuf *b)
{
    ssize_t n;

    if (b->size - b->nread < 4096)
    {
        b->size = b->size ? b->size * 2 : BUFREADSZ;
        REMALLOC(b->buf, b->size);
    }
    n = read(b->fd, b->buf + b->nread, b->size - b->nread);
    if (n > 0)
    {
        b->nread += n;
        return 2;
    }
    if (n == 0)
        return 0;
    return (errno == EINTR || errno == EAGAIN) ? 1 : -1;
}
void *duk_rp_exec_thread_waitpid(void *arg)
{
    struct exec_thread_waitpid_arg *arg_s = ((struct exec_thread_waitpid_arg *)arg);
    usleep(arg_s->timeout*1000);
#ifdef _WIN32
    /* the child is often a wrapper (the shell of shell(), cmd.exe) around
       the command that has to stop */
    rpc_kill_tree(arg_s->pid, arg_s->signal);
#else
    kill(arg_s->pid, arg_s->signal);
#endif
    arg_s->killed = 1;
    return NULL;
}

/* foreground exec error exit: stop the timeout thread (its arg is on our
   stack) and leave the SIGCHLD wait window.  Needs timeout and thread. */
#define EXEC_FG_ABORT do {                                                                                  \
        if (timeout > 0) { pthread_cancel(thread); pthread_join(thread, NULL); }                           \
        exec_wait_end();                                                                                    \
    } while (0)

char **free_made_env(char **env)
{
    int i=0;
    if(env)
    {
        do {
            if(env[i] == NULL)
                break;
            free(env[i++]);
        } while (1);
        free(env);
        env=NULL;
    }
    return env;
}

char **make_env(duk_context *ctx, int append)
{
    char **env=NULL;
    int i=0, len=0;
    char *eentry=NULL;

    if(!duk_is_object(ctx, -1) || duk_is_function(ctx, -1) || duk_is_array(ctx, -1))
    {
        RP_THROW(ctx, "exec(): option 'env' must be an object");
        return NULL; // unnecessary
    }

    // append an empty object with current env, then add env arguments
    if(append)
    {
        duk_get_global_string(ctx, "Object");  // [env_arg, "Object" ]
        duk_push_string(ctx, "assign");        // [env_arg, "Object", "assign" ]
        duk_push_object(ctx);                  // [env_arg, "Object", "assign", dest_obj ]
        duk_get_global_string(ctx, "process"); // [env_arg, "Object", "assign", dest_obj, "process" ]
        duk_get_prop_string(ctx, -1, "env");   // [env_arg, "Object", "assign", dest_obj,  "process", curenv ]
        duk_remove(ctx, -2);                   // [env_arg, "Object", "assign", dest_obj, curenv ]
        duk_pull(ctx, -5);                     // ["Object", "assign" dest_obj, curenv, env_arg ]
        duk_call_prop(ctx, -5, 3);             // ["Object", retobj ]
        duk_remove(ctx, -2);                   // [ retobj ]
    }
    //count number of items in object:
    duk_enum(ctx, -1, 0); // [..., envobj, enum ]
    while (duk_next(ctx, -1, 0))
    {
        duk_pop(ctx);
        len++;
    }
    duk_pop(ctx);

    REMALLOC(env, sizeof(char*) * (len + 1));


    duk_enum(ctx, -1, 0); // [..., envobj, array, enum ]
    while (duk_next(ctx, -1, 1))
    {
        // [..., envobj, array, enum, key, val ]
        if(duk_is_object(ctx, -1))
            duk_rp_json_encode_utf8(ctx, -1);

        if( -1 ==  asprintf(&eentry, "%s=%s", duk_rp_utf8_string(ctx, -2), duk_rp_safe_to_utf8_string(ctx, -1)) )
        {
            fprintf(stderr, "error: asprintf in %s at %d\n", __FILE__, __LINE__);
            abort();
        }

        env[i++]=eentry;
        eentry=NULL;

        duk_pop_2(ctx);// [..., envobj, enum ]
    }
    duk_pop(ctx); //enum
    env[i]=NULL;

#ifdef _WIN32
    /* Names are case-insensitive on Windows: when appendEnv merges e.g. a
       user "path" over an inherited "Path", both are in the object.  Keep
       only the later one (the caller's). */
    {
        int j, k, n=i;
        for (j=0; j<n; j++)
        {
            char *eq = strchr(env[j], '=');
            size_t nl = eq ? (size_t)(eq - env[j]) : strlen(env[j]);
            for (k=j+1; k<n; k++)
            {
                if ( !strncasecmp(env[j], env[k], nl) && env[k][nl]=='=' )
                {
                    free(env[j]);
                    env[j]=NULL;
                    break;
                }
            }
        }
        for (j=0, k=0; j<n; j++)
            if (env[j]) env[k++]=env[j];
        env[k]=NULL;
    }
#endif

    return env;
}

/**
 * Executes a command where the arguments are the arguments to execv.
 * @typedef {Object} ExecOptions
 * @property {string} path - The path to the program to execute.
 * @property {string[]} args - The arguments to provide to the program (including the program name).
 * @property {int} timeout - The optional timeout in milliseconds.
 * @property {int=} killSignal - The signal to use to kill a timed out process. Default is SIGKILL (9)
 * @property {int=} background - Whether to put the process in the background. stdout, stderr will be null in this case.
 *
 * @typedef {Object} ExecReturnObject
 * @property {string?} stdout - The stdout of the program as a string. Will be null if background is set in ExecOptions.
 * @property {string?} stderr - The stderr of the program as a string. Will be null if background is set in ExecOptions.
 * @property {int?} exitStatus - The exit status of the program. Will be null if background is set in ExecOptions.
 * @property {boolean} timedOut - whether the program timed out using after the specified timeout in ExecOptions.
 * @property {int} pid - the pid of the program.
 *
 * @param {ExecOptions} options
 * @returns {ExecReturnObject}
 * Ex.
 * const {
 *    stdout: string,
 *    stderr: string,
 *    exit_status: int,
 *    timed_out: bool,
 *    pid: int
 * } = utils.exec({
 *    path: "/bin/ls",
 *    stdin: "text",
 *    args: ["ls", "-1"],
 *    timeout: 1000
 *    kill_signal: 9, background: false });
 */
#define RP_EXEC_MAX_KEEPFDS 32

duk_ret_t duk_rp_exec_raw(duk_context *ctx)
{
    int kill_signal=SIGTERM, background=0, i=0, append=0;
    unsigned int timeout=0;
    const char *path, *stdin_txt=NULL, *cd=NULL;
    duk_size_t stdin_sz;
    char **args=NULL, **env=NULL;
    duk_size_t nargs;
    pid_t pid, pid2;
    int exit_status, return_buffer=0;
    int stdout_pipe[2];
    int stderr_pipe[2];
    int stdin_pipe[2];
    int child2par[2];
    int keepfds[RP_EXEC_MAX_KEEPFDS], nkeep=0;

    // get options
    if(duk_get_prop_string(ctx, -1, "changeDirectory")) {
        cd=REQUIRE_UTF8(ctx, -1, "exec(): changeDirectory must be a String");
    }
    duk_pop(ctx);
    if(!cd)
    {
        if(duk_get_prop_string(ctx, -1, "cd")) {
            cd=REQUIRE_UTF8(ctx, -1, "exec(): changeDirectory must be a String");
        }
        duk_pop(ctx);
    }

    if(cd)
    {
        struct stat sb;
        if(rp_stat(cd, &sb))
            RP_THROW(ctx, "exec(): changeDirectory value does not exist");

        if( ! S_ISDIR(sb.st_mode) )
            RP_THROW(ctx, "exec(): changeDirectory value is not a Directory");
    }

    if(duk_get_prop_string(ctx, -1, "timeout"))
    {
        if (!duk_is_number(ctx, -1))
            RP_THROW(ctx, "exec(): timeout value must be a number");

        timeout = duk_get_uint_default(ctx, -1, 0);
    }
    duk_pop(ctx);

    if(duk_get_prop_string(ctx, -1, "killSignal"))
    {
        kill_signal = REQUIRE_INT(ctx, -1, "exec(): killSignal value must be a Number");
    }
    duk_pop(ctx);

    duk_get_prop_string(ctx, -1, "path");
    path = REQUIRE_UTF8(ctx, -1, "exec(): path must be a String");
    duk_pop(ctx);

    if(duk_get_prop_string(ctx, -1, "background"))
    {
       background = REQUIRE_BOOL(ctx, -1, "exec(): background value must be a Boolean");
    }
    duk_pop(ctx);

    if(duk_get_prop_string(ctx, -1, "returnBuffer"))
    {
       return_buffer = REQUIRE_BOOL(ctx, -1, "exec(): returnBuffer value must be a Boolean");
    }
    duk_pop(ctx);

    if(duk_get_prop_string(ctx, -1, "stdin"))
    {
       stdin_txt=REQUIRE_STR_OR_BUF(ctx, -1, &stdin_sz, "exec(): stdin must be a String or Buffer");
    }
    duk_pop(ctx);

    /* descriptors the program may inherit, besides its stdin/stdout/stderr */
    if(duk_get_prop_string(ctx, -1, "keepFds") && !duk_is_undefined(ctx, -1))
    {
        duk_uarridx_t ki, klen;

        if(!duk_is_array(ctx, -1) || (klen=(duk_uarridx_t)duk_get_length(ctx, -1)) > RP_EXEC_MAX_KEEPFDS)
            RP_THROW(ctx, "exec(): keepFds must be an Array of at most %d descriptor Numbers", RP_EXEC_MAX_KEEPFDS);
        for(ki=0; ki<klen; ki++)
        {
            duk_get_prop_index(ctx, -1, ki);
            if(!duk_is_number(ctx, -1) || duk_get_number(ctx, -1) < 0 ||
               duk_get_number(ctx, -1) != (double)duk_get_int(ctx, -1))
                RP_THROW(ctx, "exec(): keepFds must be an Array of at most %d descriptor Numbers", RP_EXEC_MAX_KEEPFDS);
            keepfds[nkeep++]=duk_get_int(ctx, -1);
            duk_pop(ctx);
        }
    }
    duk_pop(ctx);
    (void)keepfds;      /* unused on Windows, which passes handles itself */

#ifdef _WIN32
    /* as in Node: pass args[1..] to the program unquoted (cmd.exe /c needs this) */
    int verbatim_args = 0;
    if(duk_get_prop_string(ctx, -1, "windowsVerbatimArguments"))
        verbatim_args = REQUIRE_BOOL(ctx, -1, "exec(): windowsVerbatimArguments must be a Boolean");
    duk_pop(ctx);

    /* Windows ends the program when this process ends, even if it is killed */
    int end_with_us = 0;
    if(duk_get_prop_string(ctx, -1, "windowsEndWithParent"))
        end_with_us = REQUIRE_BOOL(ctx, -1, "exec(): windowsEndWithParent must be a Boolean");
    duk_pop(ctx);
#endif

/*
    if(duk_get_prop_string(ctx, -1, "appendEnv") && duk_get_boolean_default(ctx,-1,0) )
    {
        char *env_s;
        i=0;
        while ( environ[i] != NULL )
            i++;
        len=i;
        REMALLOC(env, (len + 1) * sizeof(char *));

        i=0;
        while ( (env_s=environ[i]) != NULL )
        {
            env[i]=env_s;
            i++;
        }
        env[len]=NULL;
    }
    duk_pop(ctx);
*/

    if(duk_get_prop_string(ctx, -1, "appendEnv"))
    {
        append=REQUIRE_BOOL(ctx, -1, "exec: appendEnv must be a Boolean");
    }
    duk_pop(ctx);

    if(duk_get_prop_string(ctx, -1, "env"))
    {
        env=make_env(ctx, append);
    }
    duk_pop(ctx);

    // get arguments into null terminated buffer
    duk_get_prop_string(ctx, -1, "args");

    if(!duk_is_array(ctx, -1))
    {
        free_made_env(env);
        RP_THROW(ctx, "exec(): args value must be an Array");
    }
    nargs = duk_get_length(ctx, -1);

    REMALLOC(args, (nargs + 1) * sizeof(char *));

    for (i = 0; i < nargs; i++)
    {
        duk_get_prop_index(ctx, -1, i);
        args[i] = (char *)duk_rp_require_utf8_string(ctx, -1);
        duk_pop(ctx);
    }
    args[nargs] = NULL;
    duk_pop(ctx);

    if (!background)
    {
        if (rp_pipe(stdout_pipe) == -1 || rp_pipe(stderr_pipe) == -1|| rp_pipe(stdin_pipe) == -1)
        {
            free(args);
            free_made_env(env);
            RP_THROW(ctx, "exec(): could not create pipe: %s", strerror(errno));
            return 0;
        }
    }
    else
    //if background, only need one pipe to get the pid after the double fork
    {
        if (rp_pipe(child2par) == -1  ||  rp_pipe(stdin_pipe) == -1)
        {
            free(args);
            free_made_env(env);
            RP_THROW(ctx, "exec(): could not create pipe: %s", strerror(errno));
            return 0;
        }

    }

    /* SIGCHLD save/restore window — start.
     *
     * Why: rampart-sql.c sets SIGCHLD to SIG_IGN after forking the
     * sql_helper, to prevent helper-zombie accumulation in the parent.
     * That disposition is PROCESS-WIDE, so it also makes the kernel
     * auto-reap THIS exec()'s child before our waitpid() can see it —
     * waitpid then returns -1/ECHILD, exit_status keeps stack garbage,
     * and the caller gets a bogus exit code (we observed first-call=0,
     * rerun=230 for a gcc that should report exit=1).
     *
     * Fix: exec_wait_begin() counts this exec as waiting and forces
     * SIG_DFL while any exec waits; modules ask for SIG_IGN through
     * rp_sigchld_ignore(), which is deferred until the last waiter's
     * exec_wait_end().  Concurrent execs overlap -- the lock is held
     * only to update the count, never for the child's lifetime.  On
     * Linux, going back to SIG_IGN auto-reaps any helper zombies left
     * during the window.
     *
     * exec_wait_end() is called on every exit path below, including
     * the throws (search for "SIGCHLD restore"). */
    exec_wait_begin();

#ifdef _WIN32
    /* No fork() on Windows: rpc_spawn() starts the program directly with
       the pipes as its stdio.  The parent side below is shared. */
    {
        rpc_spawn_opts so = RPC_SPAWN_OPTS_INIT;

        so.stdin_fd = stdin_pipe[0];
        so.cwd = cd;
        so.envp = env;
        if (verbatim_args)
            so.flags |= RPC_SPAWN_VERBATIM;
        if (end_with_us)
            so.flags |= RPC_SPAWN_END_WITH_US;
        if (background)
        {
            /* what the double fork achieves: a detached process */
            so.stdout_fd = so.stderr_fd = RPC_SPAWN_NULL;
            so.flags |= RPC_SPAWN_DETACH;
        }
        else
        {
            so.stdout_fd = stdout_pipe[1];
            so.stderr_fd = stderr_pipe[1];
        }
        pid = rpc_spawn(path, args, &so);
        if (pid == -1)
        {
            int e = errno;
            exec_wait_end();
            rp_pipe_close(stdin_pipe,0);
            rp_pipe_close(stdin_pipe,1);
            if (background)
            {
                rp_pipe_close(child2par,0);
                rp_pipe_close(child2par,1);
            }
            else
            {
                rp_pipe_close(stdout_pipe,0);
                rp_pipe_close(stdout_pipe,1);
                rp_pipe_close(stderr_pipe,0);
                rp_pipe_close(stderr_pipe,1);
            }
            /* On POSIX the failure happens in the forked child: exec() returns
               normally, with the message on the child's stderr and exit
               status 1 (nothing at all for a background child).  Return the
               same here, so a script that probes for a program -- exec("tool",
               "--version").exitStatus -- behaves alike.  There was never a
               process, so pid is 0. */
            {
                char msg[PATH_MAX + 160];
                if (cd && (e == ENOTDIR || e == ENOENT) && access(cd, F_OK) != 0)
                    snprintf(msg, sizeof(msg), "exec(): could not change directory to %s: %s\n", cd, strerror(errno));
                else
                    snprintf(msg, sizeof(msg), "exec(): could not execute %s: %s\n", path, strerror(e));
                free(args);
                free_made_env(env);
                duk_push_object(ctx);
                DUK_PUT_NUMBER(ctx, "pid", 0, -2);
                if (background)
                {
                    duk_push_null(ctx);
                    duk_put_prop_string(ctx, -2, "stderr");
                    duk_push_null(ctx);
                    duk_put_prop_string(ctx, -2, "stdout");
                    duk_push_int(ctx, 0);
                }
                else
                {
                    if (return_buffer) { (void)duk_push_fixed_buffer(ctx, 0); }
                    else duk_push_string(ctx, "");
                    duk_put_prop_string(ctx, -2, "stdout");
                    duk_push_string(ctx, msg);
                    duk_put_prop_string(ctx, -2, "stderr");
                    duk_push_int(ctx, EXIT_FAILURE);
                }
                duk_put_prop_string(ctx, -2, "exitStatus");
                DUK_PUT(ctx, boolean, "timedOut", 0, -2);
                return 1;
            }
        }
        if (background)
        {
            if(stdin_txt && -1 == write(stdin_pipe[1], stdin_txt, (size_t)stdin_sz))
                fprintf(error_fh, "exec(): failed to write to stdin of command %s\n", strerror(errno));
            rp_pipe_close(stdin_pipe,1);
            rp_pipe_close(stdin_pipe,0);
            rp_pipe_close(child2par,0);
            rp_pipe_close(child2par,1);
            exec_wait_end();

            duk_push_object(ctx);
            DUK_PUT_NUMBER(ctx,  "pid", pid, -2);
            duk_push_null(ctx);
            duk_put_prop_string(ctx, -2, "stderr");
            duk_push_null(ctx);
            duk_put_prop_string(ctx, -2, "stdout");
            duk_push_int(ctx, 0);
            duk_put_prop_string(ctx, -2, "exitStatus");
            DUK_PUT(ctx, boolean, "timedOut", 0, -2);
            free_made_env(env);
            free(args);
            return 1;
        }
    }
#else
    if ((pid = fork()) == -1)
    {
        /* SIGCHLD restore — fork-error path */
        exec_wait_end();
        free(args);
        free_made_env(env);
        RP_THROW(ctx, "exec(): could not fork: %s", strerror(errno));
        return 0;
    }
    else if (pid == 0)
    {
        //child
        if (background)
        {
            //double fork and return pid to parent
            close(child2par[0]);
            if (setsid()==-1) {
                pid2=-1;
                if(-1 == write(child2par[1], &pid2, sizeof(pid_t)) )
                    fprintf(error_fh, "exec(): failed to send setsid error to parent\n");
                exit(1);
            }
            pid2=fork();
            //write pid2
            if(pid2) //if -1 or pid of child
            {
                //error or first child
                free(args);
                free_made_env(env);
                if(-1 == write(child2par[1], &pid2, sizeof(pid_t)) )
                {
                    fprintf(error_fh, "exec(): failed to send pid to parent\n");
                    pid2=-1;
                }

                if(stdin_txt)
                {
                    if( -1 == write(stdin_pipe[1], stdin_txt, (size_t)stdin_sz))
                    {
                        fprintf(error_fh, "exec(): failed to write to stdin of command %s\n", strerror(errno));
                        exit(1);
                    }
                }

                close(stdin_pipe[1]);
                close(child2par[1]);
                exit((pid2<0?1:0));
            }
            //grandchild from here on
            rp_pipe_close(child2par,1);
            rp_fclose(stdin);
            rp_fclose(stdout);
            rp_fclose(stderr);
            /* not left closed: the next files the program opens would become
               its stdout and stderr, and some (chrome) refuse to start */
            {
                int nfd = open("/dev/null", O_RDWR);
                if (nfd > -1)
                {
                    dup2(nfd, STDOUT_FILENO);
                    dup2(nfd, STDERR_FILENO);
                    if (nfd > STDERR_FILENO) close(nfd);
                }
            }
        }
        else
        {
            close(stdout_pipe[0]);
            close(stderr_pipe[0]);
            close(stdin_pipe[1]);
            // make pipe equivalent to stdout and stderr
            dup2(stdout_pipe[1], STDOUT_FILENO);
            dup2(stderr_pipe[1], STDERR_FILENO);
            // close unused pipes
            close(stdout_pipe[1]);
            close(stderr_pipe[1]);
        }
        // stdin for child, or grandchild if double fork
        dup2(stdin_pipe[0], STDIN_FILENO);
        rp_pipe_close(stdin_pipe,1);
        close(stdin_pipe[0]);

        if(cd)
        {
            if(chdir(cd))
            {
                fprintf(stderr, "exec(): could not change directory to %s: %s\n", cd, strerror(errno));
                goto fail;
            }
        }

        /* the program gets its stdin/stdout/stderr and keepFds, not
           whatever else this process and its other threads have open */
        rp_close_fds_except(keepfds, nkeep);

        if(env)
            execvpe(path, args, env);
        else
            execvp(path, args);

        fprintf(stderr, "exec(): could not execute %s: %s\n", args[0], strerror(errno));
        fail:
        free(args);
        free_made_env(env);
        exit(EXIT_FAILURE);
    }
#endif /* _WIN32 */

    if (background)
    {
        // return object
        duk_push_object(ctx);
        rp_pipe_close(child2par,1);
        waitpid(pid,&exit_status,0);
        /* SIGCHLD restore — background-branch */
        exec_wait_end();
        if(-1 == read(child2par[0], &pid2, sizeof(pid_t)) )
            RP_THROW(ctx, "exec(): failed to get pid from child");

        rp_pipe_close(child2par,0);
        rp_pipe_close(stdin_pipe,1);
        rp_pipe_close(stdin_pipe,0);
        DUK_PUT_NUMBER(ctx,  "pid", pid2, -2);

        // set stderr and stdout to null
        duk_push_null(ctx);
        duk_put_prop_string(ctx, -2, "stderr");
        duk_push_null(ctx);
        duk_put_prop_string(ctx, -2, "stdout");
        duk_push_int(ctx, (int) exit_status);
        duk_put_prop_string(ctx, -2, "exitStatus");

        // set timed_out to false
        DUK_PUT(ctx, boolean, "timedOut", 0, -2);
    }
    else
    {
        struct exec_outbuf ob[2] = { {NULL, 0, 0, -1}, {NULL, 0, 0, -1} };
        // create thread for timeout
        struct exec_thread_waitpid_arg arg;
        pthread_t thread;

        arg.killed = 0;
        if (timeout > 0)
        {
            arg.signal = kill_signal;
            arg.pid = pid;
            arg.timeout = timeout;
            pthread_create(&thread, NULL, duk_rp_exec_thread_waitpid, &arg);
        }

        // close unused pipes
        rp_pipe_close(stdout_pipe,1);
        rp_pipe_close(stderr_pipe,1);
        rp_pipe_close(stdin_pipe,0);

        /* Feed stdin and drain stdout/stderr together.  Doing them one at a
           time deadlocks as soon as the child fills a pipe (64k) we are not
           reading -- e.g. lots of stderr, or cat echoing a large stdin. */
        {
            const char *inp = stdin_txt, *ioerr = NULL;
            size_t inleft = stdin_txt ? (size_t)stdin_sz : 0;
            int open_out = 2, reaped = 0, ioerrno = 0, i;
            pid_t wp = 0;

            ob[0].fd = stdout_pipe[0];
            ob[1].fd = stderr_pipe[0];
            exit_status = -1;
            if (inleft)
                fcntl(stdin_pipe[1], F_SETFL, fcntl(stdin_pipe[1], F_GETFL) | O_NONBLOCK);
            else
                rp_pipe_close(stdin_pipe,1);

            while (open_out > 0 || inleft)
            {
                struct pollfd pfd[3];
                int np = 0, r, outidx[2], inidx = -1;

                for (i = 0; i < 2; i++)
                {
                    outidx[i] = -1;
                    if (ob[i].fd >= 0)
                    {
                        pfd[np].fd = ob[i].fd;
                        pfd[np].events = POLLIN;
                        outidx[i] = np++;
                    }
                }
                if (inleft)
                {
                    pfd[np].fd = stdin_pipe[1];
                    pfd[np].events = POLLOUT;
                    inidx = np++;
                }

                /* with a timeout, wake periodically to notice the kill */
                r = poll(pfd, np, timeout > 0 ? 100 : -1);
                if (r < 0)
                {
                    if (errno == EINTR)
                        continue;
                    ioerr = "could not poll output"; ioerrno = errno;
                    break;
                }

                if (inidx >= 0 && pfd[inidx].revents)
                {
                    ssize_t w = write(stdin_pipe[1], inp, inleft);
                    if (w > 0)
                    {
                        inp += w;
                        inleft -= w;
                    }
                    else if (w < 0 && errno != EAGAIN && errno != EINTR)
                    {
                        /* EPIPE: the child closed stdin early -- not necessarily
                           an error; its exit code says whether it failed */
                        if (errno != EPIPE)
                        {
                            ioerr = "could not write to stdin of command"; ioerrno = errno;
                            break;
                        }
                        inleft = 0;
                    }
                    if (!inleft)
                        rp_pipe_close(stdin_pipe,1);
                }

                for (i = 0; i < 2; i++)
                {
                    if (outidx[i] >= 0 && pfd[outidx[i]].revents)
                    {
                        int rr = exec_read_some(&ob[i]);
                        if (rr < 0)
                        {
                            ioerr = "could not read output buffer"; ioerrno = errno;
                            break;
                        }
                        if (rr == 0)
                        {
                            ob[i].fd = -1;
                            open_out--;
                        }
                    }
                }
                if (ioerr)
                    break;

                /* After a timeout kill, a grandchild may still hold the pipes
                   open.  Once the child itself is gone, take what is already
                   buffered and stop. */
                if (arg.killed)
                {
                    wp = waitpid(pid, &exit_status, WNOHANG);
                    if (wp != 0)
                    {
                        reaped = 1;
                        for (i = 0; i < 2; i++)
                        {
                            if (ob[i].fd < 0)
                                continue;
                            fcntl(ob[i].fd, F_SETFL, fcntl(ob[i].fd, F_GETFL) | O_NONBLOCK);
                            while (exec_read_some(&ob[i]) == 2)
                                ;
                        }
                        break;
                    }
                }
            }
            rp_pipe_close(stdin_pipe,1);

            if (ioerr)
            {
                EXEC_FG_ABORT; /* SIGCHLD restore — io-error path */
                free(ob[0].buf);
                free(ob[1].buf);
                rp_pipe_close(stdout_pipe,0);
                rp_pipe_close(stderr_pipe,0);
                free(args);
                free_made_env(env);
                RP_THROW(ctx, "exec(): %s: %s", ioerr, strerror(ioerrno));
            }

            /* on rare occasions, waitpid might hang without WNOHANG; no idea why.
             * exit_status is preset to -1 so a waitpid that returns -1 doesn't
             * leave us decoding garbage (the historical symptom: exit reported
             * as 0 then 230 for the same failing cmd). */
            if (!reaped)
                while((wp = waitpid(pid, &exit_status, WNOHANG)) == 0)
                    usleep(1000);

            /* SIGCHLD restore — foreground-branch (after waitpid completes,
             * before we decode exit_status). Doing this BEFORE decoding so
             * the disposition is already restored when we return. */
            exec_wait_end();

            if (wp > 0) {
                if(WIFEXITED(exit_status))
                    exit_status = WEXITSTATUS(exit_status);
                else if(WIFSIGNALED(exit_status))
                    exit_status = 128 + WTERMSIG(exit_status);
                else
                    exit_status = -1;
            } else {
                /* wp < 0: child auto-reaped before our waitpid (would mean
                 * SIG_IGN was somehow still in effect -- stay defensive).
                 * Don't decode garbage. */
                exit_status = -1;
            }
        }

        // cancel timeout thread in case it is still running
        if (timeout > 0)
        {
            pthread_cancel(thread);
            pthread_join(thread, NULL);
        }

        // push return object
        duk_push_object(ctx);

        if(return_buffer)
        {
            void *b = duk_push_fixed_buffer(ctx, (duk_size_t) ob[0].nread);
            if (ob[0].nread)
                memcpy(b, ob[0].buf, ob[0].nread);
        }
        else
            duk_push_lstring(ctx, ob[0].buf ? ob[0].buf : "", ob[0].nread);

        duk_put_prop_string(ctx, -2, "stdout");

        duk_push_lstring(ctx, ob[1].buf ? ob[1].buf : "", ob[1].nread);
        duk_put_prop_string(ctx, -2, "stderr");

        DUK_PUT(ctx, boolean, "timedOut", arg.killed, -2);
        DUK_PUT_NUMBER(ctx,  "exitStatus", exit_status, -2);
        DUK_PUT_NUMBER(ctx,  "pid", pid, -2);
        free(ob[0].buf);
        free(ob[1].buf);
        rp_pipe_close(stdout_pipe,0);
        rp_pipe_close(stderr_pipe,0);
        // above instead
        //rp_pipe_close(stdin_pipe,1);
    }
    free_made_env(env);
    free(args);
    return 1;
}

duk_ret_t duk_rp_getcwd(duk_context *ctx)
{
    char * cwd = getcwd(NULL, 0);

    if(!cwd)
        RP_THROW(ctx, "getcwd(): error - %s", strerror(errno));

#ifdef __CYGWIN__
    {
        char convpath[PATH_MAX];
        if(rp_cygwin_to_posixpath(cwd, convpath, sizeof(convpath))) {
            duk_push_string(ctx, convpath);
            free(cwd);
            return 1;
        }
    }
#endif

    duk_push_string(ctx, cwd);
    free(cwd);
    return 1;
}

duk_ret_t duk_rp_chdir(duk_context *ctx)
{
    const char * d = REQUIRE_UTF8(ctx, 0, "chdir(): argument must be a string (directory)");

    if(chdir(d))
        RP_THROW(ctx, "chdir(): error - %s", strerror(errno));

    return 0;
}


duk_ret_t duk_rp_exec(duk_context *ctx)
{
    duk_idx_t i=1, obj_idx=-1, top=duk_get_top(ctx), arr_idx;
    duk_uarridx_t arrayi=0;
    duk_push_object(ctx); //object for exec_raw
    duk_push_array(ctx);  //array for args

    arr_idx=duk_get_top_index(ctx);

    (void) REQUIRE_STRING(ctx, 0, "exec(): first argument must be a String (command to execute)");

    //first argument in argument list is command name
    duk_dup(ctx, 0);
    duk_put_prop_index(ctx, arr_idx, arrayi++);

#define stringify_arg(idx_rel) do{\
    duk_idx_t idx = duk_normalize_index(ctx, idx_rel);\
    if (!duk_is_string(ctx,idx))\
    {\
        if (duk_is_undefined(ctx, idx) )\
        {\
            duk_push_string(ctx, "undefined");\
            duk_replace(ctx,idx);\
        }\
        else if ( !duk_is_function(ctx, idx) )\
            (void)duk_json_encode(ctx, idx);\
        else\
        {\
            duk_push_string(ctx,"{_func:true}");\
            duk_replace(ctx,idx);\
        }\
    }\
} while(0)

    // rest of arguments, and mark where object is, if exists
    for (i=1; i<top; i++)
    {
        //first object found is our options object.
        if(obj_idx==-1 && duk_is_object(ctx,i) && !duk_is_function(ctx,i) && !duk_is_array(ctx,i))
        {
            obj_idx=i;
            continue;
        }

        stringify_arg(i);

        duk_dup(ctx,i);
        duk_put_prop_index(ctx, arr_idx, arrayi++);
    }

    /* Work on a copy of the options object: "path" and "args" are stored in
       it below, and the caller's object must come back unchanged (it may be
       reused for another call). */
    if(obj_idx!=-1)
    {
        duk_push_object(ctx);
        duk_enum(ctx, obj_idx, DUK_ENUM_OWN_PROPERTIES_ONLY);
        while (duk_next(ctx, -1, 1))
            duk_put_prop(ctx, -4);
        duk_pop(ctx);
        duk_replace(ctx, obj_idx);
    }

    /* stack: [ ..., empty_obj, args_arr ] */
    if(obj_idx!=-1)
    {
        int extraArgs=0;


        // check if we have an array of more arguments to append to current list
        if(duk_get_prop_string(ctx, obj_idx, "args"))
        {
            if(duk_is_array(ctx, -1))
                extraArgs=1;
            else
                RP_THROW(ctx, "exec(): option \"args\" must be an array");
        }
        else
        {
            duk_pop(ctx);
            /*
            if(duk_get_prop_string(ctx, obj_idx, "arguments"))
            {
                if(duk_is_array(ctx, -1))
                    extraArgs=1;
                else
                    duk_pop(ctx);
            }
            else
                duk_pop(ctx);
            */
        }

        if(extraArgs)
        {
            // put extra args at idx = -1 in primary array for arguments
            duk_uarridx_t j=0, len=duk_get_length(ctx, -1);
            for(;j<len;j++)
            {
                duk_get_prop_index(ctx, -1, j);
                stringify_arg(-1);
                duk_put_prop_index(ctx, arr_idx, arrayi++);
            }
            duk_pop(ctx); // "args" array
        }


        //pull obj_idx to top
        duk_pull(ctx, obj_idx);
        /* stack: [ ..., empty_obj, args_arr, options_object ] */
        duk_replace(ctx, -3);
        /* stack: [ ..., options_object, args_arr ] */
    }
    duk_put_prop_string(ctx, -2, "args");
    duk_pull(ctx,0);
    duk_put_prop_string(ctx,-2,"path");
    top=duk_get_top(ctx);
    if(top>1)
    {
        duk_replace(ctx, 0);
        top--;
    }
    for (i=1;i<top;i++)
        duk_pop(ctx);

    return duk_rp_exec_raw(ctx);
}

#ifdef _WIN32
/* 1 unless $SHELL is unset or names a Windows shell, which does not take -c
   as sh does.  Windows' ssh server sets it to cmd.exe or powershell.exe. */
static int win_posix_shell(const char *sh)
{
    static const char *const winsh[] = { "cmd", "cmd.exe", "powershell", "powershell.exe", "pwsh", "pwsh.exe" };
    const char *p, *base = sh;
    size_t i;

    if (!sh || !*sh) return 0;
    for (p = sh; *p; p++)
        if (*p == '/' || *p == '\\') base = p + 1;
    for (i = 0; i < sizeof(winsh) / sizeof(*winsh); i++)
        if (!strcasecmp(base, winsh[i])) return 0;
    return 1;
}
#endif

duk_ret_t duk_rp_shell(duk_context *ctx)
{
    duk_idx_t sidx=0;
    const char *sh=NULL;
    struct stat sb;

    if(!duk_is_string(ctx,sidx) && !duk_is_string(ctx,++sidx) )
        RP_THROW(ctx, "shell(): error, command must be a string");

    if (duk_is_undefined(ctx,1))
        duk_pop(ctx);

#ifdef _WIN32
    /* A POSIX shell if $SHELL names one that can be run (Git Bash sets it to
       /usr/bin/bash, which rpc_spawn finds as bash on PATH); otherwise
       cmd.exe /d /s /c "command", passed verbatim because cmd does its own
       parsing. */
    if (!win_posix_shell(getenv("SHELL")) || !rpc_program_exists(getenv("SHELL")))
    {
        const char *cmdexe = getenv("ComSpec");
        duk_idx_t top, i, opts = -1;

        if (!cmdexe || rp_stat(cmdexe, &sb))
            cmdexe = "cmd.exe";
        duk_push_sprintf(ctx, "\"%s\"", duk_get_string(ctx, sidx));
        duk_replace(ctx, sidx);
        duk_push_string(ctx, "/c");
        duk_insert(ctx, 0);
        duk_push_string(ctx, "/s");
        duk_insert(ctx, 0);
        duk_push_string(ctx, "/d");
        duk_insert(ctx, 0);
        duk_push_string(ctx, cmdexe);
        duk_insert(ctx, 0);

        top = duk_get_top(ctx);
        for (i = 1; i < top; i++)
            if (duk_is_object(ctx, i) && !duk_is_function(ctx, i) && !duk_is_array(ctx, i))
            {
                opts = i;
                break;
            }
        if (opts == -1)
        {
            duk_push_object(ctx);
            opts = duk_get_top_index(ctx);
        }
        else
        {
            /* a copy: the caller's object must not gain the flag below */
            duk_push_object(ctx);
            duk_enum(ctx, opts, DUK_ENUM_OWN_PROPERTIES_ONLY);
            while (duk_next(ctx, -1, 1))
                duk_put_prop(ctx, -4);
            duk_pop(ctx);
            duk_replace(ctx, opts);
        }
        duk_push_true(ctx);
        duk_put_prop_string(ctx, opts, "windowsVerbatimArguments");
        return duk_rp_exec(ctx);
    }
#endif

    if (getenv("SHELL"))
    {
        sh=getenv("SHELL");
#ifdef __CYGWIN__
        /* On relocated Cygwin, SHELL path may be in /cygdrive/ format.
           Convert to /c/... form so it resolves correctly. */
        {
            static char _shell_conv[PATH_MAX];
            if (rp_cygwin_to_posixpath(sh, _shell_conv, sizeof(_shell_conv)))
                sh = _shell_conv;
        }
#endif
    }
#ifndef RP_WINDOWS   /* there $SHELL was checked above with rpc_program_exists() */
    if (!sh || rp_stat(sh, &sb))
    {
        if (rp_stat("/bin/bash", &sb) == 0)
            sh = "/bin/bash";
        else if (rp_stat("/bin/sh", &sb) == 0)
            sh = "/bin/sh";
        else
            RP_THROW(ctx, "shell(): could not find a shell (tried $SHELL, /bin/bash, /bin/sh)");
    }
#endif
    duk_push_string(ctx,sh);
    duk_insert(ctx,0);
    duk_push_string(ctx,"-c");
    duk_insert(ctx,1);
    return duk_rp_exec(ctx);
}

/**
 * Kills a process with the process id given by the argument
 * @param {int} process id
 * @param {int} signal
 */
duk_ret_t duk_rp_kill(duk_context *ctx)
{
    pid_t pid = REQUIRE_INT(ctx, 0, "rampart.utils.kill - first argument (pid) must be an integer");
    int ret, x=0, signal = SIGTERM, kerrno=0, dothrow=0;

    if(duk_is_number(ctx,1))
        signal=REQUIRE_POSINT(ctx, 1, "rampart.utils.kill - second argument (signal) must be a positive integer");
    else if(duk_is_string(ctx,1))
    {
        const char *signame=duk_get_string(ctx,1);
        if(strcmp("SIGHUP", signame)==0) signal=SIGHUP;
        else if(strcmp("SIGINT", signame)==0) signal=SIGINT;
        else if(strcmp("SIGQUIT", signame)==0) signal=SIGQUIT;
        else if(strcmp("SIGILL", signame)==0) signal=SIGILL;
        else if(strcmp("SIGTRAP", signame)==0) signal=SIGTRAP;
        else if(strcmp("SIGABRT", signame)==0) signal=SIGABRT;
        else if(strcmp("SIGFPE", signame)==0) signal=SIGFPE;
        else if(strcmp("SIGKILL", signame)==0) signal=SIGKILL;
        else if(strcmp("SIGBUS", signame)==0) signal=SIGBUS;
        else if(strcmp("SIGSEGV", signame)==0) signal=SIGSEGV;
        else if(strcmp("SIGSYS", signame)==0) signal=SIGSYS;
        else if(strcmp("SIGPIPE", signame)==0) signal=SIGPIPE;
        else if(strcmp("SIGALRM", signame)==0) signal=SIGALRM;
        else if(strcmp("SIGTERM", signame)==0) signal=SIGTERM;
        else if(strcmp("SIGURG", signame)==0) signal=SIGURG;
        else if(strcmp("SIGSTOP", signame)==0) signal=SIGSTOP;
        else if(strcmp("SIGTSTP", signame)==0) signal=SIGTSTP;
        else if(strcmp("SIGCONT", signame)==0) signal=SIGCONT;
        else if(strcmp("SIGCHLD", signame)==0) signal=SIGCHLD;
        else if(strcmp("SIGTTIN", signame)==0) signal=SIGTTIN;
        else if(strcmp("SIGTTOU", signame)==0) signal=SIGTTOU;
        else if(strcmp("SIGIO", signame)==0) signal=SIGIO;
        else if(strcmp("SIGXCPU", signame)==0) signal=SIGXCPU;
        else if(strcmp("SIGXFSZ", signame)==0) signal=SIGXFSZ;
        else if(strcmp("SIGVTALRM", signame)==0) signal=SIGVTALRM;
        else if(strcmp("SIGPROF", signame)==0) signal=SIGPROF;
        else if(strcmp("SIGWINCH", signame)==0) signal=SIGWINCH;
        else if(strcmp("SIGUSR1", signame)==0) signal=SIGUSR1;
        else if(strcmp("SIGUSR2", signame)==0) signal=SIGUSR2;
        else
            RP_THROW(ctx, "'%s' is not a supported signal\n", signame);
    }

    if(!duk_is_undefined(ctx, 2))
        dothrow=REQUIRE_BOOL(ctx, 2, "rampart.utils.kill - third argument, if present, must be a Boolean (throwOnError)");

    errno=0;
    ret= kill(pid, signal);
    //printf("kill (%d, %d), ret=%d err='%s'\n",(int)pid, signal, ret, strerror(errno));
    kerrno=errno;
    if(signal)
        while(waitpid(pid, NULL, WNOHANG) == 0)
        {
            usleep(1000);
            x++;
            if(x>10)
            {
                break;
            }
        }

    if (ret || kerrno)
    {
        if(dothrow)
            RP_THROW(ctx, "Failed to send signal %d to process %d - %s", signal, (int)pid, strerror(errno));
        duk_push_false(ctx);
    }
    else
        duk_push_true(ctx);

    return 1;
}

/* ------------------------------------------------------------------
   checkProc(): read the process table directly (/proc on Linux, sysctl
   on macOS and the BSDs), so it works without ps, which varies (busybox
   has no -p) or may be missing.
   ------------------------------------------------------------------ */

typedef struct {
    pid_t pid;
    pid_t ppid;
    uid_t uid;              /* effective */
    char  comm[64];         /* kernel's process name, may be truncated */
    char *argv0;            /* first argument, or NULL if unreadable */
    char *cmd;              /* arguments joined by spaces, or NULL */
} rp_procinfo;

/* return nonzero to stop iterating */
typedef int (*rp_proc_cb)(rp_procinfo *pi, void *arg);

#define RP_PROC_MAXARGS (256*1024)

/* args: argv strings separated by NULs, `len' bytes.  Fills argv0 and cmd. */
static void rp_proc_setargs(rp_procinfo *pi, const char *args, size_t len)
{
    size_t i;

    while (len && args[len-1] == '\0')
        len--;
    if (!len)
        return;
    pi->argv0 = strdup(args);
    pi->cmd = malloc(len + 1);
    if (!pi->cmd)
        return;
    for (i = 0; i < len; i++)
        pi->cmd[i] = args[i] ? args[i] : ' ';
    pi->cmd[len] = '\0';
}

static void rp_proc_free(rp_procinfo *pi)
{
    free(pi->argv0);
    free(pi->cmd);
    pi->argv0 = pi->cmd = NULL;
}

#if defined(__linux__)

/* read a /proc file, which reports size 0, into a malloced nul-terminated buffer */
static char *rp_proc_readfile(const char *path, size_t max, size_t *lenp)
{
    int fd = open(path, O_RDONLY);
    size_t len = 0, cap = 4096;
    ssize_t r;
    char *buf;

    if (fd < 0)
        return NULL;
    buf = malloc(cap + 1);
    while (buf)
    {
        if (len == cap)
        {
            char *nb;
            if (cap >= max)
                break;
            cap *= 2;
            if (!(nb = realloc(buf, cap + 1)))
            {
                free(buf);
                buf = NULL;
                break;
            }
            buf = nb;
        }
        r = read(fd, buf + len, cap - len);
        if (r <= 0)
            break;
        len += (size_t)r;
    }
    close(fd);
    if (buf)
        buf[len] = '\0';
    if (lenp)
        *lenp = len;
    return buf;
}

/* fills `pi' for one pid; returns 0 if gone or a zombie */
static int rp_proc_get(pid_t pid, rp_procinfo *pi)
{
    char path[64], *buf, *p, *e, state = 0;
    size_t len;
    unsigned int ruid, euid;
    long ppid = 0;

    memset(pi, 0, sizeof(*pi));
    pi->pid = pid;

    snprintf(path, sizeof(path), "/proc/%d/stat", (int)pid);
    if (!(buf = rp_proc_readfile(path, 4096, NULL)))
        return 0;
    /* "pid (comm) S ppid ..." -- comm may itself hold ") " */
    p = strchr(buf, '(');
    e = strrchr(buf, ')');
    if (!p || !e || e < p || sscanf(e + 1, " %c %ld", &state, &ppid) != 2 || state == 'Z' || state == 'X')
    {
        free(buf);
        return 0;
    }
    len = (size_t)(e - p - 1);
    if (len >= sizeof(pi->comm))
        len = sizeof(pi->comm) - 1;
    memcpy(pi->comm, p + 1, len);
    pi->ppid = (pid_t)ppid;
    free(buf);

    snprintf(path, sizeof(path), "/proc/%d/status", (int)pid);
    if (!(buf = rp_proc_readfile(path, 65536, NULL)))
        return 0;
    if (!(p = strstr(buf, "\nUid:")) || sscanf(p + 5, "%u %u", &ruid, &euid) != 2)
    {
        free(buf);
        return 0;
    }
    pi->uid = (uid_t)euid;
    free(buf);

    snprintf(path, sizeof(path), "/proc/%d/cmdline", (int)pid);
    if ((buf = rp_proc_readfile(path, RP_PROC_MAXARGS, &len)))
    {
        rp_proc_setargs(pi, buf, len);
        free(buf);
    }
    return 1;
}

static int rp_proc_foreach(rp_proc_cb cb, void *arg)
{
    DIR *d = opendir("/proc");
    struct dirent *de;
    rp_procinfo pi;
    int stop = 0;

    if (!d)
        return -1;
    while (!stop && (de = readdir(d)))
    {
        char *end;
        long pid = strtol(de->d_name, &end, 10);

        if (*end || pid <= 0)
            continue;
        if (rp_proc_get((pid_t)pid, &pi))
        {
            stop = cb(&pi, arg);
            rp_proc_free(&pi);
        }
    }
    closedir(d);
    return 0;
}

#elif defined(__APPLE__) || defined(__FreeBSD__)

#ifdef __FreeBSD__
#include <sys/user.h>
#define RP_KP_PID(k)    ((k)->ki_pid)
#define RP_KP_PPID(k)   ((k)->ki_ppid)
#define RP_KP_UID(k)    ((k)->ki_uid)
#define RP_KP_COMM(k)   ((k)->ki_comm)
#define RP_KP_ZOMBIE(k) ((k)->ki_stat == SZOMB)
#define RP_KP_ALL       KERN_PROC_PROC
#else
#define RP_KP_PID(k)    ((k)->kp_proc.p_pid)
#define RP_KP_PPID(k)   ((k)->kp_eproc.e_ppid)
#define RP_KP_UID(k)    ((k)->kp_eproc.e_ucred.cr_uid)
#define RP_KP_COMM(k)   ((k)->kp_proc.p_comm)
#define RP_KP_ZOMBIE(k) ((k)->kp_proc.p_stat == SZOMB)
#define RP_KP_ALL       KERN_PROC_ALL
#endif

/* arguments of another user's process may be unreadable: argv0/cmd stay NULL */
static void rp_proc_getargs(rp_procinfo *pi)
{
#ifdef __FreeBSD__
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_ARGS, (int)pi->pid };
    size_t len = RP_PROC_MAXARGS;
    char *buf = malloc(len);

    if (buf && sysctl(mib, 4, buf, &len, NULL, 0) == 0)
        rp_proc_setargs(pi, buf, len);
    free(buf);
#else
    /* KERN_PROCARGS2: int argc, exec path, NUL padding, then argc strings */
    int mib[3] = { CTL_KERN, KERN_PROCARGS2, (int)pi->pid }, argc;
    size_t len = RP_PROC_MAXARGS;
    char *buf = malloc(len), *p, *end, *start;

    if (buf && sysctl(mib, 3, buf, &len, NULL, 0) == 0 && len > sizeof(int))
    {
        memcpy(&argc, buf, sizeof(int));
        end = buf + len;
        p = buf + sizeof(int);
        while (p < end && *p)           /* exec path */
            p++;
        while (p < end && !*p)          /* padding */
            p++;
        start = p;
        while (p < end && argc > 0)
        {
            if (!*p)
                argc--;
            p++;
        }
        if (p > start)
            rp_proc_setargs(pi, start, (size_t)(p - start));
    }
    free(buf);
#endif
}

static int rp_proc_fromkp(struct kinfo_proc *kp, rp_procinfo *pi)
{
    memset(pi, 0, sizeof(*pi));
    if (RP_KP_ZOMBIE(kp))
        return 0;
    pi->pid = RP_KP_PID(kp);
    pi->ppid = RP_KP_PPID(kp);
    pi->uid = RP_KP_UID(kp);
    snprintf(pi->comm, sizeof(pi->comm), "%s", RP_KP_COMM(kp));
    rp_proc_getargs(pi);
    return 1;
}

static int rp_proc_get(pid_t pid, rp_procinfo *pi)
{
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_PID, (int)pid };
    struct kinfo_proc kp;
    size_t len = sizeof(kp);

    memset(pi, 0, sizeof(*pi));
    if (sysctl(mib, 4, &kp, &len, NULL, 0) != 0 || len < sizeof(kp) || RP_KP_PID(&kp) != pid)
        return 0;
    return rp_proc_fromkp(&kp, pi);
}

static int rp_proc_foreach(rp_proc_cb cb, void *arg)
{
    int mib[4] = { CTL_KERN, KERN_PROC, RP_KP_ALL, 0 }, tries;
    struct kinfo_proc *kps = NULL;
    size_t len = 0, i, n;
    rp_procinfo pi;

    /* the table can grow between the size query and the read */
    for (tries = 0; tries < 5; tries++)
    {
        if (sysctl(mib, 3 + (RP_KP_ALL != KERN_PROC_ALL), NULL, &len, NULL, 0) != 0)
            return -1;
        len += len / 4;
        free(kps);
        if (!(kps = malloc(len)))
            return -1;
        if (sysctl(mib, 3 + (RP_KP_ALL != KERN_PROC_ALL), kps, &len, NULL, 0) == 0)
            break;
        if (errno != ENOMEM)
        {
            free(kps);
            return -1;
        }
    }
    n = len / sizeof(struct kinfo_proc);
    for (i = 0; i < n; i++)
    {
        if (rp_proc_fromkp(&kps[i], &pi))
        {
            int stop = cb(&pi, arg);
            rp_proc_free(&pi);
            if (stop)
                break;
        }
    }
    free(kps);
    return 0;
}

#elif defined(_WIN32)

/* Windows: a Toolhelp snapshot for pid, parent and exe name ("name" is the
   exe's file name, e.g. "rampart.exe"; a name given without ".exe" also
   matches, see rp_proc_name_matches()).  The command line comes from
   NtQueryInformationProcess(ProcessCommandLineInformation), the uid is
   this user's (getuid()) when the process runs as this user and 65534
   ("nobody") otherwise. */
#include <tlhelp32.h>
#include <winternl.h>     /* UNICODE_STRING */

typedef LONG (NTAPI *rp_ntqip_fn)(HANDLE, int, PVOID, ULONG, PULONG);

static char *rp_w_to_u8(const wchar_t *w, int wlen)
{
    int n = WideCharToMultiByte(CP_UTF8, 0, w, wlen, NULL, 0, NULL, NULL);
    char *s;
    if (n <= 0 || !(s = malloc((size_t)n + 1)))
        return NULL;
    WideCharToMultiByte(CP_UTF8, 0, w, wlen, s, n, NULL, NULL);
    s[n] = '\0';
    return s;
}

/* does the token of process h belong to the same user as this process? */
static int rp_proc_same_user(HANDLE h)
{
    static BYTE mine[SECURITY_MAX_SID_SIZE + sizeof(TOKEN_USER)];
    static int have_mine = 0;
    BYTE theirs[SECURITY_MAX_SID_SIZE + sizeof(TOKEN_USER)];
    HANDLE tok;
    DWORD len;
    int same = 0;

    if (!have_mine)
    {
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok))
            return 0;
        if (GetTokenInformation(tok, TokenUser, mine, sizeof(mine), &len))
            have_mine = 1;
        CloseHandle(tok);
        if (!have_mine)
            return 0;
    }
    if (!OpenProcessToken(h, TOKEN_QUERY, &tok))
        return 0;
    if (GetTokenInformation(tok, TokenUser, theirs, sizeof(theirs), &len))
        same = EqualSid(((TOKEN_USER *)mine)->User.Sid, ((TOKEN_USER *)theirs)->User.Sid);
    CloseHandle(tok);
    return same;
}

/* uid, argv0 and cmd of an open process (unreadable ones stay unset) */
static void rp_proc_fill(rp_procinfo *pi)
{
    static rp_ntqip_fn ntqip = NULL;
    static int looked = 0;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)pi->pid);

    pi->uid = 65534;
    if (!h)
        return;
    if (rp_proc_same_user(h))
        pi->uid = getuid();
    if (!looked)
    {
        HMODULE nt = GetModuleHandleW(L"ntdll.dll");
        ntqip = nt ? (rp_ntqip_fn)(void *)GetProcAddress(nt, "NtQueryInformationProcess") : NULL;
        looked = 1;
    }
    if (ntqip)
    {
        ULONG len = 0;
        /* 60: ProcessCommandLineInformation, a UNICODE_STRING and its text */
        ntqip(h, 60, NULL, 0, &len);
        if (len && len < RP_PROC_MAXARGS * 2)
        {
            UNICODE_STRING *us = malloc(len);
            if (us && ntqip(h, 60, us, len, &len) >= 0 && us->Buffer && us->Length)
            {
                pi->cmd = rp_w_to_u8(us->Buffer, us->Length / sizeof(wchar_t));
                if (pi->cmd)
                {
                    /* argv[0]: the first word, which may be quoted */
                    const char *s = pi->cmd, *e;
                    if (*s == '"')
                    {
                        s++;
                        e = strchr(s, '"');
                    }
                    else
                        e = strpbrk(s, " \t");
                    if (!e)
                        e = s + strlen(s);
                    if ((pi->argv0 = malloc((size_t)(e - s) + 1)))
                    {
                        memcpy(pi->argv0, s, (size_t)(e - s));
                        pi->argv0[e - s] = '\0';
                    }
                }
            }
            free(us);
        }
    }
    CloseHandle(h);
}

static int rp_proc_fromentry(PROCESSENTRY32W *pe, rp_procinfo *pi)
{
    char *name;

    memset(pi, 0, sizeof(*pi));
    pi->pid = (pid_t)pe->th32ProcessID;
    pi->ppid = (pid_t)pe->th32ParentProcessID;
    if ((name = rp_w_to_u8(pe->szExeFile, -1)))
    {
        snprintf(pi->comm, sizeof(pi->comm), "%s", name);
        free(name);
    }
    rp_proc_fill(pi);
    return 1;
}

static int rp_proc_foreach(rp_proc_cb cb, void *arg)
{
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    PROCESSENTRY32W pe;
    rp_procinfo pi;

    if (snap == INVALID_HANDLE_VALUE)
    {
        errno = EIO;
        return -1;
    }
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe))
    {
        do
        {
            /* skip the System Idle Process (pid 0) */
            if (pe.th32ProcessID && rp_proc_fromentry(&pe, &pi))
            {
                int stop = cb(&pi, arg);
                rp_proc_free(&pi);
                if (stop)
                    break;
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return 0;
}

typedef struct { pid_t pid; rp_procinfo *pi; int found; } rp_proc_find;

static int rp_proc_find_cb(rp_procinfo *pi, void *arg)
{
    rp_proc_find *f = (rp_proc_find *)arg;
    if (pi->pid != f->pid)
        return 0;
    *f->pi = *pi;                     /* take over its strings */
    pi->argv0 = pi->cmd = NULL;
    f->found = 1;
    return 1;
}

static int rp_proc_get(pid_t pid, rp_procinfo *pi)
{
    rp_proc_find f = { pid, pi, 0 };
    HANDLE h = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)pid);
    DWORD code;

    memset(pi, 0, sizeof(*pi));
    if (h)
    {
        /* exited, though something still holds a handle (a zombie, in effect) */
        int gone = GetExitCodeProcess(h, &code) && code != STILL_ACTIVE;
        CloseHandle(h);
        if (gone)
            return 0;
    }
    if (rp_proc_foreach(rp_proc_find_cb, &f) != 0)
        return 0;
    return f.found;
}

#else
#define RP_PROC_UNSUPPORTED 1
#endif

typedef struct {
    duk_context *ctx;
    duk_idx_t    name_idx;  /* string, RegExp, or undefined/null for any */
    int          is_regex;
    int          sameuser;
    uid_t        myuid;
    pid_t        mypid;
    duk_uarridx_t n;        /* entries pushed to the result array */
} rp_proc_match;

/* program name: the kernel's name (possibly truncated) or argv[0]'s basename */
static int rp_proc_name_matches(rp_procinfo *pi, const char *name)
{
    size_t clen = strlen(pi->comm);

#ifdef _WIN32
    /* exe names: case-insensitive, and "rampart" matches "rampart.exe" */
    {
        size_t nlen = strlen(name);
        const char *b = pi->argv0 ? pi->argv0 + strlen(pi->argv0) : NULL;

        if (!strcasecmp(pi->comm, name))
            return 1;
        if (clen == nlen + 4 && !strncasecmp(pi->comm, name, nlen) && !strcasecmp(pi->comm + nlen, ".exe"))
            return 1;
        if (b)
        {
            /* argv[0]'s basename, with either separator */
            while (b > pi->argv0 && b[-1] != '/' && b[-1] != '\\')
                b--;
            if (!strcasecmp(b, name))
                return 1;
        }
        return 0;
    }
#endif
    if (!strcmp(pi->comm, name))
        return 1;
    /* truncated kernel names: 15 chars on Linux, 16 on macOS, 19 on FreeBSD */
    if (clen >= 15 && !strncmp(pi->comm, name, clen))
        return 1;
    if (pi->argv0)
    {
        const char *b = strrchr(pi->argv0, '/');
        if (!strcmp(b ? b + 1 : pi->argv0, name))
            return 1;
    }
    return 0;
}

static int rp_proc_matches(rp_proc_match *m, rp_procinfo *pi)
{
    duk_context *ctx = m->ctx;
    int ret;

    if (m->sameuser && pi->uid != m->myuid)
        return 0;
    if (duk_is_null_or_undefined(ctx, m->name_idx))
        return 1;
    if (!m->is_regex)
        return rp_proc_name_matches(pi, duk_rp_utf8_string(ctx, m->name_idx));

    /* RegExp: tested against the whole command line; reset lastIndex for /g */
    duk_push_int(ctx, 0);
    duk_put_prop_string(ctx, m->name_idx, "lastIndex");
    duk_push_string(ctx, "test");
    duk_push_string(ctx, pi->cmd ? pi->cmd : pi->comm);
    duk_call_prop(ctx, m->name_idx, 1);
    ret = duk_to_boolean(ctx, -1);
    duk_pop(ctx);
    return ret;
}

static void rp_proc_push(duk_context *ctx, rp_procinfo *pi)
{
    duk_push_object(ctx);
    duk_push_int(ctx, (duk_int_t)pi->pid);
    duk_put_prop_string(ctx, -2, "pid");
    duk_push_int(ctx, (duk_int_t)pi->ppid);
    duk_put_prop_string(ctx, -2, "ppid");
    duk_push_number(ctx, (double)pi->uid);
    duk_put_prop_string(ctx, -2, "uid");
    duk_push_string(ctx, pi->comm);
    duk_put_prop_string(ctx, -2, "name");
    duk_push_string(ctx, pi->cmd ? pi->cmd : "");
    duk_put_prop_string(ctx, -2, "command");
}

static int rp_proc_list_cb(rp_procinfo *pi, void *arg)
{
    rp_proc_match *m = (rp_proc_match *)arg;

    if (pi->pid != m->mypid && rp_proc_matches(m, pi))
    {
        rp_proc_push(m->ctx, pi);
        duk_put_prop_index(m->ctx, -2, m->n++);
    }
    return 0;
}

/**
 * rampart.utils.checkProc(name[, pid[, sameUser]])
 * rampart.utils.checkProc({name:, pid:, sameUser:})
 *
 * name: string (program name), RegExp (tested on the command line),
 *       or null/undefined for any process.
 * With pid: true if that process is running and matches, else false.
 * Without: an array of {pid, ppid, uid, name, command}, excluding this process.
 * sameUser (default false): only processes running as this user.
 */
duk_ret_t duk_rp_checkproc(duk_context *ctx)
{
    rp_proc_match m;
    duk_idx_t name_idx, pid_idx, su_idx;
    pid_t pid = 0;
    int arg0_is_regex = 0;

    if (duk_get_top(ctx) > 3)
        duk_set_top(ctx, 3);
    if (duk_is_object(ctx, 0))
    {
        duk_get_global_string(ctx, "RegExp");
        arg0_is_regex = duk_instanceof(ctx, 0, -1);
        duk_pop(ctx);
    }

    if (duk_is_object(ctx, 0) && !duk_is_function(ctx, 0) && !duk_is_array(ctx, 0) && !arg0_is_regex)
    {
        duk_get_prop_string(ctx, 0, "name");
        name_idx = duk_get_top_index(ctx);
        duk_get_prop_string(ctx, 0, "pid");
        pid_idx = duk_get_top_index(ctx);
        duk_get_prop_string(ctx, 0, "sameUser");
        su_idx = duk_get_top_index(ctx);
    }
    else
    {
        duk_set_top(ctx, 3);
        name_idx = 0;
        pid_idx = 1;
        su_idx = 2;
    }

    memset(&m, 0, sizeof(m));
    m.ctx = ctx;
    m.name_idx = name_idx;
    m.myuid = geteuid();
    m.mypid = getpid();

    if (!duk_is_null_or_undefined(ctx, name_idx))
    {
        if (duk_is_string(ctx, name_idx))
        {
            if (!*duk_get_string(ctx, name_idx))
                RP_THROW(ctx, "rampart.utils.checkProc - name must not be empty");
        }
        else
        {
            duk_get_global_string(ctx, "RegExp");
            if (!duk_instanceof(ctx, name_idx, -1))
                RP_THROW(ctx, "rampart.utils.checkProc - name must be a String, a RegExp or null");
            duk_pop(ctx);
            m.is_regex = 1;
        }
    }

    if (!duk_is_null_or_undefined(ctx, pid_idx))
    {
        double d;

        if (!duk_is_number(ctx, pid_idx))
            RP_THROW(ctx, "rampart.utils.checkProc - pid must be a positive integer");
        d = duk_get_number(ctx, pid_idx);
        if (d < 1 || d != (double)(pid_t)d)
            RP_THROW(ctx, "rampart.utils.checkProc - pid must be a positive integer");
        pid = (pid_t)d;
    }

    if (!duk_is_null_or_undefined(ctx, su_idx))
        m.sameuser = REQUIRE_BOOL(ctx, su_idx, "rampart.utils.checkProc - sameUser must be a Boolean");

#ifdef RP_PROC_UNSUPPORTED
    RP_THROW(ctx, "rampart.utils.checkProc - not supported on this platform");
#else
    if (pid)
    {
        rp_procinfo pi;
        int ret = 0;

        if (rp_proc_get(pid, &pi))
        {
            ret = rp_proc_matches(&m, &pi);
            rp_proc_free(&pi);
        }
        duk_push_boolean(ctx, ret);
        return 1;
    }

    duk_push_array(ctx);
    if (rp_proc_foreach(rp_proc_list_cb, &m) != 0)
        RP_THROW(ctx, "rampart.utils.checkProc - could not read the process table: %s", strerror(errno));
    return 1;
#endif
}

/**
 * Creates a directory with the name given as a path
 * @param {path} - the directory to be created
 * @param {mode=} - the mode of the newly created directory (default: 0755)
 * Ex.
 * utils.mkdir("new/directory")
 */
duk_ret_t duk_rp_mkdir(duk_context *ctx)
{
    const char *path;
    mode_t mode=0755;

    path = duk_rp_require_utf8_string(ctx, 0);
    if(duk_is_string(ctx,1))
    {
        char *e;
        const char *s=duk_get_string(ctx,1);

        mode=(mode_t)strtol(s,&e,8);
        if(s==e)
            mode=0755;
    }
    else if (duk_is_number(ctx,1))
        mode=(mode_t)duk_get_int(ctx,1);

    if(rp_mkdir_parent(path,mode)==-1)
        RP_THROW(ctx, "mkdir(): error creating directory '%s': %s", path, strerror(errno));

    return 0;
}

/**
 * Removes an empty directory with the name given as a path. Allows recursively removing nested directories
 * @param {string} path - The path to the directory to be deleted
 * @param {boolean=} recursive - whether to recursively delete. Set to false by default.
 * Ex.
 * utils.rmdir("directory/to/be/deleted")
 */
duk_ret_t duk_rp_rmdir(duk_context *ctx)
{
    const char *path;
    int recursive;

    path = duk_rp_require_utf8_string(ctx, 0);
    recursive = duk_get_boolean_default(ctx, 1, 0);

    {
        int length=strlen(path);
        char _path[length+1];

        strcpy(_path, path);

        if (rmdir(path) != 0)
            RP_THROW(ctx, "rmdir(): error removing directory: %s", strerror(errno));

        if (recursive)
        {
            char *p;
            for (p = _path + length - 1; p != _path; p--)
            { // Traverse the path backwards to delete nested directories

                if (*p == '/')
                {

                    *p = '\0';
                    if( strcmp(".", _path)!=0 && rmdir(_path) != 0)
                        RP_THROW(ctx, "rmdir(): error removing directories recursively: %s", strerror(errno));

                    *p = '/';
                }
            }
        }
    }
    return 0;
}
/**
 * Reads the directory given by path.
 * @param {path} the directory
 * @param {showhidden} list ".*" files a well
 * @returns an array of file names
 */
duk_ret_t duk_rp_readdir(duk_context *ctx)
{
    const char *path = duk_rp_require_utf8_string(ctx, 0);
    int i=0,
        showhidden=duk_get_boolean_default(ctx,1,0);

    /* :zip: paths: enumerate zip entries that are immediate children of
       the requested prefix.  Honors showhidden. */
    if (rp_has_zip_payload && strncmp(path, ":zip:", 5) == 0)
    {
        if (rp_zip_init() != 0)
            RP_THROW(ctx, "readdir(): zip payload init failed for %s", path);
        const char *zp = path + 5;
        if (*zp == '/') zp++;

        char prefix[PATH_MAX];
        size_t plen = 0;
        if (*zp)
        {
            /* normalize "." / ".." then ensure trailing '/' */
            if (rp_zip_normalize("", zp, prefix, sizeof(prefix)) != 0)
                RP_THROW(ctx, "readdir(): bad :zip: path %s", path);
            plen = strlen(prefix);
            if (plen && prefix[plen-1] != '/')
            {
                if (plen + 2 > sizeof(prefix))
                    RP_THROW(ctx, "readdir(): :zip: path too long: %s", path);
                prefix[plen++] = '/';
                prefix[plen] = '\0';
            }
        }

        size_t n = rp_zip_count();
        int dir_exists = (plen == 0);  /* root always exists */
        duk_push_array(ctx);
        for (size_t k = 0; k < n; k++)
        {
            const rp_zip_entry *e = rp_zip_at(k);
            if (e->name_len < plen) continue;
            if (plen && memcmp(e->name, prefix, plen) != 0) continue;
            dir_exists = 1;

            const char *child = e->name + plen;
            size_t clen = e->name_len - plen;
            if (clen == 0) continue;  /* the dir marker itself */

            /* trim a single trailing '/' on directory entries */
            if (child[clen-1] == '/') clen--;
            if (clen == 0) continue;

            /* immediate children only -- no internal slash */
            int internal_slash = 0;
            for (size_t j = 0; j < clen; j++)
                if (child[j] == '/') { internal_slash = 1; break; }
            if (internal_slash) continue;

            if (!showhidden && child[0] == '.') continue;

            duk_push_lstring(ctx, child, clen);
            duk_put_prop_index(ctx, -2, i++);
        }
        if (!dir_exists)
            RP_THROW(ctx, "readdir(): could not open directory %s: No such file or directory", path);
        return 1;
    }

    DIR *dir = opendir(path);
    struct dirent *entry=NULL;

    if (dir == NULL)
        RP_THROW(ctx, "readdir(): could not open directory %s: %s", path, strerror(errno));

    errno = 0;
    duk_push_array(ctx);

    while ((entry = readdir(dir)) != NULL)
    {
        if( showhidden || *(entry->d_name) != '.')
        {
            duk_push_string(ctx, entry->d_name);
            duk_put_prop_index(ctx, -2, i++);
        }
    }
    if (errno)
    {
        closedir(dir);
        RP_THROW(ctx, "readdir(): error reading directory %s: %s", path, strerror(errno));
    }

    closedir(dir);
    return 1;
}

#define DUK_UTIL_REMOVE_FILE(ctx, file)                                                                \
    if (remove(file))                                                                                  \
        RP_THROW(ctx, "could not remove '%s': %s", file, strerror(errno));

/**
 * Copies the file from src to dest. Passing overwrite will overwrite any file already present.
 * It will try to preserve the file mode.
 * @typedef {Object} CopyFileOptions
 * @property {string} src - the path to the file source.
 * @property {string} dest - the path to where the file will be moved.
 * @property {string=} overwrite - whether to overwrite any existing file at dest. Set to false by default.
 * @param {{ src: string, dest: string, overwrite: boolean }} options - the options to be given
 */
duk_ret_t duk_rp_copyFile(duk_context *ctx, char *fname)
{
    duk_idx_t i=0, obj_idx=-1, top=duk_get_top(ctx);
    const char *src_filename=NULL, *dest_filename=NULL;
    int overwrite=0;

    for (;i<top;i++)
    {
        if( duk_is_string(ctx,i) )
        {
            if(src_filename == NULL)
                src_filename=duk_rp_utf8_string(ctx,i);
            else if(dest_filename == NULL)
                dest_filename=duk_rp_utf8_string(ctx,i);
        }

        else if (duk_is_boolean(ctx,i))
            overwrite=duk_get_boolean(ctx,i);

        else if (duk_is_object(ctx,i) && !duk_is_array(ctx,i) && !duk_is_function(ctx,i) )
            obj_idx=i;
    }

    if (obj_idx != -1)
    {
        if( duk_get_prop_string(ctx, obj_idx, "src") )
            src_filename = duk_rp_require_utf8_string(ctx, -1);
        duk_pop(ctx);

        if( duk_get_prop_string(ctx, obj_idx, "dest") )
            dest_filename = duk_rp_require_utf8_string(ctx, -1);
        duk_pop(ctx);

        if( duk_get_prop_string(ctx, obj_idx, "overwrite") )
            overwrite = duk_get_boolean_default(ctx, -1, 0);
        duk_pop(ctx);
    }

    if (!src_filename)
        RP_THROW(ctx, "%s: source file not specified",fname);

    if (!dest_filename)
        RP_THROW(ctx, "%s: destination file not specified",fname);

    /* test if they are the same file
    if(! testlink(ctx, src_filename, dest_filename))
        RP_THROW(ctx, "%s: error getting status '%s': %s", fname, src_filename, strerror(errno));

    (void) testlink(ctx, dest_filename, src_filename);
    */

    {
        FILE *dest, *src = rp_fopen(src_filename, "r");
        struct stat src_stat, dest_stat;
        int err;

        if (src == NULL)
        {
            RP_THROW(ctx, "%s: could not open file '%s': %s", fname, src_filename, strerror(errno));
        }

        if (rp_stat(src_filename, &src_stat))
        {
            rp_fclose(src);
            RP_THROW(ctx, "%s: error getting status '%s': %s", fname, src_filename, strerror(errno));
        }

        err = rp_stat(dest_filename, &dest_stat);
        if(!err)
        {
#ifdef RP_WINDOWS
            /* st_ino has only 16 bits of the file index there */
            if(rpc_same_file(src_filename, dest_filename))
#else
            if(dest_stat.st_ino == src_stat.st_ino)
#endif
            {
                rp_fclose(src);
                RP_THROW(ctx, "copyFile(): same file: '%s' is the same file as or a link to '%s'", src_filename, dest_filename);
            }
        }

        if (!err && !overwrite)
        {
            // file exists and shouldn't be overwritten
            rp_fclose(src);
            RP_THROW(ctx, "%s: error copying '%s': %s", fname, dest_filename, "file already exists");
        }

        if (err && errno != ENOENT)
        {
            rp_fclose(src);
            RP_THROW(ctx, "%s: error getting status '%s': %s", fname, dest_filename, strerror(errno));
        }

        dest = rp_fopen(dest_filename, "w");
        if (dest == NULL)
        {
            rp_fclose(src);
            RP_THROW(ctx, "%s: could not open file '%s': %s", fname, dest_filename, strerror(errno));
        }
        {
            char buf[BUFREADSZ];
            int nread;
            while ((nread = read(fileno(src), buf, BUFREADSZ)) > 0)
            {
                if (write(fileno(dest), buf, nread) != nread)
                {
                    rp_fclose(src);
                    rp_fclose(dest);
                    DUK_UTIL_REMOVE_FILE(ctx, dest_filename);
                    RP_THROW(ctx, "%s: could not write to file '%s': %s", fname, dest_filename, strerror(errno));
                }
            }
            if (nread < 0)
            {
                rp_fclose(src);
                rp_fclose(dest);
                DUK_UTIL_REMOVE_FILE(ctx, dest_filename);
                RP_THROW(ctx, "%s: error reading file '%s': %s", fname, src_filename, strerror(errno));
            }
            if (chmod(dest_filename, src_stat.st_mode))
            {
                //DUK_UTIL_REMOVE_FILE(ctx, dest_filename);
                rp_fclose(src);
                rp_fclose(dest);
                RP_THROW(ctx, "%s: error setting file mode %o for '%s': %s", fname, src_stat.st_mode, dest_filename, strerror(errno));
            }
        }
        rp_fclose(src);
        rp_fclose(dest);
        /* check that file stats and is the same size */
        errno=0;
        if (rp_stat(dest_filename, &dest_stat) != 0)
            RP_THROW(ctx, "%s: error getting information for '%s' after copy: %s", fname, dest_filename, strerror(errno));

        /* if src is growing, dest might be smaller now
           but src was stat'd when copy began, so dest
           should always be equal or larger than what src
           was before copy began.
           if src is truncated during copy, dest could be smaller.
           However user should be informed, so still throw error           */
        if(dest_stat.st_size < src_stat.st_size)
            RP_THROW(ctx, "%s: error copying file (partial copy) '%d' bytes copied", fname, (int) dest_stat.st_size); /* F-low: was missing the %s arg */
    }
    return 0;
}

duk_ret_t duk_rp_copy_file(duk_context *ctx)
{
    return duk_rp_copyFile(ctx, "copyFile()");
}

/**
 * Deletes a file at the given path
 * @param {string} file - the file to be deleted
 */
duk_ret_t duk_rp_delete(duk_context *ctx)
{
    const char *file = duk_rp_require_utf8_string(ctx, -1);

    if (remove(file) != 0)
    {
#ifdef __CYGWIN__
        /* On Cygwin (Windows), open files can't be deleted while held
           open by another process (EBUSY).  Try GC + retry in case
           the handle is held by a JS/Python object in this thread. */
        if (errno == EBUSY || errno == EACCES)
        {
            int retries;
            for (retries = 0; retries < 3; retries++)
            {
                duk_gc(ctx, 0);
                usleep(10000);
                if (remove(file) == 0)
                    return 0;
            }
        }
#endif
        RP_THROW(ctx, "rmFile(): error deleting file: %s", strerror(errno));
    }

    return 0;
}

/**
 * Creates a hard or symbolic link
 * @typedef {Object} LinkOptions
 * @property {string} path - the path to the source file to link
 * @property {string} target - the path target file that will be created
 * @property {boolean=} hard - whether the link is hard. Set to false by default.
 * @param {{src: string, target: string, hard: boolean }} options
 * Ex.
 * symlink({ src: "some_file", target: "some_link"});
 * symlink("some_file", "some_link");
 * link({ src: "some_file", target: "some_link"});
 * link("some_file", "some_link");
 */
duk_ret_t duk_rp_symHardLink(duk_context *ctx, int hard)
{
    const char *src=NULL, *target=NULL;
    duk_idx_t i=0, obj_idx=-1, top=duk_get_top(ctx);

    for (;i<top;i++)
    {
        if( duk_is_string(ctx,i) )
        {
            if(src == NULL)
                src=duk_rp_utf8_string(ctx,i);
            else if(target == NULL)
                target=duk_rp_utf8_string(ctx,i);
        }

        else if (duk_is_object(ctx,i) && !duk_is_array(ctx,i) && !duk_is_function(ctx,i) )
            obj_idx=i;
    }

    if (obj_idx != -1)
    {
        if( duk_get_prop_string(ctx, obj_idx, "src") )
            src = duk_rp_require_utf8_string(ctx, -1);
        duk_pop(ctx);

        if( duk_get_prop_string(ctx, obj_idx, "target") )
            target = duk_rp_require_utf8_string(ctx, -1);
        duk_pop(ctx);

    }

    if (!src)
        RP_THROW(ctx, "link(): source file not specified");

    if (!target)
        RP_THROW(ctx, "link(): target name not specified");

    if (!hard)
    {
        if (symlink(src, target))
            RP_THROW(ctx, "link(): error creating symbolic link from '%s' to '%s': %s", src, target, strerror(errno));
    }
    else
    {
        if (link(src, target))
            RP_THROW(ctx, "link(): error creating hard link from '%s' to '%s': %s", src, target, strerror(errno));
    }
    return 0;
}

duk_ret_t duk_rp_symlink(duk_context *ctx)
{
    return duk_rp_symHardLink(ctx, 0);
}

duk_ret_t duk_rp_link(duk_context *ctx)
{
    return duk_rp_symHardLink(ctx, 1);
}


/**
 * Changes the file permissions of a specified file
 * @param {path} - The path to the file
 * @param {mode} - The new permissions for the file
 */
duk_ret_t duk_rp_chmod(duk_context *ctx)
{
    const char *path = duk_rp_require_utf8_string(ctx, 0);
    mode_t mode=0, old_umask=umask(0);

    if(duk_is_string(ctx,1))
    {
        char *e;
        const char *s=duk_get_string(ctx,1);

        mode=(mode_t)strtol(s,&e,8);
        if(s==e)
            RP_THROW(ctx, "chmod(): invalid mode: %s", s);
    }
    else if (duk_is_number(ctx,1))
        mode=(mode_t)duk_get_int(ctx,1);
    else
        RP_THROW(ctx, "chmod(): invalid or no mode specified");

    if (chmod(path, mode) == -1)
    {
        duk_push_error_object(ctx, DUK_ERR_ERROR, "chmod(): error changing permissions: %s", strerror(errno));
        (void)umask(old_umask);
        return duk_throw(ctx);
    }

    (void)umask(old_umask);
    return 0;
}

/**
 * Updates last access time to now. Creates the file if it doesn't exist.
 * @typedef {Object} TouchOptions
 * @property {string} path - The path to the file to update/create
 * @property {boolean=} nocreate - Don't create the file if exist (defaults to false)
 * @property {string?} reference - A file to copy last access time from instead of current time
 * @property {boolean=} setaccess - Set the access time (defaults to setting both access and modified if neither specified)
 * @property {boolean=} setmodify - Set the modified time (defaults to setting both access and modified if neither specified)
 * @param {TouchOptions} options
 */
duk_ret_t duk_rp_touch(duk_context *ctx)
{
    int nocreate=0, setaccess=1, setmodify=1;
    const char *path=NULL, *reference=NULL;
    time_t mtime=0, atime=0;

    if( duk_is_object(ctx,0))
    {
        duk_get_prop_string(ctx, 0, "path");
        path = duk_rp_require_utf8_string(ctx, -1);
        duk_pop(ctx);

        duk_get_prop_string(ctx, 0, "nocreate");
        nocreate = duk_get_boolean_default(ctx, -1, 0);
        duk_pop(ctx);

        duk_get_prop_string(ctx, 0, "reference");
        reference = duk_rp_utf8_string(ctx, -1);
        duk_pop(ctx);

        duk_get_prop_string(ctx, 0, "setaccess");
        if( duk_is_boolean(ctx, -1))
        {
            setaccess = duk_get_boolean_default(ctx, -1, 1);
            /* no pop here: the trailing duk_pop() after this if/else chain
               balances all branches.  Popping here too removed an extra
               stack entry (the options object at index 0), breaking the
               following setmodify lookup -> "invalid stack index 0". */
        }
        else if (duk_is_number(ctx, -1)) {
            setaccess = 2;
            atime = (time_t)duk_get_number(ctx, -1);   /* not duk_get_int: 32 bits, wraps in 2038 */
        } else if (
            duk_is_object(ctx, -1)  &&
            duk_has_prop_string(ctx, -1, "getMilliseconds") &&
            duk_has_prop_string(ctx, -1, "getUTCDay") )
        {
            duk_push_string(ctx, "getTime");
            duk_call_prop(ctx, -2, 0);
            setaccess = 2;
            atime = (time_t)duk_get_number(ctx, -1)/1000.0;
            duk_pop(ctx);
        }
        duk_pop(ctx);

        duk_get_prop_string(ctx, 0, "setmodify");
        if( duk_is_boolean(ctx, -1))
        {
            setmodify = duk_get_boolean_default(ctx, -1, 1);
            /* no pop here: balanced by the trailing duk_pop() below (see
               the matching note in the setaccess block above). */
        }
        else if (duk_is_number(ctx, -1)) {
            setmodify = 2;
            mtime = (time_t)duk_get_number(ctx, -1);
        } else if (
            duk_is_object(ctx, -1)  &&
            duk_has_prop_string(ctx, -1, "getMilliseconds") &&
            duk_has_prop_string(ctx, -1, "getUTCDay") )
        {
            duk_push_string(ctx, "getTime");
            duk_call_prop(ctx, -2, 0);
            setmodify = 2;
            mtime = (time_t)duk_get_number(ctx, -1)/1000.0;
            duk_pop(ctx);
        }

        duk_pop(ctx);
    }
    else if (duk_is_string(ctx, 0) )
        path=duk_rp_utf8_string(ctx, 0);

    {
        struct stat filestat;
        struct stat refrence_stat;
        struct utimbuf new_times;

        if (rp_stat(path, &filestat) != 0) // file doesn't exist
        {
            if (nocreate)
            {
                return 0;
            }
            else
            {
                FILE *fp = rp_fopen(path, "w"); // create file
                if (!fp)
                    RP_THROW(ctx, "touch(): failed to create file");
                rp_fclose(fp);
                if ( rp_stat(path, &filestat) != 0)
                {
                    RP_THROW(ctx, "touch(): failed to get file information");
                }
                if(setaccess == 2 || setmodify==2) {
                    new_times.actime =  (setaccess == 2) ? atime : filestat.st_atime;
                    new_times.modtime = (setmodify == 2) ? mtime : filestat.st_mtime;
                    utime(path, &new_times);
                }
            }
        }


        if (reference)
        {

            if (rp_stat(reference, &refrence_stat) != 0) //reference file doesn't exist
                RP_THROW(ctx, "touch(): reference file does not exist");

            new_times.modtime = setmodify ? refrence_stat.st_mtime : filestat.st_mtime; // if setmodify, update m_time
            new_times.actime = setaccess ? refrence_stat.st_atime : filestat.st_atime; // if setacccess, update a_time
        }
        else
        {
            if(setmodify==2)
                new_times.modtime = mtime;
            else
                new_times.modtime = setmodify ? time(NULL) : filestat.st_mtime; //set to current time if set modify


            if(setaccess==2)
                new_times.actime = atime;
            else
                new_times.actime = setaccess ? time(NULL) : filestat.st_atime;
        }

        utime(path, &new_times);
    }

    return 0;
}

/**
 * Renames or moves a source file to a target path.
 * @param {string} old - the source file or directory
 * @param {string} new - the target path
 * Ex.
 * utils.rename("sample.txt", "sample-2.txt");
 */
duk_ret_t duk_rp_rename(duk_context *ctx)
{
    const char *old = duk_rp_require_utf8_string(ctx, 0);
    const char *new = duk_rp_require_utf8_string(ctx, 1);

    if (rename(old, new))
    {
        if(errno==EXDEV)
        {
            (void)duk_rp_copyFile(ctx,"rename()");
            if (remove(old) != 0)
                RP_THROW(ctx, "rename(): error deleting old file: %s", strerror(errno));

            return 0;
        }
        RP_THROW(ctx, "error renaming '%s' to '%s': %s", old, new, strerror(errno));
    }

    return 0;
}

/**
 * Changes ownership of a file to a given user or group.
 * @typedef {Object} ChownOptions
 * @property {string} path - the path to the file to change
 * @property {string} group - the name of the group to change ownership to
 * @property {string} use - the name of the user to change ownership to
 * @param {ChownOptions} options
 */
duk_ret_t duk_rp_chown(duk_context *ctx)
{
    duk_idx_t i=0, obj_idx=-1, top=duk_get_top(ctx);
    const char *path = NULL, *group_name = NULL, *user_name = NULL;
    int gid = -1, uid = -1;
    gid_t group_id = 0;
    uid_t user_id = 0;

    for (;i<top;i++)
    {
        if( duk_is_string(ctx,i) || duk_is_number(ctx,i) )
        {
            if(path == NULL)
            {
                path=duk_rp_require_utf8_string(ctx,i);
            }
            else if(user_name == NULL && uid==-1)
            {
                if(duk_is_string(ctx,i))
                    user_name = duk_get_string(ctx,i);
                else
                {
                    uid=duk_get_int(ctx,i);
                    user_id=(uid_t)uid;
                }
            }
            else if(group_name == NULL && gid==-1)
            {
                if(duk_is_string(ctx,i))
                    group_name = duk_get_string(ctx,i);
                else
                {
                    gid=duk_get_int(ctx,i);
                    group_id=(gid_t)gid;
                }
            }
        }

        else if (duk_is_object(ctx,i) && !duk_is_array(ctx,i) && !duk_is_function(ctx,i) )
            obj_idx=i;
    }

    if(obj_idx !=-1 )
    {
        duk_get_prop_string(ctx, obj_idx, "path");
        path = duk_rp_require_utf8_string(ctx, -1);
        duk_pop(ctx);

        duk_get_prop_string(ctx, obj_idx, "group");
        if(duk_is_string(ctx,-1))
        {
            gid=1;
            group_name = duk_get_string(ctx, -1);
        }
        else if(duk_is_number(ctx,-1))
        {
            gid=duk_get_int(ctx, -1);
            group_id=(gid_t)gid;
        }
        /* absent/null: gid stays -1 -> group left unchanged */
        duk_pop(ctx);

        duk_get_prop_string(ctx, obj_idx, "user");
        if(duk_is_string(ctx,-1))
        {
            uid=1;
            user_name = duk_get_string(ctx, -1);
        }
        else if(duk_is_number(ctx,-1))
        {
            uid=duk_get_int(ctx,-1);
            user_id=(uid_t)uid;
        }
        /* absent/null: uid stays -1 -> owner left unchanged */
        duk_pop(ctx);
    }

    {
        struct stat file_stat;

        if (user_name)
        {
            struct passwd *user = getpwnam(user_name);

            if (user == NULL)
                RP_THROW(ctx, "error changing ownership (user not found): %s", strerror(errno));

            user_id = user->pw_uid;
            uid=1;
        }

        if (group_name)
        {
            struct group *grp = getgrnam(group_name);

            if (grp == NULL)
                RP_THROW(ctx, "error changing ownership (group not found): %s", strerror(errno));

            group_id = grp->gr_gid;
            gid=1;
        }


        rp_stat(path, &file_stat);
        if (uid == -1) // no specified user
        {
            user_id = file_stat.st_uid;
        }

        if (gid == -1) // no specified group
        {
            group_id = file_stat.st_gid;
        }

        if (chown(path, user_id, group_id) != 0)
            RP_THROW(ctx, "error changing  ownership: %s", strerror(errno));
    }
    return 0;
}

duk_ret_t duk_rp_nsleep(duk_context *ctx)
{
    double secs = REQUIRE_NUMBER(ctx, -1,  "rampart.sleep requires a number (float)");
    struct timespec stime;

    stime.tv_sec=(time_t)secs;
    stime.tv_nsec=(long)( 1000000000.0 * (secs - (double)stime.tv_sec) );
#ifdef _WIN32
    /* a short sleep would otherwise last one 15.6 ms system tick */
    if (secs < 0.05)
    {
        rpc_timer_short_begin();
        nanosleep(&stime,NULL);
        rpc_timer_short_end();
        return 0;
    }
#endif
    nanosleep(&stime,NULL);
    return 0;
}

static duk_ret_t include_js(duk_context *ctx)
{
    const char *script= REQUIRE_UTF8(ctx, -1, "rampart.include: - parameter must be a String (path of script to include)" );
    const char *bfn=NULL;
    size_t slen = strlen(script);
    RPPATH rp = {{0}};
    char *buffer = NULL;
    /* Try the appended-zip payload first when present, fall back to disk.
       Same precedence as require()'s resolve_id, so a bundle's includes/
       can ship JS that include() finds before any same-named disk file. */
    if (rp_has_zip_payload)
        rp = rp_find_zip_path((char*)script, "includes/");
    if (!strlen(rp.path))
        rp = rp_find_path((char*)script, "includes/");

    if(!strlen(rp.path) && strcmp(&script[slen-3], ".js") )
    {
        char jsscript[slen + 4];
        strcpy(jsscript, script);
        strcat(jsscript, ".js");
        if (rp_has_zip_payload)
            rp = rp_find_zip_path(jsscript, "includes/");
        if (!strlen(rp.path))
            rp = rp_find_path(jsscript, "includes/");
    }

    if(!strlen(rp.path))
    {
        RP_THROW(ctx, "could not include file %s: %s", script,  strerror(errno));
    }

    FILE *f = rp_fopen(rp.path, "r");
    if (!f)
        RP_THROW(ctx, "Could not open %s: %s\n", rp.path, strerror(errno));

    REMALLOC(buffer, rp.stat.st_size + 1);
    slen = fread(buffer, 1, rp.stat.st_size, f);
    if (rp.stat.st_size != slen)
        RP_THROW(ctx, "Error loading file %s: %s\n", rp.path, strerror(errno));

    buffer[rp.stat.st_size]='\0';

    if (! (bfn=duk_rp_babelize(ctx, rp.path, buffer, rp.stat.st_mtime, babel_setting_nostrict, NULL)) )
    {
        /* No babel: run through the transpiler -- handles "use transpiler",
           -t / "use transpilerGlobally", and falls back to tickify (template
           literals) when not transpiling, just like require()d modules and
           the main script. */
        char *isbabel = strstr(rp.path, "/babel.js");
        /* don't transpile actual babel.js source */
        if ( !(isbabel && isbabel == rp.path + strlen(rp.path) - 9) )
        {
            int is_tickified=0;
            RP_ParseRes res = rp_get_transpiled_cached(rp.path, buffer, rp.stat.st_mtime, &is_tickified);

            if (res.err && res.transpiled)
            {
                int err_line = res.line_num;
                duk_push_string(ctx, res.errmsg ? res.errmsg : "parse error");
                const char *out = duk_get_string(ctx, -1);
                freeParseRes(&res);
                rp_fclose(f);
                free(buffer);
                RP_THROW(ctx, "SyntaxError:\n%s\n    at %s:%d", out, rp.path, err_line);
            }

            if (res.transpiled)
                duk_push_string(ctx, res.transpiled);
            else
                duk_push_string(ctx, buffer);
            freeParseRes(&res);
        }
        else
            duk_push_string(ctx, buffer);
    }

    rp_fclose(f);
    free(buffer);

    if(bfn)
    {
        duk_push_string(ctx, bfn);
        free((char*)bfn);
    }
    else
        duk_push_string(ctx, rp.path);
    duk_compile(ctx, DUK_COMPILE_EVAL);
    duk_call(ctx,0);
    return 0;
}


#include "cityhash.h"
#include "fast_random.h"
#include "murmurhash.h"
#include "hyperloglog.h"
#define HASH_TYPE_CITY64 0
#define HASH_TYPE_CITY   1
#define HASH_TYPE_MURMUR 2
#define HASH_TYPE_BOTH 3


static uint64_t ntoh64(const uint64_t input)
{
    uint64_t rval;
    uint8_t *data = (uint8_t *)&rval;

    data[0] = input >> 56;
    data[1] = input >> 48;
    data[2] = input >> 40;
    data[3] = input >> 32;
    data[4] = input >> 24;
    data[5] = input >> 16;
    data[6] = input >> 8;
    data[7] = input >> 0;

    return rval;
}


static inline void hash_one(duk_context *ctx, duk_idx_t idx, int type, void *map, size_t sz)
{
    duk_size_t insz;
    const char *inbuf;
    void *buf;

    if(map)
    {
        inbuf =(const char *)map;
        insz = (duk_size_t)sz;
    }
    else
        inbuf = REQUIRE_STR_OR_BUF(ctx, idx, &insz, "rampart.utils.hash - input must be a string or buffer");

    switch(type)
    {
        case HASH_TYPE_CITY64:
        {
            uint64 h = ntoh64(CityHash64(inbuf, (size_t)insz));

            buf = duk_push_fixed_buffer(ctx, 8);

            memcpy(buf, &h, 8);
            break;
        }
        case HASH_TYPE_CITY:
        {
            uint128 h = CityHash128(inbuf, (size_t)insz);
            Uint128High64(h) = ntoh64( Uint128High64(h) );
            Uint128Low64(h) = ntoh64( Uint128Low64(h) );

            buf = duk_push_fixed_buffer(ctx, 16);
            memcpy(buf, &(Uint128High64(h)), 8);
            memcpy(buf+8, &(Uint128Low64(h)), 8);
            break;
        }
        case HASH_TYPE_MURMUR:
        {
            uint64_t h = ntoh64(MurmurHash64( (const void *) inbuf, (int) insz));

            buf = duk_push_fixed_buffer(ctx, 8);

            memcpy(buf, &h, 8);
            break;
        }
        case HASH_TYPE_BOTH:
        {
            uint128 h = CityHash128(inbuf, (size_t)insz);
            uint64_t h2 = ntoh64(MurmurHash64( (const void *) inbuf, (int) insz));

            Uint128High64(h) = ntoh64( Uint128High64(h) );
            Uint128Low64(h) = ntoh64( Uint128Low64(h) );
            buf = duk_push_fixed_buffer(ctx, 24);
            memcpy(buf, &(Uint128High64(h)), 8);
            memcpy(buf+8, &(Uint128Low64(h)), 8);
            memcpy(buf+16, &h2, 8);
            break;
        }
    }
}

static duk_ret_t _hash(duk_context *ctx, void *map, size_t sz)
{
    int type=HASH_TYPE_CITY;
    duk_idx_t val_idx=-1, opts_idx=-1;
    int hexconv=1;

    if(duk_is_object(ctx, 0) && !duk_is_array(ctx, 0) && !duk_is_function(ctx, 0))
        opts_idx=0;
    else if (duk_is_object(ctx, 1) && !duk_is_array(ctx, 1) && !duk_is_function(ctx, 1))
        opts_idx=1;

    if(opts_idx > -1)
    {
        const char *type_name=NULL;
        if(duk_get_prop_string(ctx, opts_idx, "type"))
        {
            type_name=REQUIRE_STRING(ctx, -1, "hash() - option 'type' must be a String");
        }
        duk_pop(ctx);
        if(duk_get_prop_string(ctx, opts_idx, "function"))
        {
            type_name=REQUIRE_STRING(ctx, -1, "hash() - option 'function' must be a String");
        }
        duk_pop(ctx);

        if(type_name)
        {
            if(!strcmp(type_name,"city"))
                type=HASH_TYPE_CITY64;
            else if(!strcmp(type_name,"murmur"))
                type=HASH_TYPE_MURMUR;
            else if(!strcmp(type_name,"both"))
                type=HASH_TYPE_BOTH;
            else if(strcmp(type_name,"city128"))
                RP_THROW(ctx, "hash() - unknown value for option 'type' ('%s')", type_name);
            //else is city128
        }

        if(duk_get_prop_string(ctx, opts_idx, "returnBuffer") && duk_get_boolean_default(ctx, -1, 0))
        {
            hexconv=0;
        }
        duk_pop(ctx);
    }

    val_idx = !opts_idx; //0 or 1

    if(map)
        hash_one(ctx, val_idx, type, map, sz);
    else if(duk_is_array(ctx, val_idx))
    {
        duk_uarridx_t i=0, len=duk_get_length(ctx, val_idx);

        duk_push_array(ctx);
        while(i<len)
        {
            duk_get_prop_index(ctx, val_idx, i);
            hash_one(ctx, -1, type, NULL, 0);
            if(hexconv)
                duk_rp_toHex(ctx, -1, 0);
            duk_put_prop_index(ctx, -3, i);
            duk_pop(ctx);
            i++;
        }
        hexconv=0;
    }
    else
        hash_one(ctx, val_idx, type, NULL, 0);

    if(hexconv)
    {
        duk_rp_toHex(ctx, -1, 0);
    }
    return 1;
}

duk_ret_t duk_rp_hash(duk_context *ctx)
{
    return _hash(ctx, NULL, 0);
}

duk_ret_t duk_rp_hash_file(duk_context *ctx)
{
    void *map;
    duk_idx_t val_idx=-1, opts_idx=-1;
    const char *fn;
    struct stat sb;
    int fd;


    if(duk_is_object(ctx, 0) && !duk_is_array(ctx, 0) && !duk_is_function(ctx, 0))
        opts_idx=0;
    else if (duk_is_object(ctx, 1) && !duk_is_array(ctx, 1) && !duk_is_function(ctx, 1))
        opts_idx=1;

    val_idx = !opts_idx;
    fn = REQUIRE_UTF8(ctx, val_idx, "hashFile() - argument (filename) must be a string");

    /* :zip: paths: read+decompress through rp_zip_read; no mmap, no fd. */
    if (rp_has_zip_payload && strncmp(fn, ":zip:", 5) == 0)
    {
        if (rp_zip_init() != 0)
            RP_THROW(ctx, "hashFile() - zip payload init failed for '%s'", fn);
        const char *zname = fn + 5;
        if (*zname == '/') zname++;
        const rp_zip_entry *e = rp_zip_resolve(zname);
        if (!e)
            RP_THROW(ctx, "hashFile() - could not open file '%s' - %s", fn, strerror(ENOENT));
        unsigned char *buf = NULL;
        size_t blen = 0;
        if (rp_zip_read(e, &buf, &blen) != 0)
            RP_THROW(ctx, "hashFile() - could not read file '%s'", fn);
        duk_ret_t ret = _hash(ctx, buf, blen);
        free(buf);
        return ret;
    }

    fd = open(fn, O_RDONLY);
    if (fd == -1)
        RP_THROW(ctx, "hashFile() - could not open file '%s' - %s", fn, strerror(errno));

    if (fstat(fd, &sb) == -1)
    {
        int e = errno;
        close(fd);
        RP_THROW(ctx, "hashFile() - could not get stats of file '%s' - %s", fn, strerror(e));
    }
    if (S_ISDIR(sb.st_mode))
    {
        close(fd);
        RP_THROW(ctx, "hashFile() - could not read file '%s' - %s", fn, strerror(EISDIR));
    }

    /* an empty file cannot be mapped (and needs no mapping) */
    if (sb.st_size > 0)
    {
        map = mmap(NULL, sb.st_size,  PROT_READ, MAP_PRIVATE, fd, 0);
        if (map == MAP_FAILED)
        {
            int e = errno;
            close(fd);
            RP_THROW(ctx, "hashFile() - could not read file '%s' - %s", fn, strerror(e));
        }
    }
    else
        map = (void *)"";
    /* the mapping does not need the descriptor (it was never closed: one
       descriptor leaked per call) */
    close(fd);

    duk_ret_t ret = _hash(ctx, map, sb.st_size);

    if (sb.st_size > 0)
        munmap(map, sb.st_size);

    return ret;
}

/* make sure when we use RAND_ functions, we've seeded at least once */
static int seeded=0;
static void checkseed(duk_context *ctx)
{
    if(!seeded)
    {
        int rd;

        errno=0;
        rd = open("/dev/urandom", O_RDONLY);
        if (rd < 0)
            RP_THROW(ctx, "error opening data from /dev/urandom - '%s'",strerror(errno));
        else
        {
            uint64_t rc;
            ssize_t result = read(rd, &rc, sizeof(uint64_t));
            if (result != sizeof(uint64_t))
                RP_THROW(ctx, "error reading data from /dev/urandom - '%s'",strerror(errno));
            xorRand64Seed(rc);
            close(rd);
        }
        seeded=1;
    }
}

duk_ret_t duk_rp_srand(duk_context *ctx)
{
    if(!duk_is_undefined(ctx,0))
    {
        uint64_t t = (uint64_t) fabs(REQUIRE_NUMBER(ctx, 0, "srand() - first argument must be a number (seed)"));
        xorRand64Seed(t);
        seeded=1;
        return 0;
    }
    seeded=0;
    checkseed(ctx);
    return 0;
}

#define MAX_DOUBLE_INT (double)( ( (int64_t)1 << 53 ) -1 )
#define MIN_DOUBLE_INT ( -1.0 * MAX_DOUBLE_INT )

static double max_double_int = MAX_DOUBLE_INT, min_double_int=MIN_DOUBLE_INT;

duk_ret_t duk_rp_rand(duk_context *ctx)
{
//    uint64_t r;
    double max=1.0, min=0.0;

    if(!duk_is_undefined(ctx,0))
    {
        double t = REQUIRE_NUMBER(ctx, 0, "rand() - first argument must be a number");

        if(duk_is_undefined(ctx,1))
            max=t;
        else
            min=t;
    }

    if(!duk_is_undefined(ctx,1))
        max = REQUIRE_NUMBER(ctx, 1, "rand() - second argument must be a number (max)");

    checkseed(ctx);
//    r=xorRand64();
//    duk_push_number(ctx, (((double)r/(double)UINT64_MAX) * (max - min) + min) );
    duk_push_number(ctx, ((double)randomRange(0,max_double_int)/ (double)max_double_int)  * (max - min) + min );
    return 1;
}


duk_ret_t duk_rp_irand(duk_context *ctx)
{
    int64_t r;
    double max=99.0, min=0.0, count=0.0;
    duk_idx_t func_idx=-1;

    if(!duk_is_undefined(ctx,0) && !duk_is_function(ctx,0))
    {
        double t = REQUIRE_NUMBER(ctx, 0, "irand() - first argument must be a number");

        if(duk_is_undefined(ctx,1) || duk_is_function(ctx,1))
            max=t;
        else
            min=t;
    }

    if(!duk_is_undefined(ctx,1) && !duk_is_function(ctx,1))
        max = REQUIRE_NUMBER(ctx, 1, "irand() - second argument must be a number (max)");

    if (max > max_double_int || max < min_double_int)
        RP_THROW(ctx, "irand() - max must be a value between %g and %g\n", min_double_int, max_double_int);

    if (min > max_double_int || min < min_double_int)
        RP_THROW(ctx, "irand() - min must be a value between %g and %g\n", min_double_int, max_double_int);

    if( min > max)
    {
        double t=max;
        max=min;
        min=t;
    }

    if(duk_is_function(ctx, 2))
        func_idx=2;
    else if(duk_is_function(ctx, 1))
        func_idx=1;
    else if(duk_is_function(ctx, 0))
        func_idx=0;

    checkseed(ctx);

    if(func_idx == -1)
    {
        r=randomRange(min,max);
        duk_push_number(ctx, (double)r );
        return 1;
    }

    // callback function
    while(1)
    {
        duk_dup(ctx, func_idx);
        r=randomRange(min,max);
        duk_push_number(ctx, (double)r );
        duk_push_number(ctx, count++);
        duk_call(ctx,2);
        if(! duk_get_boolean_default(ctx, -1, 1) )
            return 0;
        duk_pop(ctx);
    }

}

/* rand between -1.0 and 1.0 */
#define rrand ( ((double)randomRange(0,max_double_int)/ (double)max_double_int) * 2.0 -1.0);

static double gaussrand(duk_context *ctx, double sigma)
{
   double x, y, r2;
   do
   {
       /* choose x,y in uniform square (-1,-1) to (+1,+1) */
      x=rrand;
      y=rrand;
        /* see if it is in the unit circle */
        r2 = x * x + y * y;
   } while (r2 > 1.0 || r2 == 0);

   /* Box-Muller transform */
   return ((sigma * y * sqrtf (-2.0 * logf (r2) / r2)));
}

static double normrand(duk_context *ctx, double scale)
{
   double t;
   t=gaussrand(ctx, 1.0)/5.0;
   if(t>1.0)       t=1.0;  // truncate for scaling
   else if(t<-1.0) t=-1.0;
   t*=scale;
   return(t);
}

static duk_ret_t duk_gaussrand(duk_context *ctx)
{
    double sigma = 1.0;

    if(!duk_is_undefined(ctx, 0))
        sigma = REQUIRE_NUMBER(ctx, 0, "crypto.gaussrand requires a number (sigma) as it's argument");

    checkseed(ctx);

    duk_push_number(ctx, gaussrand(ctx, sigma));

    return 1;
}

static duk_ret_t duk_normrand(duk_context *ctx)
{
    double scale = 1.0;

    if(!duk_is_undefined(ctx, 0))
        scale = REQUIRE_NUMBER(ctx, 0, "crypto.normrand requires a number (scale) as it's argument");

    checkseed(ctx);

    duk_push_number(ctx, normrand(ctx, scale));

    return 1;
}



#define HLL struct utils_hll_s

HLL {
    unsigned char * buf;
    char *name;
    int refcount;
    pthread_mutex_t lock;
    RPTHR_LOCK *rp_lock;
    duk_context *ctx;
    HLL *next;
};

HLL *hll_list = NULL;

pthread_mutex_t hll_lock;
RPTHR_LOCK *rp_hll_lock=NULL;

#define HLL_MAIN_LOCK RP_MLOCK(rp_hll_lock)
#define HLL_MAIN_UNLOCK RP_MUNLOCK(rp_hll_lock)


#define HLL_LOCK(h) RP_MLOCK((h)->rp_lock)
#define HLL_UNLOCK(h) RP_MUNLOCK((h)->rp_lock)


static inline HLL *newhll(duk_context *ctx, const char *name)
{
    HLL *hll=NULL;
    REMALLOC(hll, sizeof(HLL));
    CALLOC(hll->buf,16384);
    hll->name=strdup(name);
    hll->refcount=1;
    hll->ctx=ctx;

    hll->rp_lock = RP_MINIT(&(hll->lock));
    hll->next=NULL;
    return hll;
}

// updateref +1 or -1 for existing hll only
static HLL *gethll(duk_context *ctx, const char *name, int updateref)
{
    HLL *hll=NULL, *lasthll=NULL;

    HLL_MAIN_LOCK;
    if(!hll_list)
    {
        if(!updateref) //this should not happen ever
            RP_THROW(ctx, "hll() - internal error getting hll list bufer");
        hll=hll_list=newhll(ctx, name);
    }
    else
    {
        // find our named hll, if exists
        hll=hll_list;
        while(hll)
        {
            if(!strcmp(hll->name, name))
                break;
            lasthll=hll;
            hll = hll->next;
        }
        //doesn't exist. Create it.
        if(!hll)
        {
            if(!updateref) //this should not happen ever
                RP_THROW(ctx, "hll() - internal error getting hll bufer");
            hll=newhll(ctx, name);
            lasthll->next=hll;
        }
        else if(updateref)
        {
            // if using a copy from another context, add one to ref count
            if(!updateref && hll->ctx != ctx)
            {
                hll->ctx = ctx;
                updateref=1;
            }
            // if new, or destroy, or copied from another context
            if(updateref)
            {
                hll->refcount += updateref;
                if(!hll->refcount)
                {
                    free(hll->buf);
                    free(hll->name);
                    if(lasthll)
                        lasthll->next = hll->next;
                    else //hll==hll_list: the rest of the list stays
                        hll_list=hll->next;
                    /* its lock goes too (it stayed in the lock list, and
                       on Windows kept its kernel handles) */
                    rp_remove_lock(hll->rp_lock);
                    free(hll);
                    hll=NULL;
                }
            }
        }
    }
    HLL_MAIN_UNLOCK;
    return hll;
}

static duk_ret_t _hll_destroy(duk_context *ctx)
{
    const char *hllname;

    duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("hllname"));
    hllname=duk_get_string(ctx, -1);
    (void)gethll(ctx, hllname, -1);
    return 0;
}

duk_ret_t duk_rp_hll_addfile(duk_context *ctx)
{
    HLL *hll=NULL;
    char delim='\n';
    FILE *f;
    const char *filename="";
    int type=0;
    char *line = NULL;
    size_t len = 0;
    int nread;

    f=getreadfile(ctx, 0, "addFile", filename, type);

    if(!duk_is_undefined(ctx, 1))
    {
        const char *d = REQUIRE_STRING(ctx, 1, "addfile - second argument must be a string (first char is delimiter)");
        delim=*d;
    }

    duk_push_this(ctx);
    duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("hllbuf"));
    hll = (HLL *) duk_get_pointer(ctx, -1);

    if(!hll)
        RP_THROW(ctx, "hll - could not retrieve buffer");

    while(1)
    {
        errno = 0;
        nread = getdelim(&line, &len, delim, f);
        if (errno)
        {
            free(line);
            duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("filename"));
            RP_THROW(ctx, "addFile(): error reading file %s: %s", duk_get_string(ctx, -1), strerror(errno));
        }

        if (nread == -1)
            break;
        else
        {
            if(line[nread-1]==delim)
                nread--;
            HLL_LOCK(hll);
            addHLL16K(hll->buf, CityHash64(line,(size_t)nread) );
            HLL_UNLOCK(hll);
            // just looking:
            //addHLL16K(hll->buf, MurmurHash64( (const void *) line, (int) nread) );
        }
    }

    free(line);

    if(type == RTYPE_FILE)
        rp_fclose(f);

    duk_push_this(ctx);
    return 1;

}
duk_ret_t duk_rp_hll_getbuffer(duk_context *ctx)
{
    HLL *hll=NULL;
    void *buf;

    duk_push_this(ctx);
    duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("hllbuf"));
    hll = (HLL *) duk_get_pointer(ctx, -1);

    buf=duk_push_fixed_buffer(ctx, 16384);
    memcpy(buf, hll->buf, 16384);
    return 1;
}

duk_ret_t duk_rp_hll_add(duk_context *ctx)
{
    duk_size_t sz;
    const char *in;
    HLL *hll=NULL;

    duk_push_this(ctx);
    duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("hllbuf"));
    hll = (HLL *) duk_get_pointer(ctx, -1);

    if(duk_is_array(ctx, 0))
    {
        duk_uarridx_t i=0, len=duk_get_length(ctx, 0);

        while(i<len)
        {
            duk_get_prop_index(ctx, 0, i);
            in = REQUIRE_STR_OR_BUF(ctx, -1, &sz, "hll.add() - input must be a buffer, string or an array of strings/buffers");
            HLL_LOCK(hll);
            addHLL16K(hll->buf, CityHash64(in,(size_t)sz) );
            HLL_UNLOCK(hll);
            duk_pop(ctx);
            i++;
        }
    }
    else
    {
        in = REQUIRE_STR_OR_BUF(ctx, 0, &sz, "hll.add() - input must be a buffer, string or an array of strings/buffers");
        HLL_LOCK(hll);
        addHLL16K(hll->buf, CityHash64(in,(size_t)sz) );
        HLL_UNLOCK(hll);
    }

    duk_push_this(ctx);
    return 1;
}

duk_ret_t duk_rp_hll_count(duk_context *ctx)
{
    HLL *hll=NULL;
    double c;

    duk_push_this(ctx);
    duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("hllbuf"));
    hll = (HLL *) duk_get_pointer(ctx, -1);
    HLL_LOCK(hll);
    c=(double)countHLL16k(hll->buf);
    HLL_UNLOCK(hll);
    duk_push_int(ctx, (int)c);
    return 1;
}

//assumes stack starts with the hlls to merge, up to top
static void _merge(duk_context *ctx, duk_idx_t cur, duk_idx_t top, HLL *hll)
{
    HLL *hll2=NULL;

    while (cur<top)
    {
        if(!duk_is_object(ctx, cur) || !duk_get_prop_string(ctx, cur, DUK_HIDDEN_SYMBOL("hllbuf")) )
            RP_THROW(ctx, "hll.merge() - argument must be another hll object");

        hll2 = (HLL *)duk_get_pointer(ctx, -1);
        duk_pop(ctx);
        HLL_LOCK(hll);
        if(hll!=hll2)
            HLL_LOCK(hll2);

        mergeHLL16K(hll->buf, hll->buf, hll2->buf);
        if(hll!=hll2)
            HLL_UNLOCK(hll2);
        HLL_UNLOCK(hll);
        cur++;
    }
}

duk_ret_t duk_rp_hll_merge(duk_context *ctx)
{
    HLL *hll=NULL;
    duk_idx_t top;

    top=duk_get_top(ctx);
    duk_push_this(ctx);

    duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("hllbuf"));
    hll = (HLL *) duk_get_pointer(ctx, -1);
    duk_pop(ctx);

    _merge(ctx, 0, top, hll);

//    duk_pull(ctx, top);//this
    return 1;
}

duk_ret_t duk_rp_hll_constructor(duk_context *ctx)
{
    const char *hllname;
    HLL *hll=NULL;
    duk_idx_t top;

    if (!duk_is_constructor_call(ctx))
        RP_THROW(ctx, "rampart.utils.hll is a constructor (must be called with 'new rampart.utils.hll()')");

    hllname=REQUIRE_STRING(ctx, 0, "hll() - first argument must be a string (name of the hll)");

    hll=gethll(ctx, hllname, 1);

    duk_push_this(ctx);
    duk_push_pointer(ctx, (void*)hll);
    duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("hllbuf"));
    duk_push_string(ctx, hllname);
    duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("hllname"));
    duk_push_c_function(ctx, _hll_destroy, 1);
    duk_set_finalizer(ctx, -2);
    duk_pop(ctx);

    if(duk_is_buffer_data(ctx, 1))
    {
        duk_size_t sz;
        void *buf = duk_get_buffer_data(ctx, 1, &sz);
        if(sz !=16384)
            RP_THROW(ctx, "new hll(): error - buffer must be 16384 bytes in length");
        memcpy(hll->buf, buf, (size_t)sz);
        duk_remove(ctx, 1);
    }

    top=duk_get_top(ctx);

    if(top>1)
        _merge(ctx, 1, top, hll);

    return 0;
}

static duk_ret_t _proxyget(duk_context *ctx, int load)
{
    const char *key = duk_get_string(ctx,1);  //the property we are trying to retrieve
    char *global_key = NULL, *s;
    const char *errstr=NULL;
    int freeme=0;

    if(duk_get_prop_string(ctx, 0, key) ) //see if it already exists
        goto success_exists;

    duk_pop(ctx);

    if( load )
    {
        // test for illegal chars for variable name, replace with '_'
        if(strchr(key,'-') != NULL || strchr(key,'.') != NULL )
        {
            global_key=strdup(key);
            s=global_key;

            while(*s)
            {
                if(*s == '.' || *s=='-')
                    *s='_';
                s++;
            }
            freeme=1;
        }
        else
            global_key=(char*)key;
    }

    /* use the is_server method of getting errors from module loading */
    const char *modname = duk_push_sprintf(ctx, "rampart-%s",key);
    int ret = duk_rp_resolve(ctx, modname);
    if(ret==-1)
        goto not_success;
    else if(ret)
        goto success;
    duk_pop_2(ctx); //name and undefined

    ret = duk_rp_resolve(ctx, key);
    if(ret==-1)
        goto not_success;
    else if(ret)
        goto success;
    duk_pop(ctx); //undefined

    if(load)
    {
        duk_pop(ctx);

        // try lowercase, but only for rampart-*
        char *key_lower=strdup(key);

        s=key_lower;
        //while(*s) *(s++)=tolower(*s); --compiler warning
        for(; *s; *s=tolower(*s),s++);

        ret = duk_rp_resolve(ctx, key_lower);
        if(ret==-1)
        {
            free(key_lower);
            goto not_success;
        }
        else if(ret)
        {
            free(key_lower);
            goto success;
        }

        modname = duk_push_sprintf(ctx, "rampart-%s",key_lower);
        free(key_lower);

        ret = duk_rp_resolve(ctx, modname);
        if(ret==1)
            goto success;
        //else not found(0) or compile error (-1) goto not_success
    }

    not_success:

    if(freeme) free(global_key);

    if(!ret)
         RP_THROW(ctx, "error loading module 'rampart-%s' or '%s':\n%s", key, key, errstr);
    else
        (void)duk_throw(ctx);
        // return

    success:

    duk_get_prop_string(ctx,-1,"exports");
    // copy to actual object
    duk_dup(ctx, -1);
    duk_put_prop_string(ctx, 0, key);

    // if load.key, make global.key=require('[rampart-]key')
    if(load)
    {
        duk_dup(ctx, -1);
        duk_put_global_string(ctx, (const char*)global_key);
    }

    if(freeme) free(global_key);

    success_exists:

    return 1;
}

static duk_ret_t proxyget(duk_context *ctx)
{
    return _proxyget(ctx, 0);
}

static duk_ret_t proxyload(duk_context *ctx)
{
    return _proxyget(ctx, 1);
}

char *rp_ca_bundle=NULL;

static char *ca_bundle_locs[]={
    "/etc/ssl/certs/ca-certificates.crt",
    "/etc/pki/tls/certs/ca-bundle.crt",
    "/usr/share/ssl/certs/ca-bundle.crt",
#ifdef __CYGWIN__
    "/usr/ssl/certs/ca-bundle.crt",
#endif
    "/usr/local/share/certs/ca-root-nss.crt",
    "/etc/ssl/cert.pem",
    NULL
};


static void find_bundle()
{
    char **cur=ca_bundle_locs;

    // if the default is there, all is good
    //if(rp_access(CURL_CA_BUNDLE, R_OK)== 0)
    //    return;

    //else if we find one somewhere else, set char *ca_bundle to it
    while(*cur)
    {
        if (rp_access(*cur, R_OK) == 0)
        {
            rp_ca_bundle=*cur;
            return;
        }
        cur++;
    }

#if defined(__CYGWIN__) || defined(_WIN32)
    /* When the bundled msys-2.0.dll is relocated, the Cygwin root
       changes and the standard CA bundle paths above won't resolve.
       Look for a CA bundle installed alongside rampart as a fallback. */
    {
        static char local_bundle[PATH_MAX];
        snprintf(local_bundle, sizeof(local_bundle), "%s/etc/ca-bundle.crt", rampart_dir);
        if (rp_access(local_bundle, R_OK) == 0)
            rp_ca_bundle = local_bundle;
    }
#endif
#ifdef _WIN32
    /* native Windows: the trusted roots of the Windows certificate store */
    if (!rp_ca_bundle)
        rp_ca_bundle = (char *)rpc_windows_ca_bundle();
#endif
}

char *ttod(char *s, char *e, double *px, double *py, char *op);

static duk_ret_t str_to_num(duk_context *ctx)
{
    const char *str = REQUIRE_STRING(ctx, 0, "Sql.stringToNumber: first argument must be a string (number to convert)");
    duk_bool_t retObj=0;
    double max=0, min=0;
    char op[2], *ret;

    if(!duk_is_undefined(ctx, 1))
        retObj = REQUIRE_BOOL(ctx, 1, "Sql.stringToNumber: second argument must be a Boolean (return object)");

    ret = ttod((char*)str, (char*)(str+strlen(str)), &min, &max, op);
    op[1]='\0';

    if(ret == str)
        duk_push_nan(ctx);
    else if (retObj)
    {
        double min2;
        char *ret2 = NULL;

        duk_push_object(ctx);
        duk_push_number(ctx, min);
        duk_put_prop_string(ctx, -2, "value");

        if(*op!='=' && strlen(ret))
            ret2=ttod(ret, ret+strlen(ret), &min2, &max, op);


        if(ret2 && ret2 != ret)
        {

            if(min2 > min)
                max=min2;
            else
            {
                max=min;
                min=min2;
            }

            duk_push_number(ctx, min);
            duk_put_prop_string(ctx, -2, "min");
            duk_push_number(ctx, max);
            duk_put_prop_string(ctx, -2, "max");
            duk_push_string(ctx, ret2);
            duk_put_prop_string(ctx, -2, "rem");
        }
        else
        {
            // work around if remaining and using less than, greater than
            // it improperly returns '=' -- should fix in npm
            if(strlen(ret) && *op=='=')
                (void)ttod((char*)str, ret, &min, &max, op);

            duk_push_string(ctx, op);
            duk_put_prop_string(ctx, -2, "op");
            duk_push_string(ctx, ret);
            duk_put_prop_string(ctx, -2, "rem");
        }
    }
    else
        duk_push_number(ctx, min);

    return 1;
}

// a test for "%m/%d/%y%n" failing to match space (linux)
static int strptime_fmt_n_does_not_match=0;

/* rampart.utils.getScopeVars([varname])
 *
 * No arguments:  return { local: {...}, closure: {...}, global: {...} }
 *   with: included only if a 'with' scope exists.
 *
 * String argument:  look up that variable by name across all scopes,
 *   return { value: <val>, scope: "local"|"closure"|"with"|"global" }
 *   or undefined if not found.
 *
 * Stack level -2 from the C wrapper = the JS function that called us.
 */
/* collapse(): merge all scopes into one flat object.
 * Applied outermost-first so inner scopes shadow outer ones:
 * global -> with -> closure -> local
 */
static duk_ret_t duk_rp_scope_collapse(duk_context *ctx)
{
    static const char *scope_order[] = {"global", "with", "closure", "local"};
    int i;
    duk_idx_t this_idx, res_idx;

    duk_push_this(ctx);
    this_idx = duk_get_top_index(ctx);
    duk_push_bare_object(ctx);
    res_idx = duk_get_top_index(ctx);

    for (i = 0; i < 4; i++) {
        if (duk_get_prop_string(ctx, this_idx, scope_order[i]) && duk_is_object(ctx, -1)) {
            duk_enum(ctx, -1, DUK_ENUM_OWN_PROPERTIES_ONLY | DUK_ENUM_NO_PROXY_BEHAVIOR);
            while (duk_next(ctx, -1, 1 /*get_value*/)) {
                duk_put_prop(ctx, res_idx); /* pops key+value */
            }
            duk_pop(ctx); /* pop enum */
        }
        duk_pop(ctx); /* pop scope object or undefined */
    }

    return 1; /* result object on top */
}

static duk_ret_t duk_rp_get_scope_vars_wrapper(duk_context *ctx)
{
    if (!duk_is_undefined(ctx, 0)) {
        /* Single variable lookup */
        const char *varname = REQUIRE_STRING(ctx, 0,
            "rampart.utils.getScopeVars - first argument must be a String (variable name) or undefined");
        duk_rp_get_scope_vars(ctx, -2, 0 /* ignored */, varname);
        return 1;
    }

    /* Return all scopes as { local: {...}, closure: {...}, ... } */
    duk_push_bare_object(ctx);

    duk_rp_get_scope_vars(ctx, -2, DUK_SCOPE_LOCAL, NULL);
    duk_put_prop_string(ctx, -2, "local");

    duk_rp_get_scope_vars(ctx, -2, DUK_SCOPE_CLOSURE, NULL);
    duk_put_prop_string(ctx, -2, "closure");

    duk_rp_get_scope_vars(ctx, -2, DUK_SCOPE_WITH, NULL);
    if (duk_is_undefined(ctx, -1)) {
        duk_pop(ctx); /* no with scope, omit key */
    } else {
        duk_put_prop_string(ctx, -2, "with");
    }

    duk_rp_get_scope_vars(ctx, -2, DUK_SCOPE_GLOBAL, NULL);
    duk_put_prop_string(ctx, -2, "global");

    /* Attach collapse() method */
    duk_push_c_function(ctx, duk_rp_scope_collapse, 0);
    duk_put_prop_string(ctx, -2, "collapse");

    return 1;
}

/* rampart.localize(obj [, arrayOrBool [, bool]])
 *
 * Copy enumerable own properties of 'obj' into the calling JS function's
 * local scope.  Names that are not declared with 'var' in that function
 * become accessible as if they were local variables.
 *
 * By default, throws a TypeError if a property name conflicts with a
 * local variable declaration (var).  Pass true to silently skip conflicts.
 *
 * Forms:
 *   rampart.localize(obj)                  - all keys, throw on conflict
 *   rampart.localize(obj, true)            - all keys, ignore conflicts
 *   rampart.localize(obj, ["keys"])        - filtered, throw on conflict
 *   rampart.localize(obj, ["keys"], true)  - filtered, ignore conflicts
 */
static duk_ret_t duk_rp_localize_wrapper(duk_context *ctx)
{
    duk_bool_t ignore_conflicts = 0;

    REQUIRE_OBJECT(ctx, 0, "rampart.localize - first argument must be an Object");

    if (duk_is_boolean(ctx, 1)) {
        ignore_conflicts = duk_get_boolean(ctx, 1);
    } else if (duk_is_array(ctx, 1) && duk_is_boolean(ctx, 2)) {
        ignore_conflicts = duk_get_boolean(ctx, 2);
    }

    duk_rp_localize(ctx, -2, 0, 1, ignore_conflicts);
    return 0;
}

/* Forward declarations — definitions live in the included
   fs-extras.c (printf.c-style include further down). */
static void rp_fs_extras_register(duk_context *ctx);
static void rp_fs_extras_attach_fh_methods(duk_context *ctx);

void duk_rampart_init(duk_context *ctx)
{
    struct tm tst={0}, *tst_p=&tst;
    time_t tst_t;
    strptime("2000-01-01 00:00:00", "%Y-%m-%d %H:%M:%S", tst_p);
    tst_t=timegm(tst_p);
    memset(tst_p,0,sizeof(struct tm));
    tst_p = localtime_r(&tst_t, tst_p);
    system_standard_time_offset=tst_p->tm_gmtoff;

    memset(tst_p,0,sizeof(struct tm));
    strptime("01/01/2024 ", "%m/%d/%y%n", tst_p);
    if(tst_p->tm_year==120)
        strptime_fmt_n_does_not_match=1;

    find_bundle();

    if (!duk_get_global_string(ctx, "rampart"))
    {
        duk_pop(ctx);
        duk_push_object(ctx);
    }

    if (!duk_get_prop_string(ctx, -1, "utils"))
    {
        duk_pop(ctx);
        duk_push_object(ctx); //new utils object
    }

    /* populate utils object with functions */


    // use -- shortcut for require via proxy
    duk_push_object(ctx); // target object
    duk_dup(ctx, -1); // dupe for load below to share backing object
    duk_push_object(ctx); //proxy obj handler
    duk_push_c_function(ctx, proxyget, 2);
    duk_put_prop_string(ctx, -2, "get");
    duk_push_proxy(ctx, 0);
    duk_put_prop_string(ctx, -3, "use"); // dupe object is -2, utils is -3

    // load - same as use but also saves in global namespace
    //duk_push_object(ctx); -- uses duped object from above
    duk_push_object(ctx);
    duk_push_c_function(ctx, proxyload, 2);
    duk_put_prop_string(ctx, -2, "get");
    duk_push_proxy(ctx, 0);
    duk_put_prop_string(ctx, -2, "load");

    // hll
    duk_push_c_function(ctx, duk_rp_hll_constructor, DUK_VARARGS);
    duk_push_object(ctx);
    duk_push_c_function(ctx, duk_rp_hll_add, 1);
    duk_put_prop_string(ctx, -2, "add");
    duk_push_c_function(ctx, duk_rp_hll_addfile, 2);
    duk_put_prop_string(ctx, -2, "addFile");
    duk_push_c_function(ctx, duk_rp_hll_getbuffer, 0);
    duk_put_prop_string(ctx, -2, "getBuffer");
    duk_push_c_function(ctx, duk_rp_hll_count, 0);
    duk_put_prop_string(ctx, -2, "count");
    duk_push_c_function(ctx, duk_rp_hll_merge, DUK_VARARGS);
    duk_put_prop_string(ctx, -2, "merge");
    duk_put_prop_string(ctx, -2, "prototype");
    duk_put_prop_string(ctx, -2, "hll");

    if(!rp_hll_lock)
        rp_hll_lock=RP_MINIT(&hll_lock);
    // end hll


    duk_push_c_function(ctx, duk_rp_srand, 1);
    duk_put_prop_string(ctx, -2, "srand");
    duk_push_c_function(ctx, duk_rp_rand, 2);
    duk_put_prop_string(ctx, -2, "rand");
    duk_push_c_function(ctx, duk_rp_irand, 3);
    duk_put_prop_string(ctx, -2, "irand");
    duk_push_c_function(ctx, duk_gaussrand,  1);
    duk_put_prop_string(ctx, -2, "gaussrand");
    duk_push_c_function(ctx, duk_normrand,  1);
    duk_put_prop_string(ctx, -2, "normrand");
    duk_push_c_function(ctx, duk_rp_hash, 2);
    duk_put_prop_string(ctx, -2, "hash");
    duk_push_c_function(ctx, duk_rp_hash_file, 2);
    duk_put_prop_string(ctx, -2, "hashFile");
    duk_push_c_function(ctx, duk_rp_hexify, 2);
    duk_put_prop_string(ctx, -2, "hexify");
    duk_push_c_function(ctx, duk_rp_dehexify, 2);
    duk_put_prop_string(ctx, -2, "dehexify");
    duk_push_c_function(ctx, duk_rp_strToBuf, 2);
    duk_put_prop_string(ctx, -2, "stringToBuffer");
    duk_push_c_function(ctx, duk_rp_bufToStr, 2);
    duk_put_prop_string(ctx, -2, "bufferToString");
    duk_push_c_function(ctx, duk_rp_to_utf8, 2);
    duk_put_prop_string(ctx, -2, "toUtf8");
    duk_push_c_function(ctx, duk_rp_detect_charset, 2);
    duk_put_prop_string(ctx, -2, "detectCharset");
    duk_push_c_function(ctx, duk_rp_object2q, 2);
    duk_put_prop_string(ctx, -2, "objectToQuery");
    duk_push_c_function(ctx, duk_rp_query2o, 1);
    duk_put_prop_string(ctx, -2, "queryToObject");
    duk_push_c_function(ctx, duk_rp_read_file, DUK_VARARGS);
    duk_put_prop_string(ctx, -2, "readFile");
    /* Only expose payload* when an SFX zip is actually present.  Callers
       can feature-detect with `if (rampart.utils.payloadList) ...` */
    if (rp_has_zip_payload)
    {
        duk_push_c_function(ctx, duk_rp_payload_list, 0);
        duk_put_prop_string(ctx, -2, "payloadList");
        duk_push_c_function(ctx, duk_rp_payload_get, 1);
        duk_put_prop_string(ctx, -2, "payloadGet");
        duk_push_c_function(ctx, duk_rp_payload_extract, 2);
        duk_put_prop_string(ctx, -2, "payloadExtract");
        duk_push_c_function(ctx, duk_rp_payload_offset, 0);
        duk_put_prop_string(ctx, -2, "payloadOffset");
    }
    /* Generic zip utilities -- always available, work on any zip on disk. */
    duk_push_c_function(ctx, duk_rp_zip_list, 1);
    duk_put_prop_string(ctx, -2, "zipList");
    duk_push_c_function(ctx, duk_rp_zip_get, 2);
    duk_put_prop_string(ctx, -2, "zipGet");
    duk_push_c_function(ctx, duk_rp_zip_extract, 3);
    duk_put_prop_string(ctx, -2, "zipExtract");
    duk_push_c_function(ctx, duk_rp_readline, 2);
    duk_put_prop_string(ctx, -2, "readLine");
//    duk_push_c_function(ctx, duk_rp_readln, 1);
//    duk_put_prop_string(ctx, -2, "readln");
    duk_push_c_function(ctx, duk_rp_stat, 2);
    duk_put_prop_string(ctx, -2, "stat");
    duk_push_c_function(ctx, duk_rp_lstat, 2);
    duk_put_prop_string(ctx, -2, "lstat");
    duk_push_c_function(ctx, duk_rp_trim, 1);
    duk_put_prop_string(ctx, -2, "trim");
    duk_push_c_function(ctx, duk_rp_setenv, 3);
    duk_put_prop_string(ctx, -2, "setenv");
    duk_push_c_function(ctx, duk_rp_getenv, 1);
    duk_put_prop_string(ctx, -2, "getenv");
    duk_push_c_function(ctx, duk_rp_unsetenv, 1);
    duk_put_prop_string(ctx, -2, "unsetenv");
    duk_push_c_function(ctx, duk_rp_minify, 1);
    duk_put_prop_string(ctx, -2, "minify");
    duk_push_c_function(ctx, duk_rp_exec_raw, 1);
    duk_put_prop_string(ctx, -2, "execRaw");
    duk_push_c_function(ctx, duk_rp_exec, DUK_VARARGS);
    duk_put_prop_string(ctx, -2, "exec");
    duk_push_c_function(ctx, duk_rp_shell, 2);
    duk_put_prop_string(ctx, -2, "shell");
    duk_push_c_function(ctx, duk_rp_kill, 3);
    duk_put_prop_string(ctx, -2, "kill");
    duk_push_c_function(ctx, duk_rp_checkproc, DUK_VARARGS);
    duk_put_prop_string(ctx, -2, "checkProc");
    duk_push_c_function(ctx, duk_rp_mkdir, 2);
    duk_put_prop_string(ctx, -2, "mkdir");
    duk_push_c_function(ctx, duk_rp_mkdir, 2);
    duk_put_prop_string(ctx, -2, "mkDir");
    duk_push_c_function(ctx, duk_rp_rmdir, 2);
    duk_put_prop_string(ctx, -2, "rmdir");
    duk_push_c_function(ctx, duk_rp_rmdir, 2);
    duk_put_prop_string(ctx, -2, "rmDir");
    duk_push_c_function(ctx, duk_rp_chdir, 1);
    duk_put_prop_string(ctx, -2, "chdir");
    duk_push_c_function(ctx, duk_rp_chdir, 1);
    duk_put_prop_string(ctx, -2, "chDir");
    duk_push_c_function(ctx, duk_rp_getcwd, 0);
    duk_put_prop_string(ctx, -2, "getcwd");
    duk_push_c_function(ctx, duk_rp_getcwd, 0);
    duk_put_prop_string(ctx, -2, "getCwd");
    duk_push_c_function(ctx, duk_rp_readdir, 2);
    duk_put_prop_string(ctx, -2, "readdir");
    duk_push_c_function(ctx, duk_rp_readdir, 2);
    duk_put_prop_string(ctx, -2, "readDir");
    duk_push_c_function(ctx, duk_rp_copy_file, 4);
    duk_put_prop_string(ctx, -2, "copyFile");
    duk_push_c_function(ctx, duk_rp_realpath, 1);
    duk_put_prop_string(ctx, -2, "realPath");
    duk_push_c_function(ctx, duk_rp_delete, 1);
    duk_put_prop_string(ctx, -2, "rmFile");
    duk_push_c_function(ctx, duk_rp_link, 3);
    duk_put_prop_string(ctx, -2, "link");
    duk_push_c_function(ctx, duk_rp_symlink, 3);
    duk_put_prop_string(ctx, -2, "symlink");
    duk_push_c_function(ctx, duk_rp_chmod, 2);
    duk_put_prop_string(ctx, -2, "chmod");
    duk_push_c_function(ctx, duk_rp_touch, 1);
    duk_put_prop_string(ctx, -2, "touch");
    duk_push_c_function(ctx, duk_rp_rename, 2);
    duk_put_prop_string(ctx, -2, "rename");
    duk_push_c_function(ctx, duk_rp_chown, 4);
    duk_put_prop_string(ctx, -2, "chown");
    duk_push_c_function(ctx, duk_rp_nsleep, 1);
    duk_put_prop_string(ctx, -2, "sleep");
    duk_push_c_function(ctx, str_to_num, 2);
    duk_put_prop_string(ctx, -2, "stringToNumber");
    duk_push_c_function(ctx, duk_rp_get_scope_vars_wrapper, 1);
    duk_put_prop_string(ctx, -2, "getScopeVars");

    /* Additional fs primitives — readLink, truncate, statVfs,
       writeFile, appendFile, exists, tmpDir, homeDir, mkdTemp (+
       Phase 2-4 additions as those land). */
    rp_fs_extras_register(ctx);

    /* all above are rampart.utils.xyz() functions*/
    duk_put_prop_string(ctx, -2, "utils");

    /* globalize is rampart.globalize() */
    duk_push_c_function(ctx, duk_rp_globalize,2);
    duk_put_prop_string(ctx, -2, "globalize");

    duk_push_c_function(ctx, duk_rp_localize_wrapper, 3);
    duk_put_prop_string(ctx, -2, "localize");

    duk_push_c_function(ctx, include_js, 1);
    duk_put_prop_string(ctx, -2, "include");

    duk_put_global_string(ctx, "rampart");
}




void duk_misc_init(duk_context *ctx)
{
    duk_rampart_init(ctx);
    //duk_process_init(ctx);
}

/************  PRINT/READ/WRITE FUNCTIONS ***************/

/* Recombine CESU-8 surrogate-pair sextets (ED A0-AF 80-BF ED B0-BF
   80-BF) in src[0..len) into standard 4-byte UTF-8 codepoints.
   Duktape stores astral-plane characters this way internally, so any
   duk_get_(l)string of such a string yields CESU-8, which is invalid
   UTF-8 for downstream consumers (SQL storage, fulltext word parsing,
   HTTP bodies, terminals).  Duktape master fixed this by switching to
   WTF-8 internally (svaarala/duktape#2447, unreleased 3.0); this is
   the same recombination applied at the boundary.
   Length-based and safe for embedded NULs.  Returns NULL when src
   contains no surrogate pairs -- the overwhelmingly common case;
   caller keeps using src -- else a malloc'd converted copy, always
   nul-terminated and never longer than src (*outLen set when
   non-NULL).  Lone surrogates and all other bytes copy through
   unchanged.
   Bit math per
   https://github.com/svaarala/duktape-wiki/pull/137/commits/3e653e3e45be930924cd4167788b1f65b414a2ac
   -- adding 1 to in[1] adds the 0x10000 subtracted for UTF-16. */

#define RP_IS_CESU8_PAIR(in) (       \
       (in)[0] == 0xED               \
    && ((in)[1] & 0xF0) == 0xA0      \
    && ((in)[2] & 0xC0) == 0x80      \
    && (in)[3] == 0xED               \
    && ((in)[4] & 0xF0) == 0xB0      \
    && ((in)[5] & 0xC0) == 0x80 )

char *duk_rp_cesu8_to_utf8(const char *src, size_t len, size_t *outLen)
{
    const unsigned char *in = (const unsigned char *)src,
                        *end = in + len, *scan;
    unsigned char *out, *buf = NULL;

    /* fast path: find the first actual surrogate pair, or bail.
       (0xED also leads valid UTF-8 for U+D000-U+D7FF, e.g. some
       Hangul, so finding the byte alone is not enough.) */
    scan = len >= 6 ? memchr(in, 0xED, len - 5) : NULL;
    while (scan && !RP_IS_CESU8_PAIR(scan))
    {
        scan++;
        scan = (size_t)(end - scan) >= 6
               ? memchr(scan, 0xED, (size_t)(end - scan) - 5) : NULL;
    }
    if (!scan)
        return NULL;

    REMALLOC(buf, len + 1);
    memcpy(buf, in, (size_t)(scan - in));
    out = buf + (scan - in);
    in = scan;
    while (in < end) {
        if ((size_t)(end - in) >= 6 && RP_IS_CESU8_PAIR(in))
        {
          out[0] = 0xF0 | ((in[1]+1) & 0x1C) >> 2;
          out[1] = 0x80 | ((in[1]+1) & 0x03) << 4 | (in[2] & 0x3C) >> 2;
          out[2] = 0x80 | (in[2] & 0x03) << 4 | (in[4] & 0x0F);
          out[3] = in[5];
          in += 6; out += 4;
        } else {
          *out++ = *in++;
        }
    }
    *out = '\0';
    if (outLen)
        *outLen = (size_t)(out - buf);
    return (char *)buf;
}

/* Historical nul-terminated form: always returns a malloc'd copy,
   converted if needed.  Prefer duk_rp_cesu8_to_utf8() (zero-copy when
   there is nothing to convert) in new code. */
char *to_utf8(const char *in_str)
{
    size_t len = strlen(in_str);
    char *ret = duk_rp_cesu8_to_utf8(in_str, len, NULL);

    if (!ret)
    {
        char *buf = NULL;
        REMALLOC(buf, len + 1);
        memcpy(buf, in_str, len + 1);
        ret = buf;
    }
    return ret;
}

#define TO_UTF8(s) ({\
    char *ret=NULL;\
    if(s){\
        if(strchr(s,0xED)) {\
            ret=to_utf8(s);\
            REMALLOC(free_ptr, ++nfree * sizeof(char *) );\
            free_ptr[nfree-1]=ret;\
        } else ret=(char*)s;\
    }\
    ret;\
})

#define FREE_PTRS do{\
    int i=0;\
    for(;i<nfree;i++) free(free_ptr[i]);\
    free(free_ptr);\
} while (0)

#define PF_REQUIRE_STRING(ctx,idx, ...) ({\
    duk_idx_t i=(idx);\
    if(!duk_is_string((ctx),i)) {\
        if(lock_p) RP_PTUNLOCK(lock_p);\
        RP_THROW(ctx, __VA_ARGS__);\
    }\
    const char *r=duk_get_string((ctx),i);\
    r=TO_UTF8(r);\
    r;\
})

#define PF_REQUIRE_LSTRING(ctx,idx,len) ({\
    duk_idx_t i=(idx);\
    if(!duk_is_string((ctx),i)) {\
        if(lock_p) RP_PTUNLOCK(lock_p);\
        RP_THROW(ctx, "string required at format string argument %d",i);\
    }\
    const char *s=duk_get_lstring((ctx),i,(len));\
    const char *r=TO_UTF8(s);\
    if(r != s) *(len) = strlen(r);\
    r;\
})

#define PF_REQUIRE_BUF_OR_STRING(ctx,idx,len) ({\
    duk_idx_t i=(idx);\
    const char *s=NULL, *r=NULL;\
    if(duk_is_buffer_data((ctx), i)){\
        s=(const char *)duk_get_buffer_data((ctx),i,(len));\
        r=s;\
    } else if(duk_is_string((ctx),i)){\
        s=duk_get_lstring((ctx),i,(len));\
        r=TO_UTF8(s);\
    } else {\
        if(lock_p) RP_PTUNLOCK(lock_p);\
        RP_THROW(ctx, "string or buffer required at format string argument %d",i);\
    }\
    if(r != s) *(len) = strlen(r);\
    r;\
})

#define PF_REQUIRE_INT(ctx,idx) ({\
    duk_idx_t i=(idx);\
    if(!duk_is_number((ctx),i)) {\
        if(lock_p) RP_PTUNLOCK(lock_p);\
        RP_THROW(ctx, "number required at format string argument %d",i);\
    }\
    int r=duk_get_int((ctx),i);\
    r;\
})


#define PF_REQUIRE_NUMBER(ctx,idx) ({\
    duk_idx_t i=(idx);\
    if(!duk_is_number((ctx),i)) {\
        if(lock_p) RP_PTUNLOCK(lock_p);\
        RP_THROW(ctx, "number required at format string argument %d",i);\
    }\
    double r=duk_get_number((ctx),i);\
    r;\
})

#define PF_REQUIRE_BUFFER_DATA(ctx,idx,sz) ({\
    duk_idx_t i=(idx);\
    if(!duk_is_buffer_data((ctx),i)) {\
        if(lock_p) RP_PTUNLOCK(lock_p);\
        RP_THROW(ctx, "buffer required at format string argument %d",i);\
    }\
    void *r=duk_get_buffer_data((ctx),i,(sz));\
    r;\
})

#define PF_THROW(ctx,...) do {\
    duk_push_error_object(ctx, DUK_ERR_ERROR, __VA_ARGS__);\
    if(lock_p) RP_PTUNLOCK(lock_p);\
    (void) duk_throw(ctx);\
} while(0)

#include "printf.c"

/* Formatting can run JS and throw (toJSON, getters, bad base64, a missing
   argument), so it runs under duk_safe_call: the caller then releases its
   locks and buffers before rethrowing.  Stack indexes are unchanged inside;
   the top nargs values are consumed, and the error is left on the stack when
   it returns non-zero. */
typedef struct {
    out_fct_type out;
    void *buffer;
    duk_idx_t fidx;
    int ret;
    size_t maxlen;
} pf_args;

static duk_ret_t pf_safe(duk_context *ctx, void *udata)
{
    pf_args *a = (pf_args *)udata;
    a->ret = rp_printf(a->out, (char *)a->buffer, a->maxlen, ctx, a->fidx, NULL);
    return 0;
}

static int pf_call(duk_context *ctx, pf_args *a, duk_idx_t nargs)
{
    int rc = duk_safe_call(ctx, pf_safe, a, nargs, 1);
    if (rc == DUK_EXEC_SUCCESS)
        duk_pop(ctx);
    return rc;
}

/* First pass: no output, but runs the JS (toJSON, toString), replaces those
   arguments with their strings and reports any format error, so the writing
   pass needs no JS and no copy of a large string.  Returns the output size. */
static int pf_prepare(duk_context *ctx, duk_idx_t fidx)
{
    pf_args a = { _out_null, NULL, fidx, 0, (size_t)-1 };

    if (pf_call(ctx, &a, 0) != DUK_EXEC_SUCCESS)
        (void) duk_throw(ctx);
    return a.ret;
}

/* second pass of pf_prepare, into exactly size bytes; bounded regardless */
static void pf_write_exact(duk_context *ctx, char *dest, size_t size, duk_idx_t fidx)
{
    pf_args a = { _out_buffer, dest, fidx, 0, size };

    if (size && pf_call(ctx, &a, 0) != DUK_EXEC_SUCCESS)
        (void) duk_throw(ctx);
}

/* format to a growing buffer; throws on error, with nothing to free */
static void pf_to_growbuf(duk_context *ctx, grow_buffer *gb, duk_idx_t fidx, duk_idx_t nargs)
{
    pf_args a = { _out_buffer_grow, gb, fidx, 0, (size_t)-1 };

    gb->buf = NULL;
    gb->size = 0;
    gb->mSize = 0;
    if (pf_call(ctx, &a, nargs) != DUK_EXEC_SUCCESS)
    {
        free(gb->buf);
        (void) duk_throw(ctx);
    }
}

/* TODO: make locking per file.  Add locking to fwrite. or maybe ditch locking? */

duk_ret_t duk_rp_printf(duk_context *ctx)
{
    pf_args a = { _fout_char, stdout, 0, 0, (size_t)-1 };
    int rc;

    if (pthread_mutex_lock(&pflock) != 0)
        RP_THROW(ctx, "printf(): error - could not obtain lock\n");

    rc = pf_call(ctx, &a, duk_get_top(ctx));
    fflush(stdout);
    pthread_mutex_unlock(&pflock);
    if (rc != DUK_EXEC_SUCCESS)
        (void) duk_throw(ctx);
    duk_push_int(ctx, a.ret);
    return 1;
}


#define getfh_nonull(ctx,idx,func) ({\
    FILE *f=NULL;\
    if(duk_get_prop_string(ctx, idx, "stream")){\
        const char *s=REQUIRE_STRING(ctx,-1, "error: %s({stream:\"streamName\"},...): streamName must be stdout, stderr, stdin, accessLog or errorLog", func);\
        if (!strcmp(s,"stdout")) f=stdout;\
        else if (!strcmp(s,"stderr")) f=stderr;\
        else if (!strcmp(s,"stdin")) f=stdin;\
        else if (!strcmp(s,"accessLog")) f=access_fh;\
        else if (!strcmp(s,"errorLog")) f=error_fh;\
        else RP_THROW(ctx,"error: %s({stream:\"streamName\"},...): streamName must be stdout, stderr, stdin, accessLog or errorLog", func);\
        duk_pop(ctx);\
    } else {\
        duk_pop(ctx);\
        if( !duk_get_prop_string(ctx,idx,DUK_HIDDEN_SYMBOL("filehandle")) )\
            RP_THROW(ctx,"error %s(): argument is not a file handle",func);\
        f=duk_get_pointer(ctx,-1);\
        duk_pop(ctx);\
        if(f==NULL)\
            RP_THROW(ctx,"error %s(): file handle was previously closed",func);\
    }\
    f;\
})

duk_ret_t duk_rp_fseek(duk_context *ctx)
{
    FILE *f = getfh_nonull(ctx,0,"fseek");
    long offset=(long)REQUIRE_NUMBER(ctx, 1, "fseek(): second argument must be a number (seek position)");
    int whence=SEEK_SET;

    if(!duk_is_undefined(ctx,2))
    {
        const char *wstr=REQUIRE_STRING(ctx,2, "fseek(): third argument must be a string (whence)");

        if(!strcasecmp(wstr,"SEEK_SET"))
            whence=SEEK_SET;
        else if(!strcasecmp(wstr,"SEEK_END"))
            whence=SEEK_END;
        else if(!strcasecmp(wstr,"SEEK_CUR"))
            whence=SEEK_CUR;
        else
            RP_THROW(ctx,"error fseek(): invalid argument '%s'",wstr);
    }
int x=0;
    if((x=fseek(f, offset, whence)))
        RP_THROW(ctx, "error fseek():'%s' %d", strerror(errno), x);

    return 0;
}

duk_ret_t duk_rp_rewind(duk_context *ctx)
{
    FILE *f = getfh_nonull(ctx,0,"rewind");
    rewind(f);
    return 0;
}

duk_ret_t duk_rp_ftell(duk_context *ctx)
{
    FILE *f = getfh_nonull(ctx,0,"ftell");
    long pos;

    pos=ftell(f);
    if(pos==-1)
        RP_THROW(ctx, "error ftell():'%s'", strerror(errno));

    duk_push_number(ctx,(double)pos);
    return 1;
}

duk_ret_t duk_rp_fread(duk_context *ctx)
{
    FILE *f = NULL;
    void *buf;
    size_t r, read=0, sz=4096, max=SIZE_MAX;
    int isz=-1;
    const char *filename="";
    duk_idx_t idx=1;
    int type=0, retstr=0, nonblock=0;

    f=getreadfile(ctx, 0, "fread", filename, type);//type is reset

    //assume true if set (only handles carry this; has_prop on a String base
    //throws "invalid base value", so guard for the filename form)
    if(duk_is_object(ctx, 0) && duk_has_prop_string(ctx, 0, DUK_HIDDEN_SYMBOL("nonblock")) )
        nonblock=1;

    /* check for boolean in idx 1,2 or 3 */
    if(duk_is_boolean(ctx, idx) || duk_is_boolean(ctx, ++idx) || duk_is_boolean(ctx, ++idx))
    {
        retstr=duk_get_boolean(ctx, idx);
        duk_remove(ctx, idx);
    }

    if (!duk_is_undefined(ctx,1))
    {
        int imax = REQUIRE_INT(ctx, 1, "fread(): argument max_bytes must be a Number (positive integer)");
        if(imax>0)
            max=(size_t)imax;
    }

    if (!duk_is_undefined(ctx,2))
    {
        int isz=REQUIRE_INT(ctx, 2, "fread(): argument chunk_size must be a Number (positive integer)");
        if(isz > 0)
            sz=(size_t)isz;
    }

    if(isz > 0)
        sz=(size_t)isz;

    buf=duk_push_dynamic_buffer(ctx, (duk_size_t)sz);

    if(type!=RTYPE_STDIN && type != RTYPE_FOPEN_BUFFER)
    {
        if (flock(fileno(f), LOCK_SH) == -1)
            RP_THROW(ctx, "error fread(): could not get read lock");
    }

    while (1)
    {
        size_t want = sz;

        /* stop AT max: never consume bytes past it (a handle's position
         * must land exactly on what was returned, so sequential
         * fread(fh, chunk) calls read a file in pieces) */
        if (want > max - read)
            want = max - read;
        errno=0;
        r=fread(buf+read,1,want,f);
        if(ferror(f))
        {
            if( errno != EAGAIN || !nonblock)
                RP_THROW(ctx, "error fread(): error reading file. %s", strerror(errno));
        }
        read+=r;
        if (r != want || read >= max) break;
        buf = duk_resize_buffer(ctx, -1, read+sz);
    }

    if(type!=RTYPE_STDIN && type != RTYPE_FOPEN_BUFFER)
    {
        if (flock(fileno(f), LOCK_UN) == -1)
            RP_THROW(ctx, "error fread(): could not release read lock");
    }

    duk_resize_buffer(ctx, -1, read);

    if(retstr)
        duk_buffer_to_string(ctx, -1);

    if(type == RTYPE_FILE)
        rp_fclose(f);

    return (1);
}

static duk_ret_t repl_refresh(duk_context *ctx) {
    linenoise_refresh();
    return 0;
}

/* rampart.utils.repl.interrupt([payloadString]) — wake any in-flight
 * linenoise read. With no argument or "", writes a single null byte
 * (drain side surfaces it as signal=''). Otherwise the argument's
 * bytes are written to the pipe verbatim and surfaced as `signal` on
 * the woken next() call. Safe to call from any thread. */
static duk_ret_t repl_interrupt(duk_context *ctx) {
    duk_size_t len = 0;
    const char *payload = NULL;
    if (!duk_is_undefined(ctx, 0)) {
        payload = duk_rp_require_utf8_lstring(ctx, 0, &len);
    }
    linenoiseInterrupt(payload, len);
    return 0;
}

// -ajf - replace linenoise's in-memory history with the contents of a JS
// array of strings. Non-string entries are skipped. Capped to the current
// history_max_len (older entries roll out per the existing add logic).
static duk_ret_t repl_replace_history(duk_context *ctx) {
    if (!duk_is_array(ctx, 0))
        RP_THROW(ctx, "replaceHistory: argument must be an Array of strings");

    duk_size_t n = duk_get_length(ctx, 0);
    linenoiseHistoryClear();
    for (duk_uarridx_t i = 0; i < (duk_uarridx_t)n; i++) {
        duk_get_prop_index(ctx, 0, i);
        if (duk_is_string(ctx, -1))
            linenoiseHistoryAdd(duk_rp_utf8_string(ctx, -1));
        duk_pop(ctx);
    }
    return 0;
}

// -ajf - append entries to linenoise's in-memory history without clearing.
// Useful for seeding *after* a load (so file-loaded history stays at the
// front and the seed acts like a separator before the new session's lines).
static duk_ret_t repl_append_history(duk_context *ctx) {
    if (!duk_is_array(ctx, 0))
        RP_THROW(ctx, "appendHistory: argument must be an Array of strings");

    duk_size_t n = duk_get_length(ctx, 0);
    for (duk_uarridx_t i = 0; i < (duk_uarridx_t)n; i++) {
        duk_get_prop_index(ctx, 0, i);
        if (duk_is_string(ctx, -1))
            linenoiseHistoryAdd(duk_rp_utf8_string(ctx, -1));
        duk_pop(ctx);
    }
    return 0;
}

// -ajf - return linenoise's current history as a JS array of strings.
// Snapshot semantics: safe to call at any time, but the array reflects
// state at call time; concurrent edits (e.g. an arrow-key scroll inside
// repl().next()) may have stale entries.
static duk_ret_t repl_get_history(duk_context *ctx) {
    int n = linenoiseHistoryLen();
    duk_push_array(ctx);
    for (int i = 0; i < n; i++) {
        const char *s = linenoiseHistoryGet(i);
        if (s) duk_push_string(ctx, s);
        else   duk_push_null(ctx);
        duk_put_prop_index(ctx, -2, (duk_uarridx_t)i);
    }
    return 1;
}

/* Push an objectMode result onto the stack: {text, status[, signal]}.
 * `signal` is only attached for status='wake'. */
static void push_repl_result(duk_context *ctx, const char *status,
                             const char *text, const char *signal,
                             size_t signal_len)
{
    duk_push_object(ctx);
    duk_push_string(ctx, text ? text : "");
    duk_put_prop_string(ctx, -2, "text");
    duk_push_string(ctx, status);
    duk_put_prop_string(ctx, -2, "status");
    if (signal)
    {
        duk_push_lstring(ctx, signal, signal_len);
        duk_put_prop_string(ctx, -2, "signal");
    }
}

static duk_ret_t repl_next(duk_context *ctx) {
    char *line = NULL;
    const char *prompt="";
    const char *history_file = NULL;
    int object_mode = 0;

    duk_push_this(ctx);
    if(duk_get_prop_string(ctx, -1, "_prompt"))
    {
        prompt=duk_rp_to_utf8_string(ctx, -1);
    }
    duk_pop(ctx);
    if(duk_get_prop_string(ctx, -1, "_history_file"))
    {
        history_file=duk_rp_utf8_string(ctx, -1);
    }
    duk_pop(ctx);
    if(duk_get_prop_string(ctx, -1, "_object_mode"))
    {
        object_mode = duk_get_int_default(ctx, -1, 0);
    }
    duk_pop(ctx);

    while (1)
    {
        errno = 0;
        line = linenoise(prompt);
        if (line) break;

        // Distinguish Ctrl-C cases / wake / EOF via errno set in linenoise.c:
        //   EAGAIN     - Ctrl-C with non-empty line: clear line, loop & redraw
        //   ENODATA    - Ctrl-C with empty line:    status='cancel' (or false)
        //   ECANCELED  - woken via linenoiseInterrupt: status='wake' (or false)
        //   else       - Ctrl-D / EOF / error:       status='eof'    (or null)
        int saved_errno = errno;

        if (saved_errno == EAGAIN) {
            /* Ctrl-C mid-type: linenoise printed "^C" without a newline;
               put one out so the next prompt starts on a fresh line. */
            (void)write(STDOUT_FILENO, "\n", 1);
            continue;
        }
        if (saved_errno == ENODATA) {
            if (object_mode)
                push_repl_result(ctx, "cancel", "", NULL, 0);
            else
                duk_push_false(ctx);
            return 1;
        }
        if (saved_errno == ECANCELED) {
            size_t siglen = 0;
            const char *sig = linenoiseLastIntrSignal(&siglen);
            if (object_mode)
                push_repl_result(ctx, "wake", "", sig, siglen);
            else
                duk_push_false(ctx);
            return 1;
        }
        if (object_mode)
            push_repl_result(ctx, "eof", "", NULL, 0);
        else
            duk_push_null(ctx);
        return 1;
    }

    linenoiseHistoryAdd(line);
    // -ajf - persist on every accepted line so a process kill mid-session
    // doesn't lose more than the line currently being edited (matches the
    // built-in REPL's behavior).
    if (history_file)
        (void)linenoiseHistorySave(history_file);
    if (object_mode)
        push_repl_result(ctx, "ok", line, NULL, 0);
    else
        duk_push_string(ctx, line);
    free(line);
    return 1;
}

static struct termios orig_term;

static duk_ret_t repl_close(duk_context *ctx)
{
    duk_push_this(ctx);
    duk_del_prop_string(ctx, -1, "_prompt");
    duk_del_prop_string(ctx, -1, "next");
    duk_del_prop_string(ctx, -1, "refresh");
    duk_del_prop_string(ctx, -1, "close");

    tcsetattr(1,TCSAFLUSH,&orig_term);
    return 0;
}

static duk_ret_t rp_repl(duk_context *ctx) {
    // todo: completion, probably should be a js func;
    // char **compl = NULL;
    const char *history_file=NULL, *prompt="";
    int history=1024, hret;
    int redraw_on_resume=1;
    int object_mode=0;

    /* Refuse to start if nodeshim's process.stdin pump currently
       owns fd 0.  They're mutually exclusive — vanilla rampart REPL
       vs. node-style stdin events.  linenoise sets/clears the flag
       internally on raw-mode toggle; we just check it here. */
    if (rp_stdin_owner == RP_STDIN_NODESHIM)
        RP_THROW(ctx, "rampart.utils.repl: cannot start while "
                      "process.stdin event-driven mode is active. "
                      "Remove all 'data'/'readable' listeners from "
                      "process.stdin first.");

    if(duk_is_object(ctx, 0))
    {
        if(duk_get_prop_string(ctx, 0, "history"))
        {
            history=REQUIRE_POSINT(ctx, -1, "repl: option 'history' must be a positive Number");
        }
        duk_pop(ctx);

        if(duk_get_prop_string(ctx, 0, "historyFile"))
        {
            history_file=REQUIRE_UTF8(ctx, -1, "repl: option 'historyFile' must be a String");
        }
        duk_pop(ctx);

        if(duk_get_prop_string(ctx, 0, "prompt"))
        {
            prompt=REQUIRE_UTF8(ctx, -1, "repl: option 'prompt' must be a String");
        }
        duk_pop(ctx);

        // -ajf - redrawOnResume (default true): on Ctrl-Z resume, replay
        // the captured stdout to restore the screen as it was before
        // suspend. When false, fall back to the pre-recording behavior
        // (redraw prompt + buf at the current cursor row).
        if(duk_get_prop_string(ctx, 0, "redrawOnResume"))
        {
            redraw_on_resume = duk_to_boolean(ctx, -1) ? 1 : 0;
        }
        duk_pop(ctx);

        // objectMode: r.next() returns {text, status[, signal]} instead of
        // the legacy string|null|false trichotomy. Lets callers distinguish
        // wake-via-interrupt-pipe (status:'wake') from Ctrl-C (status:'cancel')
        // and EOF (status:'eof'); in legacy mode a wake comes back as `false`
        // (same as Ctrl-C — cannot be distinguished).
        if(duk_get_prop_string(ctx, 0, "objectMode"))
        {
            object_mode = duk_to_boolean(ctx, -1) ? 1 : 0;
        }
        duk_pop(ctx);
    }
    else if (duk_is_string(ctx,0))
    {
        prompt = duk_rp_utf8_string(ctx, 0);
    }
    else if (!duk_is_undefined(ctx, 0))
        RP_THROW(ctx, "repl: argument must be an Object of options, or a string (prompt)");

    tcgetattr(1,&orig_term);
    //linenoiseSetMultiLine(1);
    linenoiseHistorySetMaxLen(history);
    linenoiseSetRedrawOnResume(redraw_on_resume);

    duk_push_object(ctx);
    duk_push_c_function(ctx, repl_close, 0);
    duk_put_prop_string(ctx, -2, "close");
    duk_push_c_function(ctx, repl_next, 0);
    duk_put_prop_string(ctx, -2, "next");
    duk_push_c_function(ctx, repl_refresh, 0);
    duk_put_prop_string(ctx, -2, "refresh");
    duk_push_string(ctx, prompt);
    duk_put_prop_string(ctx, -2, "_prompt");
    duk_push_int(ctx, object_mode);
    duk_put_prop_string(ctx, -2, "_object_mode");

    if(history_file)
    {
        // -ajf - APPEND semantics: a script that has seeded the history via
        // replaceHistory() before constructing the repl keeps the seed; the
        // file's contents are added after. Each session's save will include
        // both. (Callers wanting strict replace can call linenoiseHistoryClear
        // via a helper or simply rm the file.)
        //
        // First-run case: the file may not exist yet. Treat ENOENT as
        // "start with empty file; will be created on next save" (matches
        // the built-in REPL's behavior). Other errors still surface.
        hret=linenoiseHistoryLoad(history_file);
        if(hret && errno != ENOENT)
            RP_THROW(ctx, "repl: history error - %s", strerror(errno));

        duk_push_string(ctx, history_file);
        duk_put_prop_string(ctx, -2, "_history_file");
    }

    return 1;
}


static char getch(duk_context *ctx) {
        char buf = 0;
        struct termios old = {0};
        tcgetattr(0, &old);
        //if (tcgetattr(0, &old) < 0)
        //        RP_THROW(ctx,"getchar: tcgetattr() error: %s", strerror(errno));
        old.c_lflag &= ~ICANON;
        //old.c_lflag &= ~ECHO;
        old.c_cc[VMIN] = 1;
        old.c_cc[VTIME] = 0;
        tcsetattr(0, TCSANOW, &old);
        //if (tcsetattr(0, TCSANOW, &old) < 0)
            //RP_THROW(ctx,"getchar: tcsetattr() error: %s", strerror(errno));
        if (read(0, &buf, 1) < 0)
                RP_THROW(ctx,"getchar: read() error: %s", strerror(errno));
        old.c_lflag |= ICANON;
        tcsetattr(0, TCSADRAIN, &old);
        //old.c_lflag |= ECHO;
        //if (tcsetattr(0, TCSADRAIN, &old) < 0)
            //RP_THROW(ctx,"getchar: tcsetattr() error: %s", strerror(errno));
        return (buf);
}

static void disable_echo() {
    struct termios tty;
    tcgetattr(STDIN_FILENO, &tty);
    tty.c_lflag &= ~ECHO;
    tcsetattr(STDIN_FILENO, TCSANOW, &tty);
}

static void enable_echo() {
    struct termios tty;
    tcgetattr(STDIN_FILENO, &tty);
    tty.c_lflag |= ECHO;
    tcsetattr(STDIN_FILENO, TCSANOW, &tty);
}

static duk_ret_t duk_rp_fgets_getchar(duk_context *ctx, int gtype)
{
    FILE *f = NULL;
    char *buf=NULL;
    size_t r=0, readlen=1;
    const char *filename="";
    int ch, type=RTYPE_STDIN, noecho=0;
    char *fn = (gtype)?"getchar":"fgets";
    duk_idx_t objidx=-1;


    if(!gtype)
    {
        type=0;
        f=getreadfile(ctx, 0, fn, filename, type);//type is reset
        duk_remove(ctx,0);
    }

    // check for object with {"echo":false}
    if(duk_is_object(ctx,0))
        objidx=0;
    else if(duk_is_object(ctx,1))
        objidx=1;
    if(objidx!=-1)
    {
        if(duk_get_prop_string(ctx, objidx, "echo"))
            noecho=!REQUIRE_BOOL(ctx, -1, "%s: Option 'echo' must be a Boolean", fn);
        duk_pop(ctx);
        if(noecho)
            disable_echo();
        duk_remove(ctx, objidx);
    }

    if (!duk_is_undefined(ctx,0))
    {
        readlen = REQUIRE_INT(ctx, 0, "%s: argument bytes must be a Number (positive integer)", fn);
        if(readlen<1)
        {
            if(noecho) enable_echo();
            RP_THROW(ctx, "%s: argument bytes must be a Number (positive integer)", fn);
        }
    }


    if(type!=RTYPE_STDIN && type != RTYPE_FOPEN_BUFFER)
    {
        if (flock(fileno(f), LOCK_SH) == -1)
        {
            if(noecho) enable_echo();
            RP_THROW(ctx, "error %s: could not get read lock", fn);
        }
    }


    REMALLOC(buf, readlen+1);

    if(gtype)
    {
        do
        {
            ch = getch(ctx);

            if(ch == EOF)
                break;

            buf[r]=(char)ch;
            r++;
        } while (r<readlen);
        if(noecho) enable_echo();
        buf[r]='\0';
    }
    else
    {
        if(!fgets(buf, readlen+1, f))
        {
          free(buf);
          if(noecho) enable_echo();
          if(feof(f))
          {
              duk_push_null(ctx);
              return 1;
          }
          RP_THROW(ctx, "error fgets(): error reading");
        }
    }

    if(type!=RTYPE_STDIN && type != RTYPE_FOPEN_BUFFER)
    {
        if (flock(fileno(f), LOCK_UN) == -1)
        {
            free(buf);
            if(noecho) enable_echo();
            RP_THROW(ctx, "error %s: could not release read lock", fn);
        }
    }

    if(type == RTYPE_FILE)
        rp_fclose(f);

    duk_push_string(ctx, buf);
    free(buf);
    if(noecho) enable_echo();

    return (1);
}

duk_ret_t duk_rp_getchar(duk_context *ctx)
{
    return duk_rp_fgets_getchar(ctx, 1);
}

duk_ret_t duk_rp_fgets(duk_context *ctx)
{
    return duk_rp_fgets_getchar(ctx, 0);
}

duk_ret_t duk_rp_fwrite(duk_context *ctx)
{
    pthread_mutex_t *lock_p=NULL;
    FILE *f;
    void *buf;
    size_t wrote, sz;
    duk_size_t bsz;
    int closefh=1;
    int append=0;
    int nolock=0;

    if(duk_is_object(ctx,0))
    {
        f = getfh_nonull_lock(ctx,0,"fwrite",lock_p);
        closefh=0;
        //no locking for fopenBuffer
        if(duk_has_prop_string(ctx, 0, DUK_HIDDEN_SYMBOL("cookie")))
            nolock=1;
    }
    else
    {
        const char *fn=REQUIRE_UTF8(ctx, 0, "fwrite(): output must be a filehandle opened with fopen() or a String (filename)");
        duk_idx_t idx=2;
        /* get boolean at stack pos 2 or 3 */
        if( duk_is_boolean(ctx, idx) || duk_is_boolean(ctx, ++idx) )
        {
            append=duk_get_boolean(ctx, idx);
            duk_remove(ctx, idx);
        }

        if(append)
        {
            if( (f=rp_fopen(fn,"a")) == NULL )
                RP_THROW(ctx, "fwrite(): error opening file '%s': %s", fn, strerror(errno));
        }
        else
        {
            if( (f=rp_fopen(fn,"w")) == NULL )
                RP_THROW(ctx, "fwrite(): error opening file '%s': %s", fn, strerror(errno));
        }
    }

    buf = (void *) REQUIRE_STR_OR_BUF(ctx, 1, &bsz, "fwrite(): error - data must be a String or Buffer" );

    {
        /* a negative or absent size means "all of it"; converting a negative
           double straight to size_t is undefined */
        double dsz = duk_get_number_default(ctx,2,-1);
        sz = (dsz < 0 || dsz != dsz) ? (size_t)-1 : (size_t)dsz;
    }

    if(sz > 0)
    {
        if((size_t)bsz < sz)
            sz=(size_t)bsz;
    }
    else sz=(size_t)bsz;

    if(!nolock)
    {
        if(!lock_p)
        {
            if (flock(fileno(f), LOCK_EX) == -1)
                RP_THROW(ctx, "fwrite(): error - could not obtain lock");
        }
        else
        {
            if (pthread_mutex_lock(lock_p) != 0)
                RP_THROW(ctx, "fwrite(): error - could not obtain lock");
        }
    }
    wrote=fwrite(buf,1,sz,f);

    if(!nolock)
    {
        if(!lock_p)
        {
            if (!nolock && flock(fileno(f), LOCK_UN) == -1)
                RP_THROW(ctx, "fwrite(): error - could not release lock");
        }
        else
        {
            if (pthread_mutex_unlock(lock_p) != 0)
              RP_THROW(ctx, "fwrite(): error - could not release lock");
        }
    }
    if(closefh)
        rp_fclose(f);

    if(wrote != sz)
        RP_THROW(ctx, "fwrite(): error writing file (wrote %d of %d bytes)", wrote, sz);

    duk_push_number(ctx,(double)wrote);
    return(1);
}

static void restore_fh(duk_context *ctx, duk_idx_t this_idx)
{
    if(duk_get_prop_string(ctx, this_idx, DUK_HIDDEN_SYMBOL("saveno")))
    {
        int saveno = duk_get_int(ctx,-1);
        FILE *savefh;

        duk_pop(ctx);

        duk_push_int(ctx, -1);
        duk_put_prop_string(ctx, this_idx, DUK_HIDDEN_SYMBOL("saveno"));

        duk_get_prop_string(ctx, this_idx, DUK_HIDDEN_SYMBOL("savefh"));
        savefh=duk_get_pointer(ctx,-1);
        if(savefh)
        {
            switch(saveno)
            {
                case 0:
                    stdin=savefh;
                    break;
                case 1:
                    stdout=savefh;
                    break;
                case 2:
                    stderr=savefh;
                    break;
            }
        }
    }
}

#ifdef _WIN32
static void rp_fbuffer_closing(duk_context *ctx, duk_idx_t idx);
#endif

duk_ret_t duk_rp_fclose(duk_context *ctx)
{
    if (!duk_is_object(ctx, 0))
    {
        RP_THROW(ctx, "error fclose(): parameter is not a filehandle object");
    }
    else
    {
        FILE *f=NULL;

        if(duk_get_prop_string(ctx, 0, "stream"))
        {
            const char *s=duk_require_string(ctx,-1);
            FILE *f=NULL;
            if (!strcmp(s,"stdout"))
                f=stdout;
            else if (!strcmp(s,"stderr"))
                f=stderr;
            else if (!strcmp(s,"stdin"))
                f=stdin;
            else if (!strcmp(s,"accessLog"))
                f=access_fh;
            else if (!strcmp(s,"errorLog"))
                f=error_fh;
            else
                RP_THROW(ctx,"error: fclose({stream:\"streamName\"},...): streamName must be stdout, stderr, stdin, accessLog or errorLog");

            rp_fclose(f);
            return 0;
        }
        else
        {
            duk_pop(ctx);
            f = getfh(ctx,0,"fclose()");
            if(f)
            {
#ifdef _WIN32
                rp_fbuffer_closing(ctx, 0);
#endif
                rp_fclose(f);
                duk_push_pointer(ctx,NULL);
                duk_put_prop_string(ctx,0,DUK_HIDDEN_SYMBOL("filehandle") );
            }

            //restore redirected stdin|stdout|stderr
            restore_fh(ctx, 0);
        }
    }
    return 0;
}

duk_ret_t duk_rp_fflush(duk_context *ctx)
{
    if (!duk_is_object(ctx, 0))
    {
        RP_THROW(ctx, "error fclose(): parameter is not a filehandle object");
    }
    else
    {
        FILE *f=NULL;

        if(duk_get_prop_string(ctx, 0, "stream"))
        {
            const char *s=duk_require_string(ctx,-1);
            FILE *f=NULL;
            if (!strcmp(s,"stdout"))
                f=stdout;
            else if (!strcmp(s,"stderr"))
                f=stderr;
            else if (!strcmp(s,"accessLog"))
                f=access_fh;
            else if (!strcmp(s,"errorLog"))
                f=error_fh;
            else
                RP_THROW(ctx,"error: fflush({stream:\"streamName\"},...): streamName must be stdout, stderr, accessLog or errorLog");

            fflush(f);
            return 0;
        }
        duk_pop(ctx);
        f = getfh_nonull(ctx,0,"fflush");
        fflush(f);
    }
    return 0;
}


duk_ret_t duk_rp_fprintf(duk_context *ctx)
{
    pf_args a;
    int rc;
    const char *fn;
    FILE *f=NULL;
    int append=0;
    int closefh=1;
    pthread_mutex_t *lock_p=NULL;
    int nolock=0;

    if(duk_is_object(ctx,0))
    {
        f = getfh_nonull_lock(ctx,0,"fprintf",lock_p);
        closefh=0;
        //no locking for fopenBuffer
        if(duk_has_prop_string(ctx, 0, DUK_HIDDEN_SYMBOL("cookie")))
            nolock=1;
        if(!lock_p)
            (void) pf_prepare(ctx, 1);
    }
    else
    {
        fn=REQUIRE_UTF8(ctx, 0, "fprintf(output): output must be a filehandle opened with fopen() or a String (filename)");
        if( duk_is_boolean(ctx,1) )
        {
            append=duk_get_boolean(ctx,1);
            duk_remove(ctx,1);
        }

        /* before opening: a failed format leaves an existing file untouched */
        (void) pf_prepare(ctx, 1);

        if(append)
        {
            if( (f=rp_fopen(fn,"a")) == NULL )
            {
                    goto err;
            }
        }
        else
        {
            if( (f=rp_fopen(fn,"w")) == NULL )
                goto err;
        }
    }

    /* Threads sharing this handle share its flock, so it can't separate them
       (and one thread's unlock would release it for all): the stdio lock does.
       Taken first, it is held for the whole call. */
    if(!lock_p)
        flockfile(f);

    if(!nolock)
    {
        if(!lock_p)
        {
            if (flock(fileno(f), LOCK_EX) == -1)
            {
                funlockfile(f);
                RP_THROW(ctx, "fprintf(): error - could not obtain lock");
            }
        }
        else
        {
            if (pthread_mutex_lock(lock_p) != 0)
                RP_THROW(ctx, "fprintf(): error - could not obtain lock");
        }
    }

    errno=0;
    a.out = _fout_char;
    a.buffer = f;
    a.fidx = 1;
    a.ret = 0;
    a.maxlen = (size_t)-1;
    rc = pf_call(ctx, &a, 0);
    fflush(f);
    if(!nolock)
    {
        if(!lock_p)
        {
            if (flock(fileno(f), LOCK_UN) == -1 && rc == DUK_EXEC_SUCCESS)
            {
                funlockfile(f);
                RP_THROW(ctx, "fprintf(): error - could not release lock");
            }
        }
        else
        {
            if (pthread_mutex_unlock(lock_p) != 0 && rc == DUK_EXEC_SUCCESS)
              RP_THROW(ctx, "fprintf(): error - could not release lock");
        }
    }
    if(!lock_p)
        funlockfile(f);

    if(rc != DUK_EXEC_SUCCESS)
    {
        if(closefh)
            rp_fclose(f);
        (void) duk_throw(ctx);
    }

    if(errno)
        RP_THROW(ctx, "fprintf(): error - %s", strerror(errno));

    if(closefh)
        rp_fclose(f);

    duk_push_int(ctx, a.ret);
    return 1;

    err:
    RP_THROW(ctx, "error opening file '%s': %s", fn, strerror(errno));
    return 0;
}
/*
duk_ret_t duk_rp_sprintf(duk_context *ctx)
{
    char *buffer=NULL;
    int size = rp_printf(_out_null, NULL, (size_t)-1, ctx, 0, NULL);
    REMALLOC(buffer, (size_t)size + 1);

    (void)rp_printf(_out_buffer, buffer, (size_t)-1, ctx, 0, NULL);
    duk_push_lstring(ctx, buffer,(duk_size_t)size);
    free(buffer);
    return 1;
}
*/

duk_ret_t duk_rp_sprintf(duk_context *ctx)
{
    grow_buffer growbuf;

    pf_to_growbuf(ctx, &growbuf, 0, duk_get_top(ctx));

    duk_push_lstring(ctx, growbuf.buf ? growbuf.buf : "", (duk_size_t)growbuf.size);
    free(growbuf.buf);
    return 1;
}

duk_ret_t duk_rp_bprintf(duk_context *ctx)
{
    int size = pf_prepare(ctx, 0);
    char *buffer = (char *) duk_push_fixed_buffer(ctx, (duk_size_t)size);

    pf_write_exact(ctx, buffer, (size_t)size, 0);
    return 1;
}

duk_ret_t duk_rp_abprintf(duk_context *ctx)
{
    duk_size_t start, sz;
    char *newbuf, *buffer = REQUIRE_BUFFER_DATA(ctx, 0, &sz, "abprintf: first argument must be a Buffer");

    if(duk_is_number(ctx, 1))
    {
        int istart = duk_get_int(ctx, 1);
        if(istart < 0)
            istart = (int)sz + istart; // -1 is end
        if(istart < 0)
            start=0;
        else
            start = (duk_size_t)istart;

        duk_remove(ctx,1);
    }
    else
        start=sz;

    int size = pf_prepare(ctx, 1);

    /* fetched again: formatting can run JS, which could resize a dynamic buffer */
    buffer = duk_get_buffer_data(ctx, 0, &sz);
    if (start > sz)
        start = sz;

    newbuf=duk_push_fixed_buffer(ctx, start + (size_t)size);
    if (start)
        memcpy(newbuf, buffer, (size_t)start);
    pf_write_exact(ctx, newbuf+start, (size_t)size, 1);

    return 1;
}


duk_ret_t duk_rp_getType(duk_context *ctx)
{
    duk_push_string(ctx, rp_types[rp_gettype(ctx, 0)]);
    return 1;
}

#define func_fprintf 0
#define func_fseek 1
#define func_rewind 2
#define func_ftell 3
#define func_fflush 4
#define func_fread 5
#define func_fwrite 6
#define func_readline 7
#define func_fclose 8
#define func_fgets 9

static duk_ret_t (*funcmap[10])(duk_context *ctx) = {
  duk_rp_fprintf, duk_rp_fseek,    duk_rp_rewind,
  duk_rp_ftell,   duk_rp_fflush,   duk_rp_fread,
  duk_rp_fwrite,  duk_rp_readline, duk_rp_fclose,
  duk_rp_fgets
};

static int f_return_this[10] = {
  0, 1, 1,
  0, 1, 0,
  0, 0, 0,
  0
};

/* for var h=rp_fopen(); h.fprintf, h.fseek, ... */

static duk_ret_t f_func(duk_context *ctx)
{
    int fno=-1;

    duk_push_current_function(ctx);
    if (!duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("f_no")))
        RP_THROW(ctx, "Internal error getting function from filehandle");
    fno = REQUIRE_INT(ctx, -1, "Internal error getting function from filehandle");
    duk_pop_2(ctx);
    duk_push_this(ctx);
    duk_insert(ctx, 0);
    if(!f_return_this[fno])
        return (funcmap[fno])(ctx);
    else
    {
        (void) (funcmap[fno])(ctx);
        duk_push_this(ctx);
        return 1;
    }
}

#define pushffunc(fname, fn,n) do {\
    duk_push_c_function(ctx, f_func, (n));\
    duk_push_int(ctx, (fn));\
    duk_put_prop_string(ctx,-2,DUK_HIDDEN_SYMBOL("f_no"));\
    duk_put_prop_string(ctx,-2,(fname));\
} while(0)

/* Additional fs primitives (Sections 1–5; see fs-extras.c).
   Placed AFTER the `getfh_nonull` and `pushffunc` macro definitions so
   the included file can reference them.  Same-TU include keeps access
   to rp_fopen / rp_stat / rp_lstat / DUK_PUT_NUMBER and friends. */
#include "fs-extras.c"

#define mark_as_fh() do{\
    duk_push_true(ctx);\
    duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("rp_is_fh"));\
} while(0)


duk_ret_t duk_rp_fopen(duk_context *ctx)
{
    FILE *f, *stdsave=NULL;
    const char *fn=REQUIRE_UTF8(ctx,0, "fopen(): filename (String) required as first parameter");
    const char *mode=REQUIRE_STRING(ctx, 1, "fopen(): mode (String) required as second parameter");
    int mlen=strlen(mode), redir_stream=-1;

    if(duk_is_object(ctx, 2))
    {
        if(duk_get_prop_string(ctx, 2, "stream"))
        {
            const char *s=REQUIRE_STRING(ctx,-1, "fopen() - third argument, if defined, must be one of rampart.utils.[stdin|stdout|stderr]");
            if (!strcmp(s,"stdout"))
                redir_stream=1;
            else if (!strcmp(s,"stderr"))
                redir_stream=2;
            else if (!strcmp(s,"stdin"))
                redir_stream=0;
            else
                RP_THROW(ctx, "fopen() - third argument, if defined, must be one of rampart.utils.[stdin|stdout|stderr]");
        }
        else
            RP_THROW(ctx, "fopen() - third argument, if defined, must be one of rampart.utils.[stdin|stdout|stderr]");
    }
    else if (!duk_is_undefined(ctx, 2))
        RP_THROW(ctx, "fopen() - third argument, if defined, must be one of rampart.utils.[stdin|stdout|stderr]");

    if (
        mlen > 2 ||
        (  mlen > 1 && mode[1] != '+') ||
        (*mode != 'r' && *mode != 'w' && *mode != 'a')
    )
        RP_THROW(ctx, "error opening file '%s': invalid mode '%s'", fn, mode);

    f=rp_fopen(fn,mode);
    if(f==NULL) goto err;

    switch(redir_stream)
    {
        case 0:
            if(mode[1]=='+' || mode[0]!='r')
            {
                rp_fclose(f);
                RP_THROW(ctx, "fopen() - cannot assign writing filehandle to stdin");
            }
            stdsave=stdin;
            stdin=f;
            break;
        case 1:
            if(mode[1]=='+' || mode[0]=='r')
            {
                rp_fclose(f);
                RP_THROW(ctx, "fopen() - cannot assign reading filehandle to stdout");
            }
            stdsave=stdout;
            stdout=f;
            break;
        case 2:
            if(mode[1]=='+' || mode[0]=='r')
            {
                rp_fclose(f);
                RP_THROW(ctx, "fopen() - cannot assign reading filehandle to stdout");
            }
            stdsave=stderr;
            stderr=f;
            break;
    }

    duk_push_object(ctx);
    mark_as_fh();
    duk_push_pointer(ctx,(void *)f);
    duk_put_prop_string(ctx,-2,DUK_HIDDEN_SYMBOL("filehandle") );

    /* zip-backed FILE* has no fd; mark with the existing fopenBuffer
       "cookie" symbol so fread/fwrite/readFile skip flock(fileno(fp)). */
    if (rp_fstat_is_zip(f))
    {
        duk_push_true(ctx);
        duk_put_prop_string(ctx,-2,DUK_HIDDEN_SYMBOL("cookie"));
    }

    if(stdsave)
    {
        duk_push_int(ctx, redir_stream);
        duk_put_prop_string(ctx,-2,DUK_HIDDEN_SYMBOL("saveno") );
        duk_push_pointer(ctx,(void*)stdsave);
        duk_put_prop_string(ctx,-2,DUK_HIDDEN_SYMBOL("savefh") );
    }

    duk_push_c_function(ctx, duk_rp_fclose, 2);
    duk_set_finalizer(ctx, -2);

    pushffunc("fprintf",    func_fprintf,   DUK_VARARGS );
    pushffunc("fseek",      func_fseek,     2           );
    pushffunc("rewind",     func_rewind,    0           );
    pushffunc("ftell",      func_ftell,     0           );
    pushffunc("fflush",     func_fflush,    0           );
    pushffunc("fwrite",     func_fwrite,    3           );
    pushffunc("fread",      func_fread,     3           );
    pushffunc("readLine",   func_readline,  0           );
    pushffunc("fgets",      func_fgets,     1           );
    pushffunc("fclose",     func_fclose,    0           );

    /* Phase 2: fstat/fsync/fdatasync/ftruncate/fchmod/fchown/fUtimes/fileNo */
    rp_fs_extras_attach_fh_methods(ctx);

    return 1;

    err:
    RP_THROW(ctx, "error opening file '%s': %s", fn, strerror(errno));
    return 0;
}


typedef struct {
    FILE *file;
    char *data;
    size_t size;
    size_t pos; // Current position in the buffer
    size_t chunk;
    size_t used;
    pthread_mutex_t lock;
} buffer_t;

#ifdef __CYGWIN__
/* Cygwin's off_t is already 64-bit on x86_64, and cookie_io_functions_t
   uses off_t, so alias off64_t to off_t for type compatibility. */
#define off64_t off_t
#endif

#ifdef __APPLE__

#define off64_t long long
typedef struct {
    ssize_t (*read)(void *cookie, char *buf, size_t size);
    ssize_t (*write)(void *cookie, const char *buf, size_t size);
    int (*seek)(void *cookie, long long *offset, int whence);
    int (*close)(void *cookie);
} cookie_io_functions_t;

typedef struct {
    void *cookie;
    cookie_io_functions_t io_funcs;
} cookie_jar;


// Adapter functions to bridge funopen and fopencookie-style callbacks
static int read_adapter(void *cookie, char *buf, int size) {
    buffer_t *buffer = (buffer_t *) ((cookie_jar*)cookie)->cookie;
    cookie_io_functions_t *ops = &((cookie_jar*)cookie)->io_funcs;

    return (int)ops->read(buffer, buf, (size_t)size);
}

static int write_adapter(void *cookie, const char *buf, int size) {
    buffer_t *buffer = (buffer_t *) ((cookie_jar*)cookie)->cookie;
    cookie_io_functions_t *ops = &((cookie_jar*)cookie)->io_funcs;

    return (int)ops->write(buffer, buf, (size_t)size);
}

static fpos_t seek_adapter(void *cookie, long long offset, int whence) {
    buffer_t *buffer = (buffer_t *) ((cookie_jar*)cookie)->cookie;
    cookie_io_functions_t *ops = &((cookie_jar*)cookie)->io_funcs;

    if (ops->seek(buffer, &offset, whence) == 0)
    {
        return (fpos_t)offset;
    }
    return -1;
}

static int close_adapter(void *cookie) {
    buffer_t *buffer = (buffer_t *) ((cookie_jar*)cookie)->cookie;
    cookie_io_functions_t *ops = &((cookie_jar*)cookie)->io_funcs;

    int ret = ops->close(buffer);
    free(cookie);
    return ret;
}

// The polyfill fopencookie function
FILE *fopencookie(void *cookie, const char *mode, cookie_io_functions_t io_funcs) {
    cookie_jar *jar=NULL;

    REMALLOC(jar, sizeof(cookie_jar));
    jar->cookie=cookie;
    jar->io_funcs = io_funcs;

    return funopen
    (
        jar,
        io_funcs.read  ? read_adapter  : NULL,
        io_funcs.write ? write_adapter : NULL,
        io_funcs.seek  ? seek_adapter  : NULL,
        io_funcs.close ? close_adapter : NULL
    );
}

#endif

typedef struct blist_s {
    void           *buffer;
    struct blist_s *next;
    struct blist_s *prev;
} blist_t;

blist_t *blist_head=NULL;

pthread_mutex_t blist_lock;

static inline void blist_add(void *buffer)
{
    blist_t *entry=NULL;

    CALLOC(entry, sizeof(blist_t));
    entry->buffer=buffer;

    RP_PTLOCK(&blist_lock);
    if(blist_head)
    {
        blist_head->prev=entry;
        entry->next=blist_head;
    }
    blist_head=entry;
    RP_PTUNLOCK(&blist_lock);
}

static inline void blist_del(void *buffer)
{
    blist_t *entry=blist_head;

    if(!entry)
        return;

    RP_PTLOCK(&blist_lock);
    do {
        if(entry->buffer == buffer)
        {
            if(entry->prev)
                entry->prev->next = entry->next;
            if(entry->next)
                entry->next->prev = entry->prev;
            if(entry == blist_head)
                blist_head=entry->next;
            free(entry);
            break;
        }
        entry=entry->next;
    } while (entry);
    RP_PTUNLOCK(&blist_lock);
}

static inline int blist_check_exists(void *buffer, int throwerr)
{
    blist_t *entry=blist_head;

    if(!entry)
    {
        if(throwerr)
            goto dothrow;
        return 0;
    }

    RP_PTLOCK(&blist_lock);

    do {
        if(entry->buffer == buffer)
        {
            RP_PTUNLOCK(&blist_lock);
            return 1;
        }
        entry=entry->next;
    } while (entry);

    RP_PTUNLOCK(&blist_lock);

    if(!throwerr)
        return 0;

    dothrow:

    {
        duk_context *ctx = get_current_thread()->ctx;
        RP_THROW(ctx, "fopenBuffer: cannot operate, buffer was destroyed");
        return 0;
    }
}

#ifdef _WIN32
/* Windows has no callback-backed FILE (fopencookie/funopen).  There the
 * buffer's stream is a temporary file, and buffer->data is a copy of its
 * contents, refreshed when the data is read back (get_buffer_string) and
 * when the stream is closed (rp_fbuffer_closing), so that getString() and
 * getBuffer() still work after fclose() as they do elsewhere. */
static void buffer_snapshot(buffer_t *buffer)
{
    long long len;
    int fd;

    if(!buffer->file)
        return;
    fflush(buffer->file);
    fd = fileno(buffer->file);
    len = _filelengthi64(fd);
    if(len < 0)
        return;
    REMALLOC(buffer->data, (size_t)len + 1);
    buffer->size = (size_t)len + 1;
    if(len && pread(fd, buffer->data, (size_t)len, 0) != (ssize_t)len)
        return;
    /* `used' is one past the last byte written, 0 if nothing was */
    buffer->used = len ? (size_t)len + 1 : 0;
}

/* called by fclose() before it closes an fopenBuffer stream */
static void rp_fbuffer_closing(duk_context *ctx, duk_idx_t idx)
{
    buffer_t *buffer = NULL;

    if(duk_get_prop_string(ctx, idx, DUK_HIDDEN_SYMBOL("cookie")) && duk_is_pointer(ctx, -1))
        buffer = duk_get_pointer(ctx, -1);
    duk_pop(ctx);
    if(!buffer || !blist_check_exists(buffer, 0))
        return;
    RP_PTLOCK(&buffer->lock);
    buffer_snapshot(buffer);
    buffer->file = NULL;
    RP_PTUNLOCK(&buffer->lock);
}
#else

static ssize_t buffer_write(void *cookie, const char *buf, size_t size) {
    buffer_t *buffer = (buffer_t *)cookie;
    size_t needed_size;

    blist_check_exists(buffer,1);

    RP_PTLOCK(&buffer->lock);

    if(!buffer->file)
    {
        RP_PTUNLOCK(&buffer->lock);
        return -1;
    }

    needed_size = ( ((buffer->pos + size) / buffer->chunk) + 1) * buffer->chunk;

    // Ensure the buffer is large enough to hold the new data
    if (needed_size > buffer->size) {
        REMALLOC(buffer->data, needed_size);
        buffer->size = needed_size;
    }

    // Write the data at the current position
    memcpy(buffer->data + buffer->pos, buf, size);
    buffer->pos += size;

    // so we can resize to highest pos ever written (in case of seek)
    if( (buffer->pos + 1) > buffer->used)
        buffer->used = buffer->pos + 1;

    RP_PTUNLOCK(&buffer->lock);

    return size;
}

static ssize_t buffer_read(void *cookie, char *buf, size_t size) {
    buffer_t *buffer = (buffer_t *)cookie;
    size_t readable;

    blist_check_exists(buffer,1);
    RP_PTLOCK(&buffer->lock);

    if(!buffer->file)
    {
        RP_PTUNLOCK(&buffer->lock);
        return -1;
    }

    readable = buffer->size - buffer->pos;

    // Limit the read size to what's available
    size_t to_read = size < readable ? size : readable;
    memcpy(buf, buffer->data + buffer->pos, to_read);
    buffer->pos += to_read;

    RP_PTUNLOCK(&buffer->lock);

    return to_read;
}

static int buffer_seek(void *cookie, off64_t *offset, int whence)
{
    buffer_t *buffer = (buffer_t *)cookie;
    off64_t new_pos;

    blist_check_exists(buffer,1);
    RP_PTLOCK(&buffer->lock);

    if(!buffer->file)
    {
        RP_PTUNLOCK(&buffer->lock);
        return -1;
    }

    switch (whence)
    {
        case SEEK_SET:
            new_pos = *offset;
            break;
        case SEEK_CUR:
            new_pos = buffer->pos + *offset;
            break;
        case SEEK_END:
            new_pos = buffer->size + *offset;
            break;
        default:
            RP_PTUNLOCK(&buffer->lock);
            return -1; // Invalid whence
    }

    if (new_pos < 0 )
    {
        RP_PTUNLOCK(&buffer->lock);
        return -1; // Out of bounds
    }

    if (new_pos >= (off64_t)buffer->size)
    {
        REMALLOC(buffer->data, new_pos+1);
        buffer->size = new_pos+1;
    }

    buffer->pos = new_pos;

    *offset = new_pos;
    RP_PTUNLOCK(&buffer->lock);
    return 0;
}

static int buffer_fclose(void *cookie)
{
    buffer_t *buffer = (buffer_t *)cookie;

    blist_check_exists(buffer,1);
    RP_PTLOCK(&buffer->lock);
    buffer->file=NULL;
    RP_PTUNLOCK(&buffer->lock);
    //free(buffer);

    return 0;
}
#endif /* _WIN32 */

static duk_ret_t get_buffer_string(duk_context *ctx, int want_string)
{
    buffer_t *buffer=NULL;
    void * tobuf;

    duk_push_this(ctx);
    if(duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("cookie")))
        buffer=duk_get_pointer(ctx, -1);
    duk_pop(ctx);

    if(buffer)
    {
        blist_check_exists(buffer,1);
        RP_PTLOCK(&buffer->lock);
#ifdef _WIN32
        buffer_snapshot(buffer);
#endif
        if(want_string)
        {
            // if 0, no writes. if 1 \0 written - either way, return empty string.
            if(!buffer->used)
                duk_push_string(ctx, "");
            else
                duk_push_lstring(ctx, buffer->data, (duk_size_t)buffer->used-1);
        }
        else
        {
            if(!buffer->used)
                duk_push_fixed_buffer(ctx, 0);
            else
            {
                tobuf=duk_push_fixed_buffer(ctx, buffer->used-1);
                memcpy(tobuf, buffer->data, buffer->used-1);
            }
        }
        RP_PTUNLOCK(&buffer->lock);
    }
    else
        RP_THROW(ctx, "fopenBuffer: cannot get data, buffer was destroyed");

    return 1;
}

static duk_ret_t fbuf_get_buffer(duk_context *ctx)
{
    return get_buffer_string(ctx,0);
}

static duk_ret_t fbuf_get_string(duk_context *ctx)
{
    return get_buffer_string(ctx,1);
}

static FILE *open_memstream_buffer(buffer_t *buffer)
{
#ifdef _WIN32
    /* see buffer_snapshot() */
    (void)buffer;
    return tmpfile();
#else
    cookie_io_functions_t io_funcs = {
        .read = buffer_read,
        .write = buffer_write,
        .seek = buffer_seek,
        .close = buffer_fclose
    };

    return fopencookie(buffer, "w+", io_funcs);
#endif
}

// no finalizer for fopenBuffer
// must manually destroy
static duk_ret_t fopen_buffer_destroy(duk_context *ctx)
{
    buffer_t *buffer;

    duk_push_this(ctx);

    duk_get_prop_string(ctx, 0, DUK_HIDDEN_SYMBOL("cookie") );
    buffer = (buffer_t *)duk_get_pointer(ctx,-1);
    duk_pop(ctx);

    if(!buffer)
        return 0;

    //check if handle was closed
    FILE *fh=NULL;
    if(duk_get_prop_string(ctx, 0, DUK_HIDDEN_SYMBOL("filehandle") ))
        fh=duk_get_pointer(ctx, -1);
    duk_pop(ctx);
    if(fh)
    {
        duk_push_string(ctx, "fclose");
        duk_call_prop(ctx, 0, 0);
        duk_pop(ctx);
    }

    if(!blist_check_exists(buffer,0))
        return 0;

    blist_del(buffer);

    duk_push_pointer(ctx, NULL);
    duk_put_prop_string(ctx, 0, DUK_HIDDEN_SYMBOL("filehandle") );

    duk_push_pointer(ctx, NULL);
    duk_put_prop_string(ctx, 0, DUK_HIDDEN_SYMBOL("cookie") );

    if(buffer->data)
        free(buffer->data);

    pthread_mutex_destroy(&buffer->lock);   /* on Windows a mutex holds a kernel handle */
    free(buffer);

    duk_del_prop_string(ctx, 0, DUK_HIDDEN_SYMBOL("buffer") );

    return 0;
}

/* unused at the moment
// function to push a buffer and associate a filehandle
FILE *duk_rp_push_fopen_buffer(duk_context *ctx, size_t chunk)
{
    buffer_t *buffer=NULL;

    REMALLOC(buffer, sizeof(buffer_t));

    buffer->data = duk_push_dynamic_buffer(ctx, chunk);
    buffer->bufptr=duk_get_heapptr(ctx, -1);
    buffer->thisptr=NULL;
    buffer->size = chunk;
    buffer->chunk = chunk;
    buffer->pos  = 0;
    buffer->used = 0;
    buffer->ctx  = ctx;
    buffer->file=open_memstream_buffer(buffer);
    return buffer->file;
}
*/

duk_ret_t duk_rp_fopen_buffer(duk_context *ctx)
{
    FILE *stdsave=NULL;
    size_t chunk = 4096;
    buffer_t *buffer=NULL;
    duk_idx_t ch_idx=-1, re_idx=-1;
    int redir_stream=-1;

    if(duk_is_number(ctx,0))
    {
        ch_idx=0;
        if(duk_is_object(ctx, 1))
            re_idx=1;
    }
    if(duk_is_object(ctx,0))
    {
        re_idx=0;
        if(duk_is_number(ctx, 1))
            ch_idx=1;
    }

    if( ch_idx!=0 && re_idx!=0 && !duk_is_undefined(ctx, 0))
        RP_THROW(ctx, "fopenBuffer(): first argument must be a number (chunk size), or rampart.utils.[stdout|stderr]");
    if( ch_idx!=1 && re_idx!=1 && !duk_is_undefined(ctx, 1))
        RP_THROW(ctx, "fopenBuffer(): second argument must be a number (chunk size), or rampart.utils.[stdout|stderr]");

    if(ch_idx != -1)
        chunk = (size_t)REQUIRE_POSINT(ctx, ch_idx, "fopenBuffer(): argument must be a positive int (chunk size)");

    if(re_idx != -1)
    {
        if(duk_get_prop_string(ctx, re_idx, "stream"))
        {
            const char *s=REQUIRE_STRING(ctx,-1, "fopenBuffer() - argument, if defined, must be one of rampart.utils.[stdout|stderr]");
            if (!strcmp(s,"stdout"))
                redir_stream=1;
            else if (!strcmp(s,"stderr"))
                redir_stream=2;
            else
                RP_THROW(ctx, "fopenBuffer() - argument, if defined, must be one of rampart.utils.[stdout|stderr]");
        }
        else
            RP_THROW(ctx, "fopenBuffer() - argument, if defined, must be one of rampart.utils.[stdout|stderr]");
    }

    REMALLOC(buffer, sizeof(buffer_t));

    duk_push_object(ctx);

    duk_push_pointer(ctx, buffer);
    duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("cookie"));

    buffer->data = NULL;
    REMALLOC(buffer->data, chunk);
    buffer->size = chunk;
    buffer->chunk = chunk;
    buffer->pos  = 0;
    buffer->used = 0;
    buffer->file = open_memstream_buffer(buffer);
    RP_PTINIT(&buffer->lock);

    duk_push_pointer(ctx, buffer->file);
    duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("filehandle"));

    switch(redir_stream)
    {
        case 1:
            stdsave=stdout;
            stdout=buffer->file;
            break;
        case 2:
            stdsave=stderr;
            stderr=buffer->file;
            break;
    }

    if(stdsave)
    {
        duk_push_int(ctx, redir_stream);
        duk_put_prop_string(ctx,-2,DUK_HIDDEN_SYMBOL("saveno") );
        duk_push_pointer(ctx,(void*)stdsave);
        duk_put_prop_string(ctx,-2,DUK_HIDDEN_SYMBOL("savefh") );
    }


    pushffunc("fprintf",    func_fprintf,   DUK_VARARGS );
    pushffunc("fseek",      func_fseek,     2           );
    pushffunc("rewind",     func_rewind,    0           );
    pushffunc("ftell",      func_ftell,     0           );
    pushffunc("fflush",     func_fflush,    0           );
    pushffunc("fwrite",     func_fwrite,    3           );
    pushffunc("fread",      func_fread,     3           );
    pushffunc("readLine",   func_readline,  0           );
    pushffunc("fgets",      func_fgets,     1           );
    pushffunc("fclose",     func_fclose,    0           );
    duk_push_c_function(ctx, fbuf_get_buffer, 0);
    duk_put_prop_string(ctx, -2, "getBuffer");
    duk_push_c_function(ctx, fbuf_get_string, 0);
    duk_put_prop_string(ctx, -2, "getString");
    duk_push_c_function(ctx, fopen_buffer_destroy, 0);
    duk_put_prop_string(ctx, -2, "destroy");

    // add an entry so that we know object is valid
    blist_add(buffer);

    return 1;
}


/* **************************************************************************
   rampart.utils.forkpipe(): run a program connected by pipes.

   The sibling of forkpty() for programs that exchange data rather than
   drive a terminal.  Writes are queued and sent whole, stderr is separate,
   and the program receives descriptors 0-2 only.

   A handle belongs to the thread (and process) that made it.  All state is
   in an FPIPE found by the id stored on the handle, so a copy of the handle
   in another thread is refused instead of following a stale pointer.  The
   handle sits in the global stash while the program runs; its finalizer
   (not copied between threads) frees the FPIPE.
************************************************************************** */

#define FP_STDERR_KEEP   65536
#define FP_TICK_US       20000
#define FP_PIPE_GRACE    0.2    /* output held open by a grandchild */

typedef struct {
    char *p;
    size_t off, len, cap;       /* data is p[off .. off+len) */
} FPBUF;

typedef struct fpipe {
    struct fpipe *next;
    unsigned int id;
    duk_context *ctx;
    void *thisptr;
    int thrno;
    pid_t owner;                /* the process that spawned */
    pid_t pid;
    int in, out, err;           /* our ends, -1 when closed */
    struct event *ev_in, *ev_out, *ev_err, *ev_tick;
    FPBUF wr, ob, eb;
    size_t max_pending;
    double kill_wait;           /* seconds */
    double kill_at;             /* 0 = not closing */
    double exited_at;
    int exit_status, exit_signal;
    int exited;                 /* the child has been reaped */
    int done;                   /* exited and both outputs drained */
    int close_sent;             /* "close" has been dispatched */
    int close_input;            /* closeStdin() waiting on the queue */
    int new_out, new_err;       /* bytes no callback has been told about */
    int out_paused;
    int busy;                   /* inside a callback */
    int orphan;                 /* finalized while busy: free afterwards */
} FPIPE;

static FPIPE *fp_list = NULL;
static unsigned int fp_next_id = 1;
static pthread_mutex_t fp_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t fp_exit_once = PTHREAD_ONCE_INIT;
static volatile int fp_exiting = 0;

static double fp_now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static void fp_buf_add(FPBUF *b, const char *data, size_t n)
{
    if (b->off + b->len + n > b->cap)
    {
        if (b->off)
        {
            memmove(b->p, b->p + b->off, b->len);
            b->off = 0;
        }
        if (b->len + n > b->cap)
        {
            size_t cap = b->cap ? b->cap : 4096;
            while (cap < b->len + n) cap *= 2;
            REMALLOC(b->p, cap);
            b->cap = cap;
        }
    }
    memcpy(b->p + b->off + b->len, data, n);
    b->len += n;
}

static void fp_buf_drop(FPBUF *b, size_t n)
{
    b->off += n;
    b->len -= n;
    if (!b->len) b->off = 0;
}

static void fp_close_fd(int *fd, struct event **ev)
{
    if (*ev)
    {
        event_del(*ev);
        event_free(*ev);
        *ev = NULL;
    }
    if (*fd >= 0)
    {
        close(*fd);
        *fd = -1;
    }
}

/* read whatever is waiting on stdout or stderr; closes the fd at EOF */
static void fp_fill(FPIPE *fp, int is_err)
{
    char chunk[65536];
    int *fd = is_err ? &fp->err : &fp->out;
    struct event **ev = is_err ? &fp->ev_err : &fp->ev_out;
    FPBUF *b = is_err ? &fp->eb : &fp->ob;
    size_t total = 0;

    while (*fd >= 0 && total < 4 * 1024 * 1024)
    {
        if (!is_err && b->len >= fp->max_pending)
        {
            /* nobody is reading: stop taking data until they do */
            if (*ev && !fp->out_paused)
            {
                event_del(*ev);
                fp->out_paused = 1;
            }
            return;
        }
        ssize_t n = read(*fd, chunk, sizeof(chunk));
        if (n > 0)
        {
            fp_buf_add(b, chunk, (size_t)n);
            total += (size_t)n;
            if (is_err)
            {
                fp->new_err = 1;
                if (b->len > FP_STDERR_KEEP)    /* keep the latest */
                    fp_buf_drop(b, b->len - FP_STDERR_KEEP);
            }
            else
                fp->new_out = 1;
        }
        else if (n < 0 && errno == EINTR)
            continue;
        else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return;
        else
        {
            fp_close_fd(fd, ev);                /* EOF or error */
            return;
        }
    }
}

static void fp_resume(FPIPE *fp)
{
    if (fp->out_paused && fp->ob.len < fp->max_pending)
    {
        fp->out_paused = 0;
        if (fp->ev_out) event_add(fp->ev_out, NULL);
    }
}

/* send as much queued input as the pipe takes now */
static void fp_flush(FPIPE *fp)
{
    while (fp->in >= 0 && fp->wr.len)
    {
        ssize_t n = write(fp->in, fp->wr.p + fp->wr.off, fp->wr.len);
        if (n > 0)
            fp_buf_drop(&fp->wr, (size_t)n);
        else if (n < 0 && errno == EINTR)
            continue;
        else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
        {
            if (fp->ev_in) event_add(fp->ev_in, NULL);
            return;
        }
        else
        {
            fp->wr.len = fp->wr.off = 0;        /* the program stopped reading */
            fp_close_fd(&fp->in, &fp->ev_in);
            return;
        }
    }
    if (fp->in >= 0 && !fp->wr.len)
    {
        if (fp->ev_in) event_del(fp->ev_in);
        if (fp->close_input) fp_close_fd(&fp->in, &fp->ev_in);
    }
}

/* reap, escalate a close(), and notice when everything is over */
static void fp_check(FPIPE *fp)
{
    if (!fp->exited)
    {
        int status = 0;
        pid_t r = waitpid(fp->pid, &status, WNOHANG);
        if (r == fp->pid)
        {
            fp->exited = 1;
            if (WIFEXITED(status)) fp->exit_status = WEXITSTATUS(status);
            else if (WIFSIGNALED(status))
            {
                fp->exit_signal = WTERMSIG(status);
                fp->exit_status = -1;
            }
        }
        else if (r == -1 && errno == ECHILD)    /* reaped elsewhere */
        {
            fp->exited = 1;
            fp->exit_status = -1;
        }
        if (fp->exited)
        {
            fp->exited_at = fp_now();
            exec_wait_end();
            fp->wr.len = fp->wr.off = 0;
            fp_close_fd(&fp->in, &fp->ev_in);
        }
        else if (fp->kill_at && fp_now() >= fp->kill_at)
            kill(fp->pid, SIGKILL);
    }
    if (fp->exited && !fp->done)
    {
        fp_fill(fp, 0);
        fp_fill(fp, 1);
        if ((fp->out < 0 && fp->err < 0) ||
            (!fp->out_paused && fp_now() - fp->exited_at > FP_PIPE_GRACE))
        {
            fp_close_fd(&fp->out, &fp->ev_out);
            fp_close_fd(&fp->err, &fp->ev_err);
            fp->done = 1;
        }
    }
}

static void fp_free(FPIPE *fp)
{
    pthread_mutex_lock(&fp_lock);
    for (FPIPE **p = &fp_list; *p; p = &(*p)->next)
        if (*p == fp)
        {
            *p = fp->next;
            break;
        }
    pthread_mutex_unlock(&fp_lock);
    free(fp->wr.p);
    free(fp->ob.p);
    free(fp->eb.p);
    free(fp);
}

static void fp_stash(duk_context *ctx, duk_idx_t this_idx, unsigned int id, int keep)
{
    this_idx = duk_normalize_index(ctx, this_idx);
    duk_push_global_stash(ctx);
    if (!duk_get_prop_string(ctx, -1, "forkpipes"))
    {
        duk_pop(ctx);
        duk_push_object(ctx);
        duk_dup(ctx, -1);
        duk_put_prop_string(ctx, -3, "forkpipes");
    }
    duk_push_uint(ctx, id);
    if (keep)
    {
        duk_dup(ctx, this_idx);
        duk_put_prop(ctx, -3);
    }
    else
        duk_del_prop(ctx, -2);
    duk_pop_2(ctx);
}

/* call the listener for `event' with the handle as `this' */
static void fp_call(FPIPE *fp, const char *event, const char *prop)
{
    duk_context *ctx = fp->ctx;
    RPTHR *thr = get_current_thread();
    duk_context *save = thr->ctx;
    duk_idx_t top = duk_get_top(ctx);
    duk_idx_t nargs = 0;

    thr->ctx = ctx;
    duk_push_heapptr(ctx, fp->thisptr);
    if (duk_get_prop_string(ctx, -1, prop) && duk_is_function(ctx, -1))
    {
        duk_dup(ctx, -2);
        if (!strcmp(event, "close"))
        {
            duk_push_int(ctx, fp->exit_status);
            duk_push_int(ctx, fp->exit_signal);
            nargs = 2;
        }
        fp->busy++;
        if (duk_pcall_method(ctx, nargs) != DUK_EXEC_SUCCESS)
        {
            const char *msg = duk_is_error(ctx, -1) && duk_get_prop_string(ctx, -1, "stack")
                              ? duk_safe_to_string(ctx, -1) : duk_safe_to_string(ctx, -1);
            fprintf(stderr, "Error in forkpipe '%s' callback: %s\n", event, msg);
        }
        fp->busy--;
    }
    duk_set_top(ctx, top);
    thr->ctx = save;
}

/* deliver pending events; may free fp, so callers must not touch it after */
static void fp_dispatch(FPIPE *fp)
{
    if (fp->new_out)
    {
        fp->new_out = 0;
        fp_call(fp, "data", DUK_HIDDEN_SYMBOL("fp_data"));
    }
    if (!fp->orphan && fp->new_err)
    {
        fp->new_err = 0;
        fp_call(fp, "stderr", DUK_HIDDEN_SYMBOL("fp_stderr"));
    }
    if (!fp->orphan && fp->done && !fp->close_sent)
    {
        fp->close_sent = 1;
        if (fp->ev_tick) event_del(fp->ev_tick);
        fp_call(fp, "close", DUK_HIDDEN_SYMBOL("fp_close"));
        if (!fp->orphan && fp->close_sent)
        {
            /* nothing more will happen: let the handle be collected */
            duk_context *ctx = fp->ctx;
            duk_push_heapptr(ctx, fp->thisptr);
            fp_stash(ctx, -1, fp->id, 0);
            duk_pop(ctx);       /* may run the finalizer */
            return;
        }
    }
    if (fp->orphan && !fp->busy) fp_free(fp);
}

static void fp_on_event(evutil_socket_t fd, short what, void *arg)
{
    FPIPE *fp = (FPIPE *)arg;
    (void)what;
    if (fp->owner != getpid() || fp->busy) return;
    if (fd >= 0 && fd == fp->in) { fp_flush(fp); return; }
    if (fd >= 0 && fd == fp->out) fp_fill(fp, 0);
    else if (fd >= 0 && fd == fp->err) fp_fill(fp, 1);
    else fp_check(fp);
    fp_dispatch(fp);
}

static void fp_kill_all(void *arg)
{
    pid_t me = getpid();
    (void)arg;
    fp_exiting = 1;
    pthread_mutex_lock(&fp_lock);
    for (FPIPE *fp = fp_list; fp; fp = fp->next)
        if (fp->owner == me && !fp->exited) kill(fp->pid, SIGTERM);
    for (int i = 0; i < 25; i++)
    {
        int left = 0;
        for (FPIPE *fp = fp_list; fp; fp = fp->next)
            if (fp->owner == me && !fp->exited)
            {
                if (waitpid(fp->pid, NULL, WNOHANG) == 0) left++;
                else fp->exited = 1;
            }
        if (!left) break;
        usleep(10000);
    }
    for (FPIPE *fp = fp_list; fp; fp = fp->next)
        if (fp->owner == me && !fp->exited) kill(fp->pid, SIGKILL);
    pthread_mutex_unlock(&fp_lock);
}

static void fp_register_exit(void)
{
    add_exit_func(fp_kill_all, NULL);
}

static duk_ret_t duk_rp_forkpipe_finalizer(duk_context *ctx)
{
    unsigned int id = 0;
    FPIPE *fp = NULL;

    if (fp_exiting) return 0;
    if (duk_get_prop_string(ctx, 0, DUK_HIDDEN_SYMBOL("fp_id"))) id = duk_get_uint(ctx, -1);
    duk_pop(ctx);

    pthread_mutex_lock(&fp_lock);
    for (FPIPE *p = fp_list; p; p = p->next)
        if (p->id == id && p->thisptr == duk_get_heapptr(ctx, 0)) { fp = p; break; }
    pthread_mutex_unlock(&fp_lock);
    if (!fp) return 0;

    if (fp->owner == getpid() && !fp->exited)
    {
        /* the heap is going away with the program still running */
        kill(fp->pid, SIGKILL);
        waitpid(fp->pid, NULL, 0);
        fp->exited = 1;
        exec_wait_end();
    }
    if (fp->owner == getpid())
    {
        fp_close_fd(&fp->in, &fp->ev_in);
        fp_close_fd(&fp->out, &fp->ev_out);
        fp_close_fd(&fp->err, &fp->ev_err);
        if (fp->ev_tick)
        {
            event_del(fp->ev_tick);
            event_free(fp->ev_tick);
            fp->ev_tick = NULL;
        }
    }
    if (fp->busy) fp->orphan = 1;
    else fp_free(fp);
    return 0;
}

/* the FPIPE of `this', which is left on the stack */
static FPIPE *fp_this(duk_context *ctx, const char *method)
{
    unsigned int id = 0;
    FPIPE *fp = NULL;

    duk_push_this(ctx);
    if (duk_is_object(ctx, -1))
    {
        if (duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("fp_id"))) id = duk_get_uint(ctx, -1);
        duk_pop(ctx);
    }
    pthread_mutex_lock(&fp_lock);
    for (FPIPE *p = fp_list; p; p = p->next)
        if (p->id == id && p->thisptr == duk_get_heapptr(ctx, -1)) { fp = p; break; }
    pthread_mutex_unlock(&fp_lock);

    if (!fp || fp->thrno != get_thread_num() || fp->owner != getpid())
        RP_THROW(ctx, "forkpipe.%s: a handle can only be used by the thread and process that made it", method);
    return fp;
}

static duk_ret_t duk_rp_forkpipe_write(duk_context *ctx)
{
    duk_size_t n;
    const char *data = (const char *)REQUIRE_STR_OR_BUF(ctx, 0, &n,
                           "forkpipe.write: data must be a String or Buffer");
    FPIPE *fp = fp_this(ctx, "write");

    if (!fp->exited) fp_flush(fp);
    if (fp->exited || fp->in < 0 || fp->close_input)
        RP_THROW(ctx, "forkpipe.write: the program's input is closed");
    if (n > fp->max_pending || fp->wr.len > fp->max_pending - n)
        RP_THROW(ctx, "forkpipe.write: more than maxPending (%lu bytes) is waiting to be sent",
                 (unsigned long)fp->max_pending);
    fp_buf_add(&fp->wr, data, n);
    fp_flush(fp);
    if (fp->in < 0)
        RP_THROW(ctx, "forkpipe.write: the program's input is closed");
    duk_push_number(ctx, (double)n);
    return 1;
}

static duk_ret_t duk_rp_forkpipe_close_stdin(duk_context *ctx)
{
    FPIPE *fp = fp_this(ctx, "closeStdin");
    fp->close_input = 1;
    fp_flush(fp);
    return 0;
}

static duk_ret_t fp_read_common(duk_context *ctx, int is_err)
{
    int max = duk_is_undefined(ctx, 0) ? 0 :
              REQUIRE_POSINT(ctx, 0, "forkpipe.read: maxBytes must be a positive Number");
    FPIPE *fp = fp_this(ctx, is_err ? "readErr" : "read");
    FPBUF *b = is_err ? &fp->eb : &fp->ob;
    size_t n;

    fp_fill(fp, is_err);
    n = b->len;
    if (max && n > (size_t)max) n = (size_t)max;
    void *out = duk_push_fixed_buffer(ctx, n);
    if (n)
    {
        memcpy(out, b->p + b->off, n);
        fp_buf_drop(b, n);
    }
    if (!is_err) fp_resume(fp);
    return 1;
}

static duk_ret_t duk_rp_forkpipe_read(duk_context *ctx)    { return fp_read_common(ctx, 0); }
static duk_ret_t duk_rp_forkpipe_read_err(duk_context *ctx) { return fp_read_common(ctx, 1); }

/* push the next line of stdout, if there is a whole one (or the last one) */
static int fp_push_line(duk_context *ctx, FPIPE *fp)
{
    const char *s = fp->ob.p + fp->ob.off;
    const char *nl = fp->ob.len ? memchr(s, '\n', fp->ob.len) : NULL;
    size_t len, used;

    if (nl)
    {
        len = (size_t)(nl - s);
        used = len + 1;
    }
    else if (fp->ob.len && (fp->out < 0 || fp->ob.len >= fp->max_pending))
        len = used = fp->ob.len;
    else
        return 0;
    if (len && s[len - 1] == '\r') len--;
    duk_push_lstring(ctx, s, len);
    fp_buf_drop(&fp->ob, used);
    fp_resume(fp);
    return 1;
}

static duk_ret_t duk_rp_forkpipe_read_line(duk_context *ctx)
{
    double ms = duk_is_undefined(ctx, 0) ? 0 :
                REQUIRE_NUMBER(ctx, 0, "forkpipe.readLine: timeout must be a Number (milliseconds)");
    FPIPE *fp = fp_this(ctx, "readLine");
    double deadline = fp_now() + ms / 1000.0;

    for (;;)
    {
        fp_flush(fp);
        fp_fill(fp, 0);
        fp_fill(fp, 1);
        if (fp_push_line(ctx, fp)) return 1;
        fp_check(fp);
        if (fp->done)
            return fp_push_line(ctx, fp);
        double left = deadline - fp_now();
        if (left <= 0) return 0;

        struct pollfd p[3];
        int n = 0;
        if (fp->out >= 0) { p[n].fd = fp->out; p[n].events = POLLIN; n++; }
        if (fp->err >= 0) { p[n].fd = fp->err; p[n].events = POLLIN; n++; }
        if (fp->in >= 0 && fp->wr.len) { p[n].fd = fp->in; p[n].events = POLLOUT; n++; }
        /* wake regularly to notice an exit that leaves a pipe open */
        poll(p, (nfds_t)n, left > 0.02 ? 20 : (int)(left * 1000) + 1);
    }
}

static duk_ret_t duk_rp_forkpipe_kill(duk_context *ctx)
{
    int sig = duk_is_undefined(ctx, 0) ? SIGTERM :
              REQUIRE_INT(ctx, 0, "forkpipe.kill: signal must be a Number");
    FPIPE *fp = fp_this(ctx, "kill");
    fp_check(fp);
    duk_push_boolean(ctx, !fp->exited && kill(fp->pid, sig) == 0);
    return 1;
}

static duk_ret_t duk_rp_forkpipe_close(duk_context *ctx)
{
    FPIPE *fp = fp_this(ctx, "close");
    fp->wr.len = fp->wr.off = 0;
    fp_close_fd(&fp->in, &fp->ev_in);
    if (!fp->exited && !fp->kill_at)
    {
        kill(fp->pid, SIGTERM);
        fp->kill_at = fp_now() + fp->kill_wait;
    }
    return 0;
}

static duk_ret_t duk_rp_forkpipe_on(duk_context *ctx)
{
    const char *event = REQUIRE_STRING(ctx, 0, "forkpipe.on: the event name must be a String");
    REQUIRE_FUNCTION(ctx, 1, "forkpipe.on: the listener must be a Function");
    FPIPE *fp = fp_this(ctx, "on");        /* `this' is now at index 2 */
    const char *prop = NULL;

    if (!strcmp(event, "data"))
    {
        prop = DUK_HIDDEN_SYMBOL("fp_data");
        if (fp->ob.len) fp->new_out = 1;
    }
    else if (!strcmp(event, "stderr"))
    {
        prop = DUK_HIDDEN_SYMBOL("fp_stderr");
        if (fp->eb.len) fp->new_err = 1;
    }
    else if (!strcmp(event, "close"))
    {
        prop = DUK_HIDDEN_SYMBOL("fp_close");
        fp->close_sent = 0;
    }
    else
        RP_THROW(ctx, "forkpipe.on: unknown event '%s' (data, stderr or close)", event);

    duk_dup(ctx, 1);
    duk_put_prop_string(ctx, 2, prop);

    /* after the end: wake once more to deliver what is pending */
    if (fp->done && (fp->new_out || fp->new_err || !fp->close_sent) && fp->ev_tick)
    {
        struct timeval tv = {0, 1000};
        fp_stash(ctx, 2, fp->id, 1);
        event_add(fp->ev_tick, &tv);
    }
    return 1;
}

/* close every descriptor from `from' up; only async-signal-safe calls */
static void fp_close_from(int from, long max)
{
#if defined(__linux__) && defined(SYS_close_range)
    if (syscall(SYS_close_range, (unsigned int)from, ~0U, 0U) == 0) return;
#elif defined(__FreeBSD__)
    closefrom(from);
    return;
#endif
    for (long fd = from; fd < max; fd++) close((int)fd);
}

static void fp_free_args(char **args)
{
    if (!args) return;
    for (int i = 0; args[i]; i++) free(args[i]);
    free(args);
}

static void fp_add_arg(duk_context *ctx, duk_idx_t idx, char ***args, int *n)
{
    idx = duk_normalize_index(ctx, idx);
    duk_dup(ctx, idx);
    if (duk_is_object(ctx, -1)) duk_rp_json_encode_utf8(ctx, -1);
    REMALLOC(*args, sizeof(char *) * (size_t)(*n + 2));
    (*args)[(*n)++] = strdup(duk_rp_safe_to_utf8_string(ctx, -1));
    (*args)[*n] = NULL;
    duk_pop(ctx);
}

#define FP_STDERR_PIPE    0
#define FP_STDERR_INHERIT 1
#define FP_STDERR_NULL    2

static const char *fp_stage[] = {"set up pipes for", "change directory for", "run"};

duk_ret_t duk_rp_forkpipe(duk_context *ctx)
{
    const char *path = REQUIRE_UTF8(ctx, 0, "forkpipe: the first parameter must be the command (String)");
    duk_idx_t nargs = duk_get_top(ctx), start = 1, i;
    const char *cd = NULL;
    char **args = NULL, **env = NULL;
    int argc = 0, err_mode = FP_STDERR_PIPE, append = 0;
    double max_pending = 64 * 1024 * 1024, kill_wait = 2000;
    duk_idx_t opt = -1;

    if (nargs > 1 && duk_is_object(ctx, 1) && !duk_is_array(ctx, 1) && !duk_is_function(ctx, 1))
    {
        opt = 1;
        start = 2;
        if (duk_get_prop_string(ctx, opt, "stderr") && !duk_is_undefined(ctx, -1))
        {
            const char *s = REQUIRE_STRING(ctx, -1, "forkpipe: option 'stderr' must be a String");
            if (!strcmp(s, "inherit")) err_mode = FP_STDERR_INHERIT;
            else if (!strcmp(s, "null")) err_mode = FP_STDERR_NULL;
            else if (strcmp(s, "pipe"))
                RP_THROW(ctx, "forkpipe: option 'stderr' must be \"pipe\", \"inherit\" or \"null\"");
        }
        duk_pop(ctx);
        if (duk_get_prop_string(ctx, opt, "maxPending") && !duk_is_undefined(ctx, -1))
            max_pending = REQUIRE_NUMBER(ctx, -1, "forkpipe: option 'maxPending' must be a Number");
        duk_pop(ctx);
        if (duk_get_prop_string(ctx, opt, "killWait") && !duk_is_undefined(ctx, -1))
            kill_wait = REQUIRE_NUMBER(ctx, -1, "forkpipe: option 'killWait' must be a Number");
        duk_pop(ctx);
        if (max_pending < 1 || kill_wait < 0)
            RP_THROW(ctx, "forkpipe: 'maxPending' must be positive and 'killWait' not negative");
        if (duk_get_prop_string(ctx, opt, "appendEnv") && !duk_is_undefined(ctx, -1))
            append = REQUIRE_BOOL(ctx, -1, "forkpipe: option 'appendEnv' must be a Boolean");
        duk_pop(ctx);
        /* the strings below stay on the stack until the program has started */
        if (duk_get_prop_string(ctx, opt, "cd") && !duk_is_undefined(ctx, -1))
            cd = REQUIRE_UTF8(ctx, -1, "forkpipe: option 'cd' must be a String");
        else
        {
            duk_pop(ctx);
            if (duk_get_prop_string(ctx, opt, "changeDirectory") && !duk_is_undefined(ctx, -1))
                cd = REQUIRE_UTF8(ctx, -1, "forkpipe: option 'changeDirectory' must be a String");
        }
        if (duk_get_prop_string(ctx, opt, "env") && !duk_is_undefined(ctx, -1))
        {
            duk_dup(ctx, -1);
            env = make_env(ctx, append);
            duk_pop(ctx);
        }
        duk_pop(ctx);
    }

    REMALLOC(args, sizeof(char *) * 2);
    args[argc++] = strdup(path);
    args[argc] = NULL;
    for (i = start; i < nargs; i++)
        fp_add_arg(ctx, i, &args, &argc);
    if (opt >= 0)
    {
        if (duk_get_prop_string(ctx, opt, "args") && !duk_is_undefined(ctx, -1))
        {
            if (!duk_is_array(ctx, -1))
            {
                fp_free_args(args);
                free_made_env(env);
                RP_THROW(ctx, "forkpipe: option 'args' must be an Array");
            }
            for (duk_uarridx_t k = 0; k < duk_get_length(ctx, -1); k++)
            {
                duk_get_prop_index(ctx, -1, k);
                fp_add_arg(ctx, -1, &args, &argc);
                duk_pop(ctx);
            }
        }
        duk_pop(ctx);
    }

    int in[2] = {-1, -1}, out[2] = {-1, -1}, err[2] = {-1, -1}, report[2] = {-1, -1};
    int failed = 0;
    if (rp_pipe(in) == -1 || rp_pipe(out) == -1 || rp_pipe(report) == -1 ||
        (err_mode == FP_STDERR_PIPE && rp_pipe(err) == -1))
        failed = errno;

    long max_fd = sysconf(_SC_OPEN_MAX);
    if (max_fd < 0 || max_fd > 65536) max_fd = 65536;

    pid_t pid = -1;
#ifdef _WIN32
    /* No fork() on Windows: rpc_spawn() starts the program with the pipes
       as its stdio and reports a failure to start directly, so the report
       pipe is not used. */
    int why[2] = {0, 0};
    (void)max_fd;
    if (!failed && cd && access(cd, F_OK) != 0)
    {
        failed = errno;
        why[0] = 1;
    }
    if (!failed)
    {
        rpc_spawn_opts so = RPC_SPAWN_OPTS_INIT;
        so.stdin_fd = in[0];
        so.stdout_fd = out[1];
        so.stderr_fd = err_mode == FP_STDERR_PIPE ? err[1]
                     : err_mode == FP_STDERR_NULL ? RPC_SPAWN_NULL : RPC_SPAWN_INHERIT;
        so.cwd = cd;
        so.envp = env;
        exec_wait_begin();          /* so that we get the exit status */
        pid = rpc_spawn(path, args, &so);
        if (pid == -1)
        {
            failed = errno;
            why[0] = 2;
            exec_wait_end();
        }
    }
#else
    if (!failed)
    {
        exec_wait_begin();          /* so that we get the exit status */
        pid = fork();
        if (pid == -1)
        {
            failed = errno;
            exec_wait_end();
        }
    }

    if (pid == 0)
    {
        /* child: async-signal-safe calls only until exec */
        int why[2] = {0, 0}, nul = -1;
        /* lift everything above the stdio slots before filling them */
        int r = fcntl(report[1], F_DUPFD, 10);
        int a = fcntl(in[0], F_DUPFD, 10);
        int b = fcntl(out[1], F_DUPFD, 10);
        int c = -1;
        if (err_mode == FP_STDERR_PIPE) c = fcntl(err[1], F_DUPFD, 10);
        else if (err_mode == FP_STDERR_NULL && (nul = open("/dev/null", O_WRONLY)) >= 0)
            c = fcntl(nul, F_DUPFD, 10);
        if (r < 0 || a < 0 || b < 0 || (err_mode != FP_STDERR_INHERIT && c < 0) ||
            dup2(a, 0) < 0 || dup2(b, 1) < 0 || (c >= 0 && dup2(c, 2) < 0) ||
            dup2(r, 3) < 0)
        {
            why[1] = errno;
            if (write(r >= 0 ? r : report[1], why, sizeof(why)) < 0) _exit(126);
            _exit(127);
        }
        fcntl(3, F_SETFD, FD_CLOEXEC);
        fp_close_from(4, max_fd);

        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = SIG_DFL;
        sigemptyset(&sa.sa_mask);
        sigaction(SIGPIPE, &sa, NULL);     /* rampart ignores it */
        sigaction(SIGCHLD, &sa, NULL);
        sigprocmask(SIG_SETMASK, &sa.sa_mask, NULL);

        if (cd && chdir(cd))
            why[0] = 1;
        else
        {
            if (env) execvpe(path, args, env);
            else execvp(path, args);
            why[0] = 2;
        }
        why[1] = errno;
        if (write(3, why, sizeof(why)) < 0) _exit(126);
        _exit(127);
    }
#endif /* _WIN32 */

    rp_pipe_close(in, 0);
    rp_pipe_close(out, 1);
    rp_pipe_close(err, 1);
    rp_pipe_close(report, 1);
    fp_free_args(args);
    free_made_env(env);

#ifndef _WIN32
    int why[2] = {0, 0};
    if (!failed)
    {
        ssize_t got;
        do { got = read(report[0], why, sizeof(why)); } while (got < 0 && errno == EINTR);
        if (got == (ssize_t)sizeof(why))
        {
            failed = why[1];
            waitpid(pid, NULL, 0);
            exec_wait_end();
        }
    }
#endif
    rp_pipe_close(report, 0);
    if (failed)
    {
        rp_pipe_close(in, 1);
        rp_pipe_close(out, 0);
        rp_pipe_close(err, 0);
        RP_THROW(ctx, "forkpipe: could not %s %s: %s", fp_stage[why[0]], path, strerror(failed));
    }

    fcntl(in[1], F_SETFL, fcntl(in[1], F_GETFL) | O_NONBLOCK);
    fcntl(out[0], F_SETFL, fcntl(out[0], F_GETFL) | O_NONBLOCK);
    if (err[0] >= 0) fcntl(err[0], F_SETFL, fcntl(err[0], F_GETFL) | O_NONBLOCK);

    pthread_once(&fp_exit_once, fp_register_exit);

    FPIPE *fp = NULL;
    CALLOC(fp, sizeof(FPIPE));
    fp->ctx = ctx;
    fp->thrno = get_thread_num();
    fp->owner = getpid();
    fp->pid = pid;
    fp->in = in[1];
    fp->out = out[0];
    fp->err = err[0];
    fp->max_pending = (size_t)max_pending;
    fp->kill_wait = kill_wait / 1000.0;

    duk_push_object(ctx);
    fp->thisptr = duk_get_heapptr(ctx, -1);

    pthread_mutex_lock(&fp_lock);
    fp->id = fp_next_id++;
    fp->next = fp_list;
    fp_list = fp;
    pthread_mutex_unlock(&fp_lock);

    duk_push_uint(ctx, fp->id);
    duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("fp_id"));
    duk_push_string(ctx, "pid");
    duk_push_int(ctx, (int)pid);
    duk_def_prop(ctx, -3, DUK_DEFPROP_HAVE_VALUE | DUK_DEFPROP_CLEAR_WRITABLE | DUK_DEFPROP_SET_ENUMERABLE);

    static const struct { const char *name; duk_c_function fn; duk_idx_t n; } methods[] = {
        {"write",      duk_rp_forkpipe_write,       1},
        {"closeStdin", duk_rp_forkpipe_close_stdin, 0},
        {"read",       duk_rp_forkpipe_read,        1},
        {"readLine",   duk_rp_forkpipe_read_line,   1},
        {"readErr",    duk_rp_forkpipe_read_err,    1},
        {"kill",       duk_rp_forkpipe_kill,        1},
        {"close",      duk_rp_forkpipe_close,       0},
        {"on",         duk_rp_forkpipe_on,          2},
    };
    for (size_t k = 0; k < sizeof(methods) / sizeof(methods[0]); k++)
    {
        duk_push_c_function(ctx, methods[k].fn, methods[k].n);
        duk_put_prop_string(ctx, -2, methods[k].name);
    }
    duk_push_c_function(ctx, duk_rp_forkpipe_finalizer, 1);
    duk_set_finalizer(ctx, -2);
    fp_stash(ctx, -1, fp->id, 1);

    struct event_base *base = get_current_thread()->base;
    struct timeval tick = {0, FP_TICK_US};
    fp->ev_in = event_new(base, fp->in, EV_WRITE | EV_PERSIST, fp_on_event, fp);
    fp->ev_out = event_new(base, fp->out, EV_READ | EV_PERSIST, fp_on_event, fp);
    event_add(fp->ev_out, NULL);
    if (fp->err >= 0)
    {
        fp->ev_err = event_new(base, fp->err, EV_READ | EV_PERSIST, fp_on_event, fp);
        event_add(fp->ev_err, NULL);
    }
    fp->ev_tick = event_new(base, -1, EV_PERSIST, fp_on_event, fp);
    event_add(fp->ev_tick, &tick);

    return 1;
}

#define PTYARGS struct pty_args

PTYARGS {
    duk_context *ctx;
    struct event *e;
    void *thisptr;
    int did_read;   /* set by duk_rp_forkpty_read(); reset per dispatch */
    int paused;     /* event_del()ed because a dispatch drained nothing */
};

void duk_rp_forkpty_doclose(duk_context *ctx, void *thisptr) {
    RPTHR *curthr = get_current_thread();
    PTYARGS *pargs=NULL;
    duk_context *savectx = curthr->ctx;
    pid_t pid=0;

    curthr->ctx=ctx;  // for any calls in the future that might be made in a js callback that require this.

    //printf("htctx = %p\nwsctx=%p\n  ctx=%p\n", curthr->htctx, curthr->wsctx, curthr->ctx);

    duk_idx_t otop=duk_get_top(ctx);

    duk_push_heapptr(ctx, thisptr); //this

    duk_del_prop_string(ctx, -1, "write");
    duk_del_prop_string(ctx, -1, "read");
    duk_del_prop_string(ctx, -1, "close");
    duk_del_prop_string(ctx, -1, "on");
    duk_del_prop_string(ctx, -1, "resize");

    if(duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("pargs")))
    {
        pargs = duk_get_pointer(ctx, -1);
        if(pargs)
        {
            event_del(pargs->e);
            free(pargs);
        }
    }
    duk_pop(ctx);

    /* NULL the stored pointer so rp_forkpty_doevent(), which re-reads it after
       running the callbacks, can tell that one of them closed the pty and must
       not dereference the freed PTYARGS. */
    duk_push_pointer(ctx, NULL);
    duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("pargs"));

    //remove 'this' from global stash, where it was kept in order to avoid garbage collection.
    duk_push_global_stash(ctx);
    if(duk_get_prop_string(ctx, -1, "forkpty_thisptrs"))
    {
        duk_push_sprintf(ctx, "%p", thisptr);
        duk_del_prop(ctx, -2);
    }
    duk_pop_2(ctx); // global_stash, forkpty_thisptrs

    duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("fildes"));
    int fd=duk_get_int(ctx, -1);
    //printf("fd = %d\n", fd);
    close(fd);
    duk_pop(ctx);

    if(!duk_get_prop_string(ctx, -1, "pid")){
        fprintf(stderr, "error getting pid of pty child\n");
        duk_set_top(ctx, otop);
        curthr->ctx = savectx;
        return;
    }
    pid = (pid_t)duk_get_int(ctx, -1);
    //printf("Got pid %d\n", (int)pid);
    duk_pop(ctx);

    if( pid && waitpid(pid, NULL, WNOHANG)==0 )
    { //its still alive
        int x=0;
        //printf("pid %d is alive, killing with hup,term\n", (int)pid);
        kill(pid, SIGHUP);
        kill(pid, SIGTERM);
        while(waitpid(pid, NULL, WNOHANG) == 0 ) {
            //printf("pid %d is alive\n", (int)pid);
            usleep(1000);
            x++;
            if(x==250)
            {
                kill(pid, SIGKILL);
                //printf("sigkill %d\n", (int)pid);
            }
            if(x==350)
            {
                fprintf(stderr, "forkpty: error killing child process (pid:%d)\n", (int)pid);
                break;
            }
        }
    }
//    else
//        printf("waitpid err: %s\n", strerror(errno));

    // run .on("close") callback
    /* duk_get_prop_string() returns true for a property that exists but holds
       undefined, so check callability too rather than trusting the property. */
    if( duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("onclose")) &&
        duk_is_function(ctx, -1) )
    {
        //exec with 'this'
        duk_dup(ctx, -2);
        duk_call_method(ctx, 0);
    }

    duk_set_top(ctx, otop);
    curthr->ctx = savectx;

    return;
}

duk_ret_t duk_rp_forkpty_close(duk_context *ctx)
{
    void *thisptr;

    duk_push_this(ctx);
    thisptr=duk_get_heapptr(ctx, -1);
    duk_pop(ctx);

    duk_rp_forkpty_doclose(ctx, thisptr);
    return 0;
}


duk_ret_t duk_rp_forkpty_write(duk_context *ctx)
{
    int fd;
    void *buf;
    size_t wrote, sz;
    duk_size_t bsz;

    duk_push_this(ctx);
    duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("fildes"));
    fd=duk_get_int(ctx, -1);
    duk_pop(ctx);

    buf = (void *) REQUIRE_STR_OR_BUF(ctx, 0, &bsz, "forkpty_write(): error - data must be a String or Buffer" );

    sz=(size_t)duk_get_number_default(ctx,1,-1);

    if(sz > 0)
    {
        if((size_t)bsz < sz)
            sz=(size_t)bsz;
    }
    else sz=(size_t)bsz;

    wrote=write(fd, buf,sz);

    if(wrote != sz)
    {
        void *thisptr = duk_get_heapptr(ctx, -1);
        duk_set_top(ctx,0);
        duk_rp_forkpty_doclose(ctx, thisptr);
//        RP_THROW(ctx, "fwrite(): error writing file (wrote %d of %d bytes)", wrote, sz);
        return 0;
    }

    duk_push_number(ctx,(double)wrote);
    return(1);
}

duk_ret_t duk_rp_forkpty_read(duk_context *ctx)
{
    void *buf;
    size_t r, bytesread=0, sz=4096, max=SIZE_MAX;
    int isz=-1, fd;
    duk_idx_t idx=0;
    int retstr=0;

    duk_push_this(ctx);
    duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("fildes"));
    fd=duk_get_int(ctx, -1);
    duk_pop(ctx);

    /* Tell rp_forkpty_doevent() this dispatch made progress, and un-pause the
       data event if a previous dispatch had ignored its data.  Re-arming here
       (rather than only when drained) keeps partial reads working: the event is
       level triggered, so if bytes remain it simply fires again. */
    if( duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("pargs")) )
    {
        PTYARGS *pa = (PTYARGS *) duk_get_pointer(ctx, -1);

        if(pa)
        {
            pa->did_read = 1;
            if(pa->paused)
            {
                event_add(pa->e, NULL);
                pa->paused = 0;
            }
        }
    }
    duk_pop(ctx);

    /* check for boolean in idx 0,1 or 2 */
    if(duk_is_boolean(ctx, idx) || duk_is_boolean(ctx, ++idx) || duk_is_boolean(ctx, ++idx))
    {
        retstr=duk_get_boolean(ctx, idx);
        duk_remove(ctx, idx);
    }

    if (!duk_is_undefined(ctx,0))
    {
        int imax = REQUIRE_INT(ctx, 0, "forkpty_read(): argument max_bytes must be a Number (positive integer)");
        if(imax>0)
            max=(size_t)imax;
    }

    if (!duk_is_undefined(ctx,1))
    {
        int isz=REQUIRE_INT(ctx, 1, "forkpty_read(): argument chunk_size must be a Number (positive integer)");
        if(isz > 0)
            sz=(size_t)isz;
    }

    if(isz > 0)
        sz=(size_t)isz;

    buf=duk_push_dynamic_buffer(ctx, (duk_size_t)sz);

    while (1)
    {
        errno=0;
        r=read(fd, buf+bytesread,sz);

        if( errno == EAGAIN || errno == EWOULDBLOCK)
            break;
        else if(errno)
        {
            //this should just disconnect -- trigger .on('eof' or on.('disconnect'
            duk_push_this(ctx);
            void *thisptr = duk_get_heapptr(ctx, -1);
            duk_set_top(ctx,0);
            duk_rp_forkpty_doclose(ctx, thisptr);
            return 0; //return undefined
        }

#ifdef _WIN32
        /* the master is a socket: after the program exits and its output is
           delivered it reads EOF, where a Linux pty reads EIO (handled
           above).  Close the same way; otherwise the level-triggered data
           event would fire on the EOF forever. */
        if(!r && !bytesread)
        {
            duk_push_this(ctx);
            void *thisptr = duk_get_heapptr(ctx, -1);
            duk_set_top(ctx,0);
            duk_rp_forkpty_doclose(ctx, thisptr);
            return 0; //return undefined
        }
#endif
        if(!r) break;

        bytesread+=r;
        if (r != sz || r > max ) break;
        buf = duk_resize_buffer(ctx, -1, bytesread+sz);
    }

    duk_resize_buffer(ctx, -1, bytesread);

    if(retstr)
        duk_buffer_to_string(ctx, -1);

    return (1);
}

void rp_forkpty_doevent(evutil_socket_t fd, short events, void* arg)
{
    RPTHR *curthr = get_current_thread();
    PTYARGS *pargs = (PTYARGS*)arg;
    //use same context that we used to set up the event in .on('data',...)
    duk_context *ctx = pargs->ctx, *save_ctx=curthr->ctx;
    duk_idx_t otop=duk_get_top(ctx);
    int cont=1;

    //switch event in curthr just in case we use it anywhere else in rampart.
    curthr->ctx=ctx;

    duk_push_heapptr(ctx, pargs->thisptr); //this  -- absolute index otop
    //printf("end  : pargs=%p, ctx=%p, this=%p\n", pargs, ctx, pargs->thisptr);

    /* cleared here, set by duk_rp_forkpty_read() if any callback drains the pty */
    pargs->did_read = 0;

    if(!duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("dataev")))
        RP_THROW(ctx, "forkpty callback setup: Internal error getting event data");

    duk_enum(ctx, -1, 0);
    while(duk_next(ctx, -1, 1))
    {
        // [ .., enum, key, val]
        duk_remove(ctx, -2);// the key
        // [ .., enum, val_arr]
        duk_get_prop_index(ctx, -1, 0); //the function
        // [ .., enum, val_arr, callback_func]

        /* 'this' for the call is the pty object pushed at otop.  Not
           duk_push_this(): we are called from libevent with no duktape
           function frame, so that pushed undefined and the callback got the
           global object as 'this'. */
        duk_dup(ctx, otop);
        // [ .., enum, val_arr, callback_func, this]
        duk_get_prop_index(ctx, -3, 1); //user param
        // [ .., enum, val_arr, callback_func, this, arg]

        /* Protected: this runs from a libevent callback with no enclosing
           duktape frame, so an unprotected throw here longjmps straight to
           duk_fatal() and abort()s the process.  Report it the way the main
           event loop reports errors from timer/event callbacks and carry on. */
        if(duk_pcall_method(ctx, 1) != 0)
        {
            const char *errmsg;

            fprintf(stderr, "Error in forkpty 'data' callback:\n  ");
            errmsg = rp_push_error(ctx, -1, NULL, rp_print_error_lines);
            fprintf(stderr, "%s\n", errmsg);
            duk_pop(ctx);
        }
        // [ .., enum, val_arr, ret_val ]
        cont=duk_get_boolean_default(ctx, -1, 1); // 0 only if === false

        duk_pop_2(ctx);
         // [ .., enum ]
        if(!cont)
            break; //break if returns false

    }

    /* The event is level triggered (EV_READ|EV_PERSIST), so if no callback read
       anything the data is still sitting in the pty and libevent re-arms us
       immediately -- a busy loop at ~117k dispatches/sec that starves the whole
       event loop.  Pause the event in that case; duk_rp_forkpty_read() re-adds
       it as soon as the caller asks for data again.  Nothing is discarded: the
       bytes stay in the fd until read.

       pargs must be re-read from 'this' rather than reused: a callback may have
       called pty.close(), or read() may have hit EOF, either of which runs
       duk_rp_forkpty_doclose() and free()s it.  doclose() NULLs the stored
       pointer, so a NULL here means "closed, nothing left to pause". */
    {
        PTYARGS *live = NULL;

        if( duk_get_prop_string(ctx, otop, DUK_HIDDEN_SYMBOL("pargs")) )
            live = (PTYARGS *) duk_get_pointer(ctx, -1);
        duk_pop(ctx);

        if( live && !live->did_read && !live->paused )
        {
            event_del(live->e);
            live->paused = 1;
        }
    }

    duk_set_top(ctx, otop);

    // reset the thr ctx, in case it is different.
    curthr->ctx=save_ctx;
}

duk_ret_t duk_rp_forkpty_on(duk_context *ctx)
{
    const char *evname = REQUIRE_STRING(ctx, 0, "forkpty.on: first parameter must be a String (event name)");
    const char *funcname = "default";
    void *p;
    PTYARGS *pargs=NULL;
    int fd;

    if( duk_is_function(ctx,1) )
    {
        duk_insert(ctx, 1);//4th param unused, placeholder for "default"
    }
    else
        funcname=REQUIRE_STRING(ctx, 1, "forkpty.on: second parameter must be a String (function name)");

    REQUIRE_FUNCTION(ctx, 2, "forkpty.on: first parameter must be a Function (event)");

    duk_push_this(ctx);

    duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("fildes"));
    fd=duk_get_int(ctx, -1);
    duk_pop(ctx);

    if (strcmp(evname,"close")==0)
    {
        /* The callback is at absolute index 2 (REQUIRE_FUNCTION above checks it
           there), exactly as the 'data' branch below reads it.  This used to be
           duk_pull(ctx, -2), which -- with 'this' pushed on top and nargs=4 --
           picked up index 3, the unused user param.  onclose was therefore
           stored as undefined, and doclose() later tried to call it, aborting
           the process with "undefined not callable". */
        duk_dup(ctx, 2);
        duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("onclose") );
    }
    else if (strcmp(evname,"data")==0)
    {
        RPTHR *curthr = get_current_thread();
        if(!duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("dataev")))
        {
            //[..., this, undefined ]
            duk_pop(ctx);
            // [..., this]
            duk_push_object(ctx);
            duk_dup(ctx, -1);
            // [..., this, object, object_dup ]
            duk_put_prop_string(ctx, -3, DUK_HIDDEN_SYMBOL("dataev"));
            // [..., this, dataev_object]
        }
        // [..., this, dataev_object]
        duk_push_array(ctx);
        // [..., this, dataev_object, function/param_array]
        duk_dup(ctx, 2);
        // [..., this, dataev_object, function/param_array, function]
        duk_put_prop_index(ctx, -2, 0);
        // [..., this, dataev_object, [function] ]
        duk_dup(ctx, 3);
        // [..., this, dataev_object, [function], user_param/undef ]
        duk_put_prop_index(ctx, -2, 1);
        // [..., this, dataev_object, [function, user_param/undef] ]
        duk_put_prop_string(ctx, -2, funcname);
        // [..., this, dataev_object ]
        duk_pop(ctx);
        // [..., this]

        //store 'this' where it won't disappear
        duk_push_global_stash(ctx);
        // [..., this, glb_stash ]
        if(!duk_get_prop_string(ctx, -1, "forkpty_thisptrs"))
        {
            duk_pop(ctx);
            duk_push_object(ctx);
            // [..., this, glb_stash, obj ]
            duk_dup(ctx, -1);
            // [..., this, glb_stash, obj, dup_obj ]
            duk_put_prop_string(ctx, -3, "forkpty_thisptrs");
            // [..., this, glb_stash, obj ]

        }
        duk_remove(ctx, -2);
        // [..., this, stashed_thisptr_obj]

        //store pointer for 'this' in stashed_obj indexed by pointer printed as a string
        p=duk_get_heapptr(ctx,-2);
        duk_push_sprintf(ctx, "%p", p);
        // [..., this, stashed_thisptr_obj, pointer_as_string ]
        duk_push_this(ctx);
        // [..., this, stashed_thisptr_obj, pointer_as_string, this ]
        duk_put_prop(ctx, -3);
        duk_pop(ctx);
        // [..., this]

        //setup the event:
        REMALLOC(pargs, sizeof(PTYARGS) );

        // ctx could change at any time.  Save the one we are using here in ptyargs
        // DO NOT USE curthr->ctx
        pargs->ctx = ctx;
        // save 'this' pointer
        pargs->thisptr=p;
        pargs->did_read = 0;
        pargs->paused   = 0;
        //make new event
        pargs->e=event_new(curthr->base, fd, EV_READ|EV_PERSIST, rp_forkpty_doevent, pargs);

        event_add(pargs->e,NULL);
        //printf("start: pargs=%p, ctx=%p, this=%p\n", pargs, ctx, pargs->thisptr);

        // save pargs in this for freeing later
        duk_push_pointer(ctx, pargs);
        duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("pargs"));

    }
    else
        RP_THROW(ctx, "forkpty.on: event '%s' is unknown", evname);


    return 1;
}

duk_ret_t duk_rp_forkpty_resize(duk_context *ctx)
{
    int fd;
    struct winsize ws={0};

    ws.ws_col=(unsigned short) REQUIRE_POSINT(ctx, 0, "forkpty.resize: First parameter must be a positive integer (width)");
    ws.ws_row=(unsigned short) REQUIRE_POSINT(ctx, 1, "forkpty.resize: Second parameter must be a positive integer (height)");

    duk_push_this(ctx);
    if(!duk_get_prop_string(ctx,-1,DUK_HIDDEN_SYMBOL("fildes")) )
    {
        RP_THROW(ctx, "forkpty.resize: internal error retrieving file descriptor");
    }
    fd=duk_get_int(ctx, -1);
#ifdef _WIN32
    rpc_pty_resize(fd, ws.ws_col, ws.ws_row);
#else
    ioctl(fd, TIOCSWINSZ, &ws);
#endif
    return 0;
}

duk_ret_t duk_rp_forkpty(duk_context *ctx)
{
    int fd, append=0;
    pid_t pid;
    duk_size_t nargs = duk_get_top(ctx), start=1;
    char **args=NULL, **env=NULL;
    const char *path=REQUIRE_UTF8(ctx,0, "forkpty: filename (String) required as first parameter");

    if(duk_is_object(ctx, 1) && duk_has_prop_string(ctx, 1, "env")) {
        //options here currently only include env and appendEnv
        if(duk_get_prop_string(ctx, 1, "appendEnv"))
        {
            append=REQUIRE_BOOL(ctx, -1, "forkpty: option 'appendEnv' must be a Boolean");
        }
        duk_pop(ctx);

        duk_get_prop_string(ctx, 1, "env");
        env=make_env(ctx, append);
        start=2; //skip the options at idx 1
    }

    REMALLOC(args, sizeof(char*) * 2);
    args[0]=(char*)path;
    args[1]=NULL;

    if(nargs > 0)
    {
        int i=1;
        REMALLOC(args, sizeof(char*) * (nargs+2) );

        while(start<nargs)
        {
            if ( duk_is_object(ctx, (duk_idx_t)start) )
                duk_rp_json_encode_utf8(ctx, (duk_idx_t) start);
            args[i++] = (char*) duk_rp_safe_to_utf8_string(ctx, (duk_idx_t) start);
            start++;
        }
        args[i]=NULL;
    }

#ifdef _WIN32
    /* No fork: the program starts in a pseudo console (ConPTY), and fd is a
       socket carrying the console's output and keyboard input; see
       rpc_pty_spawn() in src/compat/win.  It reads EOF once the program
       has exited, where a Linux pty reads EIO. */
    pid = rpc_pty_spawn(path, args, env, 0, 0, &fd);
    if (pid == -1) {
        int e = errno;
        free_made_env(env);
        if(args) free(args);
        RP_THROW(ctx, "forkpty: could not start '%s': %s", path, strerror(e));
        return 0;
    }
#else
    pid = forkpty (&fd, 0, 0, 0);
#endif
    if (pid == 0) {
#ifndef _WIN32
        rp_close_fds_except(NULL, 0);   /* the pty is its stdin/stdout/stderr */
#endif
        if(env)
            execvpe(path, args, env);
        else
            execvp(path, args);
        _exit (1);
    } else if (pid == -1) {
        free_made_env(env);
        if(args) free(args);
        RP_THROW(ctx, "forkpty: Failed to fork new process");
        return 0;
    } else {

        int flags = fcntl(fd, F_GETFL, 0);

        fcntl(fd, F_SETFL, flags | O_NONBLOCK);

#ifndef _WIN32  /* a ConPTY has no termios */
        {
        struct termios attrs, orig;

        tcgetattr(fd,&orig); // ==-1, fail
        attrs=orig;
        /* input modes: no break, no CR to NL, no parity check, no strip char,
             * no start/stop output control. */
        //attrs.c_iflag &= ~(BRKINT | ICRNL | INPCK | ISTRIP | IXON);
            /* output modes - disable post processing */
        //    attrs.c_oflag &= ~(OPOST);
            /* control modes - set 8 bit chars */
            attrs.c_cflag |= (CS8);
            /* local modes - choing off, canonical off, no extended functions,
             * no signal chars (^Z,^C) */
        //    attrs.c_lflag &= ~(ECHO | ICANON | IEXTEN | ISIG);
            /* control chars - set return condition: min number of bytes and timer.
             * We want read to return every single byte, without timeout. */
        //    attrs.c_cc[VMIN] = 1; attrs.c_cc[VTIME] = 0; /* 1 byte, no timer */
//        attrs.c_lflag &= ~ECHO;


        tcsetattr(fd, TCSAFLUSH, &attrs);
        }
#endif

        duk_push_object(ctx);
        duk_push_int(ctx,fd);
        duk_put_prop_string(ctx,-2,DUK_HIDDEN_SYMBOL("fildes") );

        // pid read only
        duk_push_string(ctx,"pid");
        duk_push_int(ctx, (int)pid);
        duk_def_prop(ctx, -3, DUK_DEFPROP_HAVE_VALUE | DUK_DEFPROP_CLEAR_WRITABLE | DUK_DEFPROP_SET_ENUMERABLE| DUK_DEFPROP_SET_CONFIGURABLE);

        //duk_push_c_function(ctx, duk_rp_fclose, 2);
        //duk_set_finalizer(ctx, -2);

        //duk_push_int(ctx, (int)pid);
        //duk_put_prop_string(ctx,-2, "pid" );

        duk_push_c_function(ctx, duk_rp_forkpty_resize,2);
        duk_put_prop_string(ctx,-2,"resize");

        duk_push_c_function(ctx, duk_rp_forkpty_write,2);
        duk_put_prop_string(ctx,-2,"write");

        duk_push_c_function(ctx, duk_rp_forkpty_read,3);
        duk_put_prop_string(ctx,-2,"read");

        duk_push_c_function(ctx, duk_rp_forkpty_on,4);
        duk_put_prop_string(ctx,-2,"on");

        duk_push_c_function(ctx, duk_rp_forkpty_close,0);
        duk_put_prop_string(ctx,-2,"close");

        free_made_env(env);
        if(args) free(args);

        return 1;
/*
        err:
        RP_THROW(ctx, "error opening file '%s': %s", path, strerror(errno));
        free_made_env(env);
        if(args) free(args);
        return 0;
*/
    }
}

typedef struct {
    int              partochild[2];
    int              childtopar[2];
    struct event    *e;
    pid_t            parent;
    pid_t            child;
    pthread_mutex_t *lock;
} pipeinfo;

static duk_ret_t rp_fork_daemon(duk_context *ctx, int do_daemon)
{
    pid_t pid, pid2;
    duk_idx_t i, top=duk_get_top(ctx);
    pipeinfo *p;
    char *fname=do_daemon?"daemon":"fork";
    int child2par[2]={0};

#ifdef _WIN32
    /* A forked child continues with a copy of this process, which Windows
       cannot make.  Use exec(), shell() or forkpipe() to run a program. */
    (void)pid; (void)pid2; (void)i; (void)top; (void)p; (void)child2par;
    RP_THROW(ctx, "%s() is not supported on Windows; use exec(), shell() or forkpipe() to run a separate program", fname);
#endif

    for(i=0;i<top;i++)
    {
        if(!duk_get_prop_string(ctx, i, DUK_HIDDEN_SYMBOL("pipeinfo")))
            RP_THROW(ctx, "%s() - argument(s) must be currently open pipe/pipes created with rampart.utils.pipe()", fname);
        p=duk_get_pointer(ctx,-1);
        if(!p)
            RP_THROW(ctx, "%s() - argument(s) must be currently open pipe/pipes created with rampart.utils.pipe()", fname);
        duk_pop(ctx);
        if(p->child != -1)
            RP_THROW(ctx, "%s() cannot use pipe provided in argument %d.  Already in use with child (pid:%d)", fname, (int)i+1, (int)p->child);
    }

    if (do_daemon)
    {
        if(pipe(child2par) == -1)
        RP_THROW(ctx, "%s() - error creating pipe while forking: %s", fname, strerror(errno));
    }

    /* Hold every lock across the check and the fork.  A closing thread has
       already dropped IN_USE but may still hold THRLOCK while its exit
       callbacks run; forking then hands the child a lock it can never get. */
    rp_claim_all_locks();

    if(get_thread_count(NULL)>1) //shopping for sheets?
    {
        rp_unlock_all_locks(1);
        if (do_daemon)
        {
            close(child2par[0]);
            close(child2par[1]);
        }
        RP_THROW(ctx, "Cannot fork with active threads");
    }

    pid=fork();

    /* Release at once on both sides.  rp_lock() is not recursive and waits on
       the fork lock, so nothing below may take a lock while these are held. */
    rp_unlock_all_locks(pid == 0 ? 0 : 1);

    if(pid<0)
    {
        if (do_daemon)
        {
            close(child2par[0]);
            close(child2par[1]);
        }
        RP_THROW(ctx, "%s() - error forking: %s", fname, strerror(errno));
    }

    if(pid == 0) //child
    {
        if(do_daemon)
        {
            close(child2par[0]);
            if (setsid()==-1)
            {
                pid2=-1;
                write(child2par[1], &pid2, sizeof(pid_t));
                exit(0);
            }
            pid2=fork();
            if(pid2) // -1 or pid - fork error or child(intermediary/parent of grandchild)
            {
                write(child2par[1], &pid2, sizeof(pid_t));
                exit(0);  //child exits, grandchild lives on below
            }

            //else grandchild
            close(0);
            close(1);
            close(2);
        }

        //child (or grandchild if do_daemon)
        event_reinit(get_current_thread()->base);
        for(i=0;i<top;i++)
        {
            duk_get_prop_string(ctx, i, DUK_HIDDEN_SYMBOL("pipeinfo"));
            p=duk_get_pointer(ctx,-1);
            duk_pop(ctx);
            close(p->partochild[1]);
            p->partochild[1]=-1;
            close(p->childtopar[0]);
            p->childtopar[0]=-1;
            fcntl(p->partochild[0], F_SETFL, 0);
            p->child=getpid();
        }
    }
    else
    {
        //parent
        if(do_daemon) //get pid of grandchild
        {
            int nread=0;
            pid_t mid=pid;   // the intermediate child: ours to reap
            close(child2par[1]);

            nread = read(child2par[0], &pid, sizeof(pid_t));
            close(child2par[0]);

            /* reap the intermediate child, not the grandchild (not our child) */
            waitpid(mid, NULL, 0);

            if(nread != sizeof(pid_t) || pid<0)
                RP_THROW(ctx, "daemon() - fork failed");
        }
        for(i=0;i<top;i++)
        {
            duk_get_prop_string(ctx, i, DUK_HIDDEN_SYMBOL("pipeinfo"));
            p=duk_get_pointer(ctx,-1);
            duk_pop(ctx);
            close(p->partochild[0]);
            p->partochild[0]=-1;
            close(p->childtopar[1]);
            p->childtopar[1]=-1;
            fcntl(p->childtopar[0], F_SETFL, 0);
            p->child=pid;
        }
    }

    duk_push_int(ctx, (int)pid);

    return 1;
}

static duk_ret_t rp_fork(duk_context *ctx)
{
    return rp_fork_daemon(ctx,0);
}

static duk_ret_t rp_daemon(duk_context *ctx)
{
    return rp_fork_daemon(ctx,1);
}


#define PLOCK_LOCK RP_PTLOCK(p->lock);
#define PLOCK_UNLOCK RP_PTUNLOCK(p->lock);

static duk_ret_t rp_pipe_doclose(duk_context *ctx, int is_finalizer)
{
    pipeinfo *p=NULL;
    pid_t pid=getpid();

    if(!duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("pipeinfo")))
        return 0;

    p=duk_get_pointer(ctx, -1);
    if(!p)
        return 0;

    if(p->lock)
        free(p->lock);

    if(p->parent == pid)
    {
        if(p->childtopar[0] > 0)
            close(p->childtopar[0]);
        if(p->partochild[1] > 0)
            close(p->partochild[1]);
    }
    else if(p->child == pid)
    {
        if(p->partochild[0] > 0)
            close(p->partochild[0]);
        if(p->childtopar[1] > 0)
            close(p->childtopar[1]);
    }
    else if(!is_finalizer)
    {
        RP_THROW(ctx,
            "pipe.read - cannot close pipe created for a different parent or child (parentpid:%d, childpid:%d, curpid%d)",
            p->parent, p->child, pid);
    }

    if(p->e)
    {
        event_del(p->e);
        event_free(p->e);
    }

    free(p);

    duk_push_pointer(ctx, NULL);
    duk_put_prop_string(ctx, -3, DUK_HIDDEN_SYMBOL("pipeinfo"));

    return 0;
}

static duk_ret_t rp_pipe_closer(duk_context *ctx)
{
    duk_push_this(ctx);
    return rp_pipe_doclose(ctx, 0);
}

static duk_ret_t rp_pipe_finalizer(duk_context *ctx)
{
    return rp_pipe_doclose(ctx, 1);
}

static duk_ret_t rp_pipe_write(duk_context *ctx)
{
    pipeinfo *p;
    int writer;
    pid_t pid=getpid();
    void *buf;
    duk_size_t len;
    size_t blen;

    //wrap val in object for cbor
    duk_push_object(ctx);
    duk_insert(ctx, 0);
    duk_put_prop_string(ctx, -2, "value");

    duk_push_this(ctx);

    duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("pipeinfo"));
    p=duk_get_pointer(ctx, -1);
    if(!p)
        RP_THROW(ctx, "pipe.write() - error: pipe was closed");

    if(p->parent == pid)
        writer=p->partochild[1];
    else if(p->child == pid)
        writer=p->childtopar[1];
    else
    {
        RP_THROW(ctx,
            "pipe.write - cannot write from pipe created for a different parent or child (parentpid:%d, childpid:%d, curpid%d)",
            p->parent, p->child, pid);
        return 0; //for gcc warnings
    }

    duk_cbor_encode(ctx, 0, 0);
    buf = duk_require_buffer_data(ctx, 0, &len);
    blen=(size_t)len;

    PLOCK_LOCK
    if(write(writer, &blen, sizeof(size_t)) ==-1)
    {
        PLOCK_UNLOCK
        RP_THROW(ctx, "failed to write to pipe");
    }
    if(write(writer, buf, blen) ==-1)
    {
        PLOCK_UNLOCK
        RP_THROW(ctx, "failed to write to pipe");
    }
    PLOCK_UNLOCK;
    duk_push_int(ctx, (int)len + sizeof(size_t));
    return 1;
}



static void pipe_read_ev(evutil_socket_t fd, short events, void *arg)
{
    pid_t pid=getpid();
    size_t len=0;
    void *buf;
    char pipeid[32];
    duk_context *ctx = get_current_thread()->ctx;
    pipeinfo *p=(pipeinfo*)arg;
    duk_idx_t top=duk_get_top(ctx);
    const char *errmsg="";
    ssize_t read_ret=0, ir=0;
    int readerr=0;
    duk_idx_t pipe_stash_idx;

    PLOCK_LOCK
    read_ret= read(fd, &len, sizeof(size_t));

    snprintf(pipeid, 32, "%p", p);


    duk_push_global_stash(ctx);
    // these should never happen.  But if it does, there is no
    // callback to call, so print to stderr instead.
    if(!duk_get_prop_string(ctx, -1, "pipecbs"))
    {
        errmsg="internal pipe info not found";
        goto err;
    }
    pipe_stash_idx=duk_get_top_index(ctx);

    if(!duk_get_prop_string(ctx, pipe_stash_idx, pipeid))
    {
        errmsg="pipe callback not found";
        goto err;
    }

    if(read_ret != sizeof(size_t))
    {
        //duk_push_object(ctx);
        duk_push_undefined(ctx);//first arg
        if(read_ret==-1)
            duk_push_sprintf(ctx, "pipe.read - Error reading: %s", strerror(errno));
        else if (read_ret==0)
        {
            if (p->parent == pid)
                duk_push_string(ctx, "pipe.read - pipe was closed by child");
            else if (p->child == pid)
                duk_push_string(ctx, "pipe.read - pipe was closed by parent");
        }
        else
            duk_push_string(ctx, "pipe.read - full data not read, closing pipe");
        //duk_put_prop_string(ctx, -2, "error");
        readerr=1;
        PLOCK_UNLOCK
        goto docall;
    }

    buf=duk_push_buffer(ctx, (duk_size_t)len, 0);
    read_ret = 0;
    while( (read_ret += (ir=read(fd, buf+read_ret, len-read_ret))) < len  )
        if(ir==-1) break;

    PLOCK_UNLOCK
    if(ir==-1 || read_ret != len)
    {
        duk_remove(ctx, -1);
        duk_push_undefined(ctx);//first arg
        if(read_ret==-1)
            duk_push_sprintf(ctx, "pipe.read - Error reading: %s", strerror(errno));
        else if (read_ret==0)
        {
            if (p->parent == pid)
                duk_push_string(ctx, "pipe.read - pipe was closed by child");
            else if (p->child == pid)
                duk_push_string(ctx, "pipe.read - pipe was closed by parent");
        }
        else
            duk_push_string(ctx, "pipe.read - full data not read, closing pipe");
        readerr=1;
        goto docall;
    }

    duk_push_string(ctx, "CBOR.decode");
    duk_eval(ctx);
    duk_pull(ctx, -2);

    // this will not produce an error in a js file, so don't user rp_push_error()
    if(duk_pcall(ctx, 1))
    {
        const char *errmsg;
        if (duk_is_error(ctx, -1) )
        {
            if(!duk_get_prop_string(ctx, -1, "duktape_stack"))
            {
                duk_pop(ctx);
                duk_get_prop_string(ctx, -1, "stack");
            }
            duk_remove(ctx, -2); //err obj
            errmsg = duk_get_string(ctx, -1);
        }
        else if (duk_is_string(ctx, -1))
            errmsg = duk_get_string(ctx, -1);
        else
        {
            errmsg = duk_push_string(ctx, "unknown error");
            duk_remove(ctx, -2); //whatever the non-string, non-error is.
        }
        duk_push_undefined(ctx);
        duk_push_sprintf(ctx, "pipe.onRead - error decoding cbor: %s", errmsg);
        duk_remove(ctx, -3);// the errmsg string
        goto docall;
    }


    duk_get_prop_string(ctx, -1, "value");
    duk_replace(ctx, -2);
    duk_push_undefined(ctx);

    docall:
    if(duk_pcall(ctx, 2))
    {
        errmsg = rp_push_error(ctx, -1, "pipe.onRead:", rp_print_error_lines);
        goto err_no_unlock;
    }

    if(!readerr) // no error
    {
        duk_set_top(ctx, top);
        return;
    }
    else  //err requiring close of pipe
    {
        closeend:

        event_del(p->e);
        event_free(p->e);
        p->e=NULL;

        duk_del_prop_string(ctx, pipe_stash_idx, pipeid);

        if(p->parent == pid)
        {
            if(p->childtopar[0]>0)
            {
                close(p->childtopar[0]);
                p->childtopar[0]=-1;
            }
            if(p->partochild[1]>0)
            {
                close(p->partochild[1]);
                p->partochild[1]=-1;
            }
        }
        else
        {
            if(p->partochild[0]>0)
            {
                close(p->partochild[0]);
                p->partochild[0]=-1;
            }
            if(p->childtopar[1]>0)
            {
                close(p->childtopar[1]);
                p->childtopar[1]=-1;
            }
        }
        duk_set_top(ctx, top);
        return;
    }

    // err and no callback found, or (more likely) callback is the error.
    err:
    PLOCK_UNLOCK

    err_no_unlock:
    fprintf(stderr, "pipe.onRead - error in event: %s\n", errmsg);
    if(readerr)
        goto closeend;
    duk_set_top(ctx, top);
}

static duk_ret_t rp_pipe_onread(duk_context *ctx)
{
    char pipeid[32];
    pipeinfo *p;
    int reader;
    pid_t pid=getpid();
    REQUIRE_FUNCTION(ctx,0,"pipe.onRead - argument must be a function");

    duk_push_this(ctx);
    duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("pipeinfo"));
    p=duk_get_pointer(ctx, -1);
    if(!p)
        RP_THROW(ctx, "pipe.onRead() - error: pipe was closed");


    if(p->parent == pid)
        reader=p->childtopar[0];
    else if(p->child == pid)
        reader=p->partochild[0];
    else
    {
        RP_THROW(ctx,
            "pipe.onRead - cannot use pipe created for a different parent or child (parentpid:%d, childpid:%d, curpid%d)",
            p->parent, p->child, pid);
        return 0; //for gcc warnings
    }
    snprintf(pipeid,32, "%p", p);

    duk_push_global_stash(ctx);

    if(!duk_get_prop_string(ctx, -1, "pipecbs"))
    {
        duk_pop(ctx);
        duk_push_object(ctx);
        duk_dup(ctx, -1);
        duk_put_prop_string(ctx, -3, "pipecbs");
    }
    duk_pull(ctx, 0);
    duk_put_prop_string(ctx, -2, pipeid);
    p->e=event_new(get_current_thread()->base, reader, EV_READ | EV_PERSIST, pipe_read_ev, p);
    event_add(p->e, NULL);

    return 0;
}

static duk_ret_t rp_pipe_read(duk_context *ctx)
{
    pipeinfo *p;
    int reader;
    pid_t pid=getpid();
    size_t len;
    void *buf;
    ssize_t read_ret=0, ir=0;
    int have_func=0;
    duk_idx_t errmsg_idx=-1;

    if(!duk_is_undefined(ctx, 0))
    {
        REQUIRE_FUNCTION(ctx, 0, "pipe.read - argument must be a function or undefined (ommitted)");
        have_func=1;
    }

    duk_push_this(ctx);
    duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("pipeinfo"));
    p=duk_get_pointer(ctx, -1);
    if(!p)
    {
        duk_push_string(ctx, "pipe.read() - pipe was closed");
        errmsg_idx=duk_get_top_index(ctx);
        goto returnerr;
    }
    if(p->parent == pid)
        reader=p->childtopar[0];
    else if(p->child == pid)
        reader=p->partochild[0];
    else
    {
        duk_push_sprintf(ctx,
            "pipe.read - cannot use pipe created for a different parent or child (parentpid:%d, childpid:%d, curpid%d)",
            p->parent, p->child, pid);
        errmsg_idx=duk_get_top_index(ctx);
        goto returnerr;
    }

    if(reader==-1)
    {
        duk_push_string(ctx, "pipe.read - pipe was closed by child");
        errmsg_idx=duk_get_top_index(ctx);
        goto returnerr;
    }

    if(have_func) //set up for user callback function call
        duk_dup(ctx, 0);

    // eval & pcall is the only (easy?) way to catch cbor decode errors
    duk_push_string(ctx, "CBOR.decode");
    duk_eval(ctx);

    PLOCK_LOCK
    read_ret = read(reader, &len, sizeof(size_t));
    if(read_ret != sizeof(size_t))
        goto closepipeerr;

    // this shouldn't happen if ret_read == sizeof(size_t)
    if(!len)
        goto closepipeerr;


    buf=duk_push_buffer(ctx, (duk_size_t)len, 0);

    read_ret = 0;
    while( (read_ret += (ir=read(reader, buf+read_ret, len-read_ret))) < len  )
        if(ir==-1) break;

    if(read_ret != len)
        goto closepipeerr;

    PLOCK_UNLOCK
    if(duk_pcall(ctx, 1))
    {
        const char *errmsg;
        if (duk_is_error(ctx, -1) )
        {
            if(!duk_get_prop_string(ctx, -1, "duktape_stack"))
            {
                duk_pop(ctx);
                duk_get_prop_string(ctx, -1, "stack");
            }
            duk_remove(ctx, -2); //err obj
            errmsg = duk_get_string(ctx, -1);
        }
        else if (duk_is_string(ctx, -1))
            errmsg = duk_get_string(ctx, -1);
        else
        {
            errmsg = duk_push_string(ctx, "unknown error");
            duk_remove(ctx, -2); //whatever the non-string, non-error is.
        }
        duk_push_undefined(ctx);
        duk_push_sprintf(ctx, "pipe.read - error decoding cbor: %s", errmsg);
        duk_remove(ctx, -3);// the old errmsg string
        errmsg_idx=duk_get_top_index(ctx); //the new message
        goto returnerr;
    }

    if(have_func)
    {
        duk_get_prop_string(ctx, -1, "value");
        duk_remove(ctx, -2);
        duk_push_undefined(ctx);
        duk_call(ctx, 2);
        return 0;
    }

    // no callback, just return {value: myPipedVal}
    return 1;

    closepipeerr:
    PLOCK_UNLOCK
    if(read_ret==-1)
        duk_push_sprintf(ctx, "pipe.read - Error reading: %s", strerror(errno));
    else if(read_ret==0)
    {
        if(p->parent == pid)
            duk_push_string(ctx, "pipe.read - pipe was closed by child");
        else
            duk_push_string(ctx, "pipe.read - pipe was closed by parent");
    }
    else
        duk_push_string(ctx, "pipe.read - full data not read, closing pipe");

    errmsg_idx=duk_get_top_index(ctx);

    if(p->parent == pid)
    {
        close(p->childtopar[0]);
        p->childtopar[0]=-1;
        close(p->partochild[1]);
        p->partochild[1]=-1;
    }
    else
    {
        close(p->partochild[0]);
        p->partochild[0]=-1;
        close(p->childtopar[1]);
        p->childtopar[1]=-1;
    }

    returnerr:
    if(!have_func)
    {
        duk_push_object(ctx);
        duk_pull(ctx, errmsg_idx);
        duk_put_prop_string(ctx, -2, "error");
        return 1;
    }
    duk_dup(ctx, 0);
    duk_push_undefined(ctx);
    duk_pull(ctx, errmsg_idx);
    duk_call(ctx, 2);
    return 0;

}

static duk_ret_t rp_newpipe(duk_context *ctx)
{
    pipeinfo *p=NULL;

    REMALLOC(p, sizeof(pipeinfo));

    p->e=NULL;
    p->parent=getpid();
    p->child=-1;
    p->lock=NULL;

    REMALLOC(p->lock, sizeof(pthread_mutex_t));
    RP_PTINIT(p->lock);

    if (pipe(p->partochild) == -1 || pipe(p->childtopar) == -1)
    {
        free(p);
        RP_THROW(ctx, "error creating pipe: %s", strerror(errno));
    }

    duk_push_object(ctx);
    duk_push_pointer(ctx, (void*)p);
    duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("pipeinfo"));

    duk_push_c_function(ctx, rp_pipe_write, 1);
    duk_put_prop_string(ctx, -2, "write");

    duk_push_c_function(ctx, rp_pipe_onread, 2);
    duk_put_prop_string(ctx, -2, "onRead");

    duk_push_c_function(ctx, rp_pipe_read, 1);
    duk_put_prop_string(ctx, -2, "read");

    duk_push_c_function(ctx, rp_pipe_closer, 0);
    duk_put_prop_string(ctx, -2, "close");

    duk_push_c_function(ctx, rp_pipe_finalizer, 1);
    duk_set_finalizer(ctx, -2);
    return 1;
}

/* **************************\
|*     TIMEZONE             *|
\****************************/

rp_timezones *rp_system_tz=NULL;

static const char * push_tzone(duk_context *ctx, rp_tz_zone *mzone)
{
    char *name;
    rp_tz_zone_entry *zone =  rp_tz_get_entry(mzone, &name);
    duk_uarridx_t tidx;
    duk_idx_t abbr_idx,
              zidx = duk_push_object(ctx); //zone entry

    if(strcmp(name, zone->timezone_name))
    {
        duk_push_string(ctx, zone->timezone_name);
        duk_put_prop_string(ctx, zidx, "linkedFrom");
    }

    duk_push_string(ctx, name);
    duk_put_prop_string(ctx, zidx, "name");

    abbr_idx=duk_push_array(ctx);
    duk_dup(ctx, -1);
    //list this first in a printout
    duk_put_prop_string(ctx, zidx, "abbreviations");

    for (tidx=0; tidx < zone->typecnt; tidx++) {
        duk_push_object(ctx);
        duk_push_string(ctx, &zone->abbrs[zone->ttinfo[tidx].abbrind]);
        duk_put_prop_string(ctx, -2, "Abbreviation");

        duk_push_int(ctx, zone->ttinfo[tidx].gmtoff);
        duk_put_prop_string(ctx, -2, "UTCOffset");

        duk_push_boolean(ctx, zone->ttinfo[tidx].isdst);
        duk_put_prop_string(ctx, -2, "isDST");

        duk_put_prop_index(ctx, abbr_idx, tidx);
    }

    duk_push_array(ctx);
    for (tidx=0; tidx < zone->timecnt; tidx++) {
        double d = (double) zone->transitions[tidx];
        duk_push_object(ctx);

        duk_get_global_string(ctx, "Date");
        duk_push_number(ctx, 1000 * d);
        duk_new(ctx, 1);
        duk_put_prop_string(ctx, -2, "transitionDate");

        duk_get_prop_index(ctx, abbr_idx, (duk_uarridx_t)zone->types[tidx]);
        duk_put_prop_string(ctx, -2, "transition");

        duk_put_prop_index(ctx, -2, tidx);
    }
    duk_put_prop_string(ctx, zidx, "transitions");
    duk_remove(ctx, abbr_idx);

    return (const char *) name;
}

static const char * push_abbr(duk_context *ctx, rp_tz_abbr *abbr_s)
{
    int j=0;

    duk_push_object(ctx);

    duk_push_boolean(ctx, abbr_s->ambiguous);
    duk_put_prop_string(ctx, -2, "ambiguous");

    duk_push_array(ctx);
    for(j=0;j<abbr_s->nentries;j++)
    {
        int offset  = abbr_s->gmtoffs[j],
            offhour = offset/3600,
            offmin  = offset - offhour * 3600;

        if(offmin<0) offmin *= -1;

        duk_push_object(ctx);

        duk_push_int(ctx, offset);
        duk_put_prop_string(ctx, -2, "offset");

        duk_push_sprintf(ctx, "%+02d:%02d", offhour, offmin);
        duk_put_prop_string(ctx, -2, "offsetString");

        duk_push_string(ctx, abbr_s->tz_zones[j]->timezone_name);
        duk_put_prop_string(ctx, -2, "zoneName");

        duk_push_int(ctx, (int) abbr_s->tz_indexes[j]);
        duk_put_prop_string(ctx, -2, "zoneAbbrIndex");

        duk_put_prop_index(ctx, -2, (duk_uarridx_t)j);
    }
    duk_put_prop_string(ctx, -2, "entries");

    return abbr_s->abbr;
}

static duk_ret_t find_zone(duk_context *ctx)
{
    rp_timezones *tz;
    rp_tz_zone *zone;
    const char *name = REQUIRE_STRING(ctx, 0, "timezone.findZone - argument must be a String(zone name)");

    duk_push_this(ctx);
    if(!duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("rp_tz_info")))
        RP_THROW(ctx, "Internal error getting timezone information");
    tz=duk_get_pointer(ctx, -1);
    duk_pop_2(ctx);

    zone = rp_tz_find_zone(tz, (char*)name);
    if(!zone)
        return 0;

    (void) push_tzone(ctx, zone);
    return 1;
}

static duk_ret_t find_abbr(duk_context *ctx)
{
    rp_timezones *tz;
    rp_tz_abbr *abbr_s;
    const char *name = REQUIRE_STRING(ctx, 0, "timezone.findAbbr - argument must be a String(zone name)");

    duk_push_this(ctx);
    if(!duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("rp_tz_info")))
        RP_THROW(ctx, "Internal error getting timezone information");
    tz=duk_get_pointer(ctx, -1);
    duk_pop_2(ctx);

    abbr_s = rp_tz_find_abbr(tz, (char*)name);
    if(!abbr_s)
        return 0;

    (void) push_abbr(ctx, abbr_s);
    return 1;
}


static duk_ret_t dump_tz(duk_context *ctx)
{
    rp_tz_zone *mzone;
    //duk_uarridx_t aidx=0;
    rp_timezones *tz;
    rp_tz_abbr *abbr_s;
    const char *name;

    duk_push_this(ctx);
    if(!duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("rp_tz_info")))
        RP_THROW(ctx, "Internal error getting timezone information");
    tz=duk_get_pointer(ctx, -1);
    duk_pop_2(ctx);

    duk_push_object(ctx); //ret
    duk_push_object(ctx); //zones

    rp_tz_foreach_zone(tz, mzone)
    {
        name=push_tzone(ctx, mzone);
        duk_put_prop_string(ctx, 1, name); //into zones

        //aidx++;
    }
    duk_put_prop_string(ctx, 0, "zones");

    duk_push_object(ctx);
    rp_tz_foreach_abbr(tz, abbr_s)
    {
        name = push_abbr(ctx, abbr_s);
        duk_put_prop_string(ctx, -2, name); //into abbreviations
    }
    duk_put_prop_string(ctx, 0, "abbreviations");

    duk_pull(ctx, 0);
    return 1;
}


static duk_ret_t load_tz_info(duk_context *ctx)
{
    const char *path=NULL, *stash_key=RP_TIMEZONE_PATH;
    rp_timezones *tz=NULL;
    int use_default=0;

    if(!duk_is_undefined(ctx, 0))
        stash_key = path = REQUIRE_UTF8(ctx, 0, "Timezones - first argument must be a String(path) or Undefined (for /usr/share/zoneinfo)");
    else
    {
        use_default=1;
    }

    duk_push_global_stash(ctx);
    if(!duk_get_prop_string(ctx, -1, "tzdata"))
    {
        duk_pop(ctx);
        duk_push_object(ctx);
        tz=rp_tz_load_timezones((char*)path);
        duk_push_pointer(ctx, tz);
        duk_put_prop_string(ctx, -2, stash_key);
        duk_put_prop_string(ctx, -2, "tzdata");
    }
    else
    {
        if(duk_get_prop_string(ctx, -1, stash_key))
        {
            tz=duk_get_pointer(ctx, -1);
            duk_pop(ctx);
        }
        else
        {
            duk_pop(ctx); //undef

            if(use_default)
            {
                if(rp_system_tz)
                    tz=rp_system_tz;
                else
                    tz=rp_system_tz=rp_tz_load_timezones((char*)path);
            }
            else
                tz=rp_tz_load_timezones((char*)path);

            duk_push_pointer(ctx, tz);
            duk_put_prop_string(ctx, -2, stash_key);
        }
    }

    duk_push_object(ctx); //ret
    duk_push_pointer(ctx, tz);
    duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("rp_tz_info"));

    duk_push_c_function(ctx, dump_tz,0);
    duk_put_prop_string(ctx, -2, "dump");

    duk_push_c_function(ctx, find_abbr,1);
    duk_put_prop_string(ctx, -2, "findAbbr");

    duk_push_c_function(ctx, find_zone,1);
    duk_put_prop_string(ctx, -2, "findZone");

    return 1;
}

/* for list sorted by diff from current tz of abbr->tz */
typedef struct {
    int32_t    diff;
    int32_t     ambiguous;
    char       *name;
    rp_tz_type *type;
}rp_abbr_match;

static int cmp_abbr_match(const void *a, const void *b)
{
    return (*(rp_abbr_match **)a)->diff - (*(rp_abbr_match **)b)->diff;
}

/*
   Get a list of matching timezones given a date and an abbreviation
   Search for the abbreviation.  If the date is valid for the found transition
   with that abbreviation, add it to the list.
   The return list is sorted by distance from the system timezone
*/

static rp_abbr_match **get_abbr_list(char *abbr_s, struct tm *dt_p, int *ambig, int *nrecs_p, char **match)
{
    time_t gmt=timegm(dt_p);
    int32_t local,
            lastdiff=-1,
            gm = (int32_t) gmt,
            systemlocaloffset = (int32_t)timegm(localtime(&gmt)) - gm;
    rp_tz_abbr *abbr;
    int i=0, nrec=0;
    rp_abbr_match **ret=NULL, *rec=NULL;
    char *name;

    if(!rp_system_tz)
        rp_system_tz = rp_tz_load_timezones(NULL);

    abbr = rp_tz_find_abbr_match(rp_system_tz, abbr_s, match);
    *ambig=0;

    if(!abbr)
    {
        if(nrecs_p)
            *nrecs_p=0;
        return NULL;
    }

    /*
    if(!abbr->ambiguous)
    {
        CALLOC(ret, sizeof(rp_abbr_match *) );
        CALLOC(rec, sizeof(rp_abbr_match) );
        rp_tz_zone_entry *zone = rp_tz_get_entry(abbr->tz_zones[0], &name);
        rec->diff=-1; //no need to sort
        rec->name = name;
        rec->type = &(zone->ttinfo[ abbr->tz_indexes[0] ]);

        ret[0]=rec;
        if(nrecs_p)
            *nrecs_p=1;
        return ret;
    }
    */
    //printf("%d entries\n", abbr->nentries);
    for(i=0;i<abbr->nentries;i++)
    {
        rp_tz_zone_entry *e = rp_tz_get_entry(abbr->tz_zones[i], &name);
        unsigned char idx = abbr->tz_indexes[i];
        int ntrans=e->timecnt, transidx=0;
        int32_t *trans = e->transitions, tzdiff;

        local = gm - e->ttinfo[idx].gmtoff; //get local time for this entry

        for(transidx=0; transidx<ntrans; transidx++)
        {
            // find the appropriate abbr for the given timedate
            if(
               trans[transidx] <= local  // date is after the transition
               &&
               (
                   transidx == ntrans-1 //it is the last transition
                   ||
                   trans[transidx+1] > local // date is before the next transition
               )
            )
            {
                break;
            }
        }

        // time not found
        if(transidx==ntrans)
        {
            //printf("not found\n");
            continue;
        }

        if( e->types[transidx] != idx)
        {
            // index doesnt match. Probably mixed up, e.g. PST and PDT
            // or its the wrong zone file
            // or the time range found from the transition in this zone file has a different abbreviation
            //printf("error, %s idx %d doesn't match\n", e->timezone_name, idx);
            continue;
        }

        REMALLOC(ret, (nrec + 1) * sizeof(rp_abbr_match *) );
        CALLOC(rec, sizeof(rp_abbr_match) );
        ret[nrec] = rec;
        nrec++;

        rec->type = &(e->ttinfo[ idx ]);
        rec->name = name;

        //printf("off = %d - %d = %d\n", rec->type->gmtoff, systemlocaloffset, rec->type->gmtoff - systemlocaloffset);
        tzdiff = rec->type->gmtoff - systemlocaloffset;
        // only set ambig if a valid tz offset differs, unlike abbr->ambiguous
        if(lastdiff!=-1 && lastdiff != tzdiff)
            *ambig=1;

        if(tzdiff<0) tzdiff*=-1;
        rec->diff = tzdiff;


        lastdiff= tzdiff;
    }

    if (ret && nrec > 1)
        qsort(ret, nrec, sizeof(rp_abbr_match *), cmp_abbr_match);

    if(nrecs_p)
        *nrecs_p=nrec;

    return ret;
}

/*
static struct tm * to_local(struct tm *t)
{
    time_t g;
    long off = t->tm_gmtoff;

    t->tm_isdst=-1;
    g=timegm(t) - off;

    t=localtime_r(&g,t);
    return t;
}
*/

#define N_DATE_FORMATS 6
#define N_DATE_FORMATS_W_OFFSET 2
static char *dfmts[N_DATE_FORMATS] = {
    "%Y-%m-%d %H:%M:%S %z",
    "%A %B %d %H:%M:%S %Y %z",
    "%Y-%m-%d %H:%M:%S",
    "%A %B %d %H:%M:%S %Y",
    "%Y-%m-%dT%H:%M:%S ",    //javascript style from console.log(new Date()). space is for erased '.123Z' below
    "%c"
};

/* extended formats */
#define EN_DATE_FORMATS 87
static char *edfmts[EN_DATE_FORMATS] = {
    // standard
    "%Y-%m-%d %I:%M:%S %p %z",          //  0: 1999-12-31 11:59:59 pm -0800
    "%A %B %d %I:%M:%S %p %Y %z",       //  1: Fri Dec 31 11:59:59 pm 1999 -0800
    "%Y-%m-%d %I:%M:%S %p",             //  2: 1999-12-31 11:59:59 pm
    "%A %B %d %I:%M:%S %p %Y",          //  3: Fri Dec 31 11:59:59 pm 1999
    "%Y-%m-%d %H:%M:%S %z",             //  4: 1999-12-31 23:59:59 -0800
    "%A %B %d %H:%M:%S %Y %z",          //  5: Fri Dec 31 23:59:59 1999 -0800
    "%Y-%m-%d %H:%M:%S",                //  6: 1999-12-31 23:59:59
    "%A %B %d %H:%M:%S %Y",             //  7: Fri Dec 31 23:59:59 1999
    "%Y-%m-%dT%H:%M:%S ",               //  8: javascript style from console.log(new Date()). space is for erased '.123Z' below
    "%A %d %B %Y %I:%M:%S %p %z",       //  9: Thu 24 Jul 2025 12:21:25 AM -0800
    "%A %d %B %Y %I:%M:%S %p",          // 10: Thu 24 Jul 2025 12:21:25 AM
    "%A %d %B %Y %H:%M:%S %z",          // 11: Thu 24 Jul 2025 00:21:25 -0800
    "%A %d %B %Y %H:%M:%S",             // 12: Thu 24 Jul 2025 00:21:25
    // RFC 2822 / HTTP date format (day name with comma)
    "%A, %d %b %Y %H:%M:%S %z",         // 13: Wed, 04 Mar 2026 22:02:08 +0000
    "%A, %d %b %Y %H:%M:%S",            // 14: Wed, 04 Mar 2026 22:02:08
    "%A, %d %b %Y %H:%M %z",            // 15: Wed, 04 Mar 2026 22:02 +0000
    "%A, %d %b %Y %H:%M",               // 16: Wed, 04 Mar 2026 22:02
    // standard without seconds
    "%Y-%m-%d %I:%M %p %z",             // 17: 1999-12-31 11:59 pm -0800
    "%A %B %d %I:%M %p %Y %z",          // 18: Fri Dec 31 11:59 pm 1999 -0800
    "%Y-%m-%d %I:%M %p",                // 19: 1999-12-31 11:59 pm
    "%A %B %d %I:%M %p %Y",             // 20: Fri Dec 31 11:59 pm 1999
    "%Y-%m-%d %H:%M %z",                // 21: 1999-12-31 23:59 -0800
    "%A %B %d %H:%M %Y %z",             // 22: Fri Dec 31 23:59 1999 -0800
    "%Y-%m-%d %H:%M",                   // 23: 1999-12-31 23:59
    "%A %B %d %H:%M %Y",                // 24: Fri Dec 31 23:59 1999
    "%A %d %B %Y %I:%M %p %z",          // 25: Thu 24 Jul 2025 12:21 AM -0800
    "%A %d %B %Y %I:%M %p",             // 26: Thu 24 Jul 2025 12:21 AM
    "%A %d %B %Y %H:%M %z",             // 27: Thu 24 Jul 2025 00:21 -0800
    "%A %d %B %Y %H:%M",                // 28: Thu 24 Jul 2025 00:21
    // locale dependent:
    "%x %r %z",                         // 29: date varies, time: 11:59:59 pm -0800
    "%x %r",                            // 30: date varies, time: 11:59:59 pm
    "%c",                               // 31: varies
    "%x %X %z",                         // 32: varies
    "%x %X",                            // 33: varies
    // others: Mon DD time Year
    "%b %e %I:%M:%S %p %Y %z",          // 34: Dec 31 11:59:59 pm 1999 -0800
    "%b %e %I:%M:%S %p %Y",             // 35: Dec 31 11:59:59 pm 1999
    "%b %e %I:%M %p %Y %z",             // 36: Dec 31 11:59 pm 1999 -0800
    "%b %e %I:%M %p %Y",                // 37: Dec 31 11:59 pm 1999
    "%b %e %H:%M:%S %Y %z",             // 38: Dec 31 23:59:59 1999 -0800
    "%b %e %H:%M:%S %Y",                // 39: Dec 31 23:59:59 1999
    "%b %e %H:%M %Y %z",                // 40: Dec 31 23:59 1999 -0800
    "%b %e %H:%M %Y",                   // 41: Dec 31 23:59 1999
    "%b %e %Y %z",                      // 42: Dec 31 1999 -0800
    "%b %e %Y",                         // 43: Dec 31 1999
    // others: DD Mon time Year
    "%e %b %I:%M:%S %p %Y %z",          // 44: 31 Dec 11:59:59 pm 1999 -0800
    "%e %b %I:%M:%S %p %Y",             // 45: 31 Dec 11:59:59 pm 1999
    "%e %b %I:%M %p %Y %z",             // 46: 31 Dec 11:59 pm 1999 -0800
    "%e %b %I:%M %p %Y",                // 47: 31 Dec 11:59 pm 1999
    "%e %b %H:%M:%S %Y %z",             // 48: 31 Dec 23:59:59 1999 -0800
    "%e %b %H:%M:%S %Y",                // 49: 31 Dec 23:59:59 1999
    "%e %b %H:%M %Y %z",                // 50: 31 Dec 23:59 1999 -0800
    "%e %b %H:%M %Y",                   // 51: 31 Dec 23:59 1999
    "%e %b %Y %z",                      // 52: 31 Dec 1999 -0800
    "%e %b %Y",                         // 53: 31 Dec 1999
    // mm/dd/yy with time
    "%m/%d/%y %I:%M:%S %p %z",          // 54: 12/31/99 11:59:59 pm -0800
    "%m/%d/%y %I:%M:%S %p",             // 55: 12/31/99 11:59:59 pm
    "%m/%d/%y %I:%M %p %z",             // 56: 12/31/99 11:59 pm -0800
    "%m/%d/%y %I:%M %p",                // 57: 12/31/99 11:59 pm
    "%m/%d/%y %H:%M:%S %z",             // 58: 12/31/99 23:59:59 -0800
    "%m/%d/%y %H:%M:%S",                // 59: 12/31/99 23:59:59
    "%m/%d/%y %H:%M %z",                // 60: 12/31/99 23:59 -0800
    "%m/%d/%y %H:%M",                   // 61: 12/31/99 23:59
    // mm/dd/YYYY with time
    "%m/%d/%Y %I:%M:%S %p %z",          // 62: 12/31/1999 11:59:59 pm -0800
    "%m/%d/%Y %I:%M:%S %p",             // 63: 12/31/1999 11:59:59 pm
    "%m/%d/%Y %I:%M %p %z",             // 64: 12/31/1999 11:59 pm -0800
    "%m/%d/%Y %I:%M %p",                // 65: 12/31/1999 11:59 pm
    "%m/%d/%Y %H:%M:%S %z",             // 66: 12/31/1999 23:59:59 -0800
    "%m/%d/%Y %H:%M:%S",                // 67: 12/31/1999 23:59:59
    "%m/%d/%Y %H:%M %z",                // 68: 12/31/1999 23:59 -0800
    "%m/%d/%Y %H:%M",                   // 69: 12/31/1999 23:59
    // date only
    "%m/%d/%y %z",                      // 70: 12/31/99 -0800
    // %n is not matching space on linux - so this matches 01/01/2024 with year 2020
    // if this is the case, int strptime_fmt_n_does_not_match will be set to 1
    "%m/%d/%y%n",                       // 71: 12/31/99
    "%m/%d/%Y %z",                      // 72: 12/31/1999 -0800
    "%m/%d/%Y",                         // 73: 12/31/1999
    "%Y-%m-%d %z",                      // 74: 1999-12-31 -0800
    "%Y-%m-%d",                         // 75: 1999-12-31
    "%x",                               // 76: varies
    // time only
    // gt 76:
    "%I:%M:%S %p %z",                   // 77: 11:59:59 pm -0800
    "%I:%M:%S %p",                      // 78: 11:59:59 pm
    "%I:%M %p %z",                      // 79: 11:59 pm -0800
    "%I:%M %p",                         // 80: 11:59 pm
    "%X",                               // 81: varies
    "%X %z",                            // 82: varies and -0800
    "%H:%M:%S %z",                      // 83: 23:59:59 -0800
    "%H:%M:%S",                         // 84: 23:59:59
    "%H:%M %z",                         // 85: 23:59 -0800
    "%H:%M",                            // 86: 23:59
};
#define EN_FORMAT_W_N 71
//all indexes greater than "time only" line above
#define EN_DATE_FMT_RELATIVE 76


/* scan a string for a date, optionally with format in ifmt if not NULL

   dt_p      - pointer to struct tm to fill
   dstr      - the string to parse
   ifmt      - the format to use, rather than predefined, or NULL to use predefined.
   extended  - use extended formats above
   end_index - if not NULL - match dates that don't terminate in '\0' and set to offset in string

   return -1 on error, otherwise index of matched format string */
static int scandate(struct tm *dt_p, const char *dstr, const char *ifmt, int extended, int *end_index)
{
    int i=0, nfmts;
    char *p, datestr[256];
    struct tm now, *now_p;
    time_t nowtime;

    time_t gmt, systemlocaloffset;

    strncpy(datestr, dstr, 250);
    strcat(datestr, " end");
    //printf("olddate=%s, newdate = '%s'\n", dstr, datestr);
    time(&nowtime);
    now_p = gmtime_r(&nowtime, &now);

    gmt = timegm(now_p);
    systemlocaloffset = timegm(localtime(&gmt)) - gmt;

    now_p->tm_sec=0;
    // erase milliseconds if present
    if( (p=strchr(datestr, '.'))
        && isdigit(*(p+1)) && isdigit(*(p+2)) && isdigit(*(p+3))
    )
    {
        //also make sure we are preceeded by "\d:\d\d"
        if(p-4 > datestr && isdigit(*(p-1)) && isdigit(*(p-2)) && *(p-3)==':' && isdigit(*(p-4)))
        {
            *p=' ';
            *(p+1)=' ';
            *(p+2)=' ';
            *(p+3)=' ';
            if( *(p+4) == 'Z' )
                *(p+4)=' ';
        }
    }

    /* if a format is provided, use it */
    if(ifmt)
    {
        p = strptime(datestr, ifmt, dt_p);
        if(!p || (end_index==NULL && *p!='\0'))
        {
            return -1;
        }
        if(end_index)
            *end_index = p-datestr;

        /* if year not specified in custom format */
        if (
         dt_p->tm_year == 0 && !strstr(ifmt,"%c") && !strstr(ifmt,"%x")
         && !strstr(ifmt,"%C") && !strstr(ifmt,"%Y") && !strstr(ifmt,"%y")
        )
        {
                dt_p->tm_year = now_p->tm_year;

                /* if no year and no day and no month*/
                if( !strstr(ifmt,"%d") && !strstr(ifmt,"%e") && !strstr(ifmt,"%D")
                 && !strstr(ifmt,"%U") && !strstr(ifmt,"%W") && !strstr(ifmt,"%w")
                 && !strstr(ifmt,"%a") && !strstr(ifmt,"%A") && !strstr(ifmt,"%b")
                 && !strstr(ifmt,"%B") && !strstr(ifmt,"%h") && !strstr(ifmt,"%j")
                 && !strstr(ifmt,"%m")
                )
                {
                    dt_p->tm_mday = now_p->tm_mday;
                    dt_p->tm_mon  = now_p->tm_mon;
                    dt_p->tm_wday = now_p->tm_wday;
                    dt_p->tm_yday = now_p->tm_yday;
                }
        }

        return 0;
    }
    else /* use default formats defined above */
    {
        if(extended)
        {
            nfmts = EN_DATE_FORMATS;
            for(i=0;i<nfmts;i++)
            {
                if(i>EN_DATE_FMT_RELATIVE)
                    memcpy(dt_p, now_p, sizeof(struct tm));
                else
                {
                    memset(dt_p, 0, sizeof(struct tm));
                    dt_p->tm_hour = -2;
                    dt_p->tm_min = 120;
                }

                //printf("%d, '%s' for '%s'\n", i, edfmts[i], datestr);
                p = strptime(datestr, edfmts[i], dt_p);
                if(p && (end_index || *p=='\0') )
                {
                    if(strptime_fmt_n_does_not_match && i==EN_FORMAT_W_N)
                    {
                        if(isdigit(*p) && isdigit(p[1]) )
                            continue;
                    }
                    if(end_index)
                        *end_index = p-datestr;

                    //if hour was not set, then we don't get an offset, scan again with hour set to 00
                    //printf("offset was %d\n", dt_p->tm_gmtoff);
                    if(dt_p->tm_hour==-2)
                    {
                        dt_p->tm_hour = 0;
                        dt_p->tm_min = 0;
                        if(strchr(edfmts[i], 'z'))
                            dt_p->tm_gmtoff=systemlocaloffset;
                        //printf("offset is now %d\n", dt_p->tm_gmtoff);
                    }
                    if(dt_p->tm_min == 120) //reset - mac
                        dt_p->tm_min = 0;
                    break;
                }
            }
            // check for '-' and '/', since if mixed up
            // year moves position
            //
            //printf("tmyear=%d\n", dt_p->tm_year);
            if(i==nfmts || ( strchr(edfmts[i],'Y') && dt_p->tm_year==0) )
            {
                /* 6-12-1999 to 6/12/1999 */
                if(datestr[2]=='-' || datestr[1]=='-')
                {
                    int j=0;
                    // max len of portion with '-' == strlen("06-09-") == 6
                    for(j=0; j<6 && datestr[j]; j++)
                        if(datestr[j]=='-')
                            datestr[j]='/';
                }
                /* 1999/6/12 to 1999/6/12 */
                else if (datestr[4] == '/')
                {
                    int j=0;
                    // max len of portion with '/' == strlen("1999/06/") == 8
                    for(j=0; j<8 && datestr[j]; j++)
                        if(datestr[j]=='/')
                            datestr[j]='-';
                }
                else
                {
                    return -1;
                }
                for(i=0;i<nfmts;i++)
                {
                    if(!strchr(edfmts[i],'/') && !strchr(edfmts[i],'-'))
                        continue;
                    if(i>EN_DATE_FMT_RELATIVE)
                        memcpy(dt_p, now_p, sizeof(struct tm));
                    else
                        memset(dt_p, 0, sizeof(struct tm));

                    //printf("ALT %s, '%s'\n", datestr, edfmts[i]);
                    p = strptime(datestr, edfmts[i], dt_p);

                    if(p && (end_index || *p=='\0') )
                    {
                        if(end_index)
                            *end_index = p-datestr;
                        break;
                    }
                }
            }
        }
        else
        {
            nfmts = N_DATE_FORMATS;
            for(i=0;i<nfmts;i++)
            {
                p = strptime(datestr, dfmts[i], dt_p);
                if(p && (end_index || *p=='\0') )
                {
                    if(end_index)
                        *end_index = p-datestr;
                    break;
                }
            }
        }

        if(i==nfmts)
        {
            return -1;
        }

    }

    return i;
}

/* auto scan a string date, with many possible formats*/
duk_ret_t rp_auto_scandate(duk_context *ctx)
{
    struct tm dt = {0}, dt_alt={0}, *dt_p=&dt;
    const char *datestr = REQUIRE_STRING(ctx, 0, "autoScanDate(): first argument must be a String (date/time)");
    double msecs=0;
    time_t res, dateoff=0, tzoff=0; // dateoff is how much to adjust, tzoff is the timezone offset
    int eix=0, *end_index=&eix, fidx=0, add_to_fmt=0;
    char *p=NULL, *matched;

    // the behavior of scandate is variable depending on location.
    // we need it to be consistent for autoscandate.
    setlocale(LC_ALL, "C");

    if((fidx=scandate(dt_p, datestr, NULL, 1, end_index))==-1)
    {
        // retry with commas stripped (e.g. "Jan 21, 2026" -> "Jan 21 2026")
        char *nocomma = strdup(datestr);
        char *r = nocomma, *w = nocomma;
        while(*r) { if(*r != ',') *w++ = *r; r++; }
        *w = '\0';
        if(strcmp(nocomma, datestr) != 0)
            fidx = scandate(dt_p, nocomma, NULL, 1, end_index);
        free(nocomma);
        if(fidx == -1)
        {
            duk_push_null(ctx);
            setlocale(LC_ALL, locale_as_set);
            return 1;
        }
    }

    dateoff = (time_t)dt_p->tm_gmtoff;

    duk_push_object(ctx);

    matched = edfmts[fidx];

    //printf("match last char = %c\n", matched[strlen(matched)-1]);

    // look for colon in -08:00, which strptime didn't find */
    if( matched[strlen(matched)-1] != 'z' && *(datestr + eix -1)!='\0' )
    {
        char * datestr_alt = strdup(datestr);
        int fidx_alt;

        p=datestr_alt + eix;
        while(isspace(*p)) p++;
        if(
            (*p=='-' || *p=='+') &&
            isdigit(p[1]) && isdigit(p[2])
            && p[3]==':' && isdigit(p[4]) && isdigit(p[5])
        )
        {
            int end_index_alt;
            // '-08:00" to ' -0800'
            p[3]=p[2];
            p[2]=p[1];
            p[1]=*p;
            *p=' ';
            dt_p=&dt_alt;
            if((fidx_alt=scandate(dt_p, datestr_alt, NULL, 1, &end_index_alt))==-1)
            {
                //return to prev if fail
                dt_p=&dt;
            }
            else
            {
                //success
                //printf("success with '%s'\n", datestr_alt);
                *end_index=end_index_alt;
                fidx=fidx_alt;
            }
        }

        free(datestr_alt);
    }

    //p=(char*)datestr + eix;printf("eidx=%d, strlen=%d, endchar='%c'(%d)\n", eix, (int)strlen(datestr), *p, *p);

    /* Check for numeric timezone offset (+/-HHMM) remaining after match,
       for platforms where strptime doesn't support %z (e.g. Cygwin) */
    if(matched[strlen(matched)-1] != 'z' && *(datestr + eix - 1) != '\0')
    {
        p=(char*)datestr + eix;
        while(isspace(*p))p++;

        if(
            (*p=='-' || *p=='+') &&
            isdigit(p[1]) && isdigit(p[2]) &&
            isdigit(p[3]) && isdigit(p[4])
        )
        {
            time_t toff = 0;
            int mult = (*p == '-') ? -1 : 1;
            p++;
            toff = (p[0] - '0') * 10 + (p[1] - '0');
            toff *= 60;
            toff += (p[2] - '0') * 10 + (p[3] - '0');
            tzoff = dateoff = toff * 60 * mult;
        }
    }

    // WHAT TO DO IF WE GOT A %z
    if(matched[strlen(matched)-1]=='z')
    {
        time_t toff=0;
        char *fmt = strdup(matched);
        struct tm dttmp={0};

        // need to check year matches with and without %z, cuz dates before 1900 fail with %z
        fmt[strlen(matched)-3]='\0';
        p = strptime(datestr, fmt, &dttmp);
        if(!p)//will never happen
        {
            free(fmt);
            duk_push_null(ctx);
            setlocale(LC_ALL, locale_as_set);
            return 1;
        }
        free(fmt);

        //printf("%d vs %d\n", dttmp.tm_year, dt_p->tm_year);
        // For pre-1900 dates, some strptime() implementations (e.g. FreeBSD) normalize
        // the tm through the tz database when %z is present, folding the zone's historical
        // LMT into both tm_gmtoff and the time fields (America/Los_Angeles 1826:
        // 19:07:47/-0800 becomes 19:14:49/-07:52:58).  glibc leaves the fields untouched.
        // The offset is recovered separately into tzoff from the raw string below, so
        // whenever the result is pre-1900 prefer the un-mangled fields from the %z-stripped
        // parse.  (This also subsumes the original case: %z parse failed to set a pre-1900
        // year while the stripped parse got it right.)
        if(dttmp.tm_year < 0)
        {
            memcpy(dt_p, &dttmp, sizeof(struct tm));
        }

        // off is local timezone.  Need to extract input timezone:
        p=(char*)datestr + eix -1;
        while(p> datestr && (isdigit(*p)||*p=='+'||*p=='-'||*p==':') )p--;
        p++;

        //printf("offset from %%z = %f, but '%s'\n", (double)off/3600.0, p);

        do {
            int mult = 0;
            if(*p=='-')
                mult=-1;
            else if (*p=='+')
                mult=1;

            if(!mult)
                break;

            p++;
            if(!isdigit(*p))
                break;
            toff *= (int)(*p - 48) *10;

            p++;
            if(!isdigit(*p))
                break;
            toff += (int)(*p - 48);

            toff *= 60;

            p++;
            if(*p==':')
                p++;

            if(!isdigit(*p))
                break;
            toff += (int)(*p - 48) *10;

            p++;
            if(!isdigit(*p))
                break;
            toff += (int)(*p - 48);

            tzoff=toff * 60 * mult;
            //printf("new tzoff = %d\n", tzoff);
        } while(0);

    }
    else if (dt_p->tm_year > 0) //there are no transitions for 1900, earliest is 1901 (at least on macos)
    // WHAT TO DO IF NO %z - check as if %Z is in the format string using rp_timezones
    {
        char *ab=NULL;

        p=(char*)datestr + eix;
        if (matched[strlen(matched)-1]!='z' && *(p-1)!='\0') // didn't get a -0800 and there's more after match
        {
            char *endp;

            while(isspace(*p))p++;

            endp=p;
            while(!isspace(*endp) && *endp) endp++;

            ab=strdup(p);
        }

        //printf("here ABBR='%s'\n", ab);

        if(ab)
        {
            int nrecs, i=0, ambig;
            char *matched=NULL;

            //printf("ABBR='%s'\n", ab);
            rp_abbr_match **matches = get_abbr_list(ab,  dt_p, &ambig, &nrecs, &matched);
            if(nrecs)
            {
                double gmt = (double)timegm(dt_p);
                duk_push_boolean(ctx, ambig);
                duk_put_prop_string(ctx, -2, "ambiguous");
                duk_push_object(ctx);
                for(;i<nrecs;i++)
                {
                    rp_abbr_match *match = matches[i];
                    if(!i)
                        tzoff=dateoff=match->type->gmtoff;

                    //printf("found %s, off=%d, diff=%d\n", match->name, match->type->gmtoff, match->diff);

                    duk_get_global_string(ctx, "Date");
                    duk_push_number(ctx, 1000.0 * (gmt - (double)match->type->gmtoff));
                    duk_new(ctx, 1);
                    duk_put_prop_string(ctx, -2, match->name);
                    free(match);
                }
                free(matches);
                duk_put_prop_string(ctx, -2, "dates");
                add_to_fmt = strlen(matched)+1;
            }
            else if (matched) // we got a valid abbreviation, but no tz matches
            {
                // it is still ambiguous, only worse.
                double gmt = (double)timegm(dt_p);

                duk_push_boolean(ctx, 1);
                duk_put_prop_string(ctx, -2, "ambiguous");
                duk_push_object(ctx);
                duk_get_global_string(ctx, "Date");
                duk_push_number(ctx, 1000.0 * gmt);
                duk_new(ctx, 1);
                duk_put_prop_string(ctx, -2, "Universal");
                duk_put_prop_string(ctx, -2, "dates");
                duk_push_sprintf(ctx, "Timezone Abbreviation '%s' is not valid for given date", matched);
                duk_put_prop_string(ctx, -2, "errMsg");
                add_to_fmt = strlen(matched)+1;
            }
            if(matched)
                free(matched);
            free(ab);
        }
    }
    /*
    if(dt_p->tm_year<0)
    {
        saveyear=dt_p->tm_year;
        dt_p->tm_year=0;
    }
    */
    /*
        res = timegm(dt_p);
        if(res == -1) //returns -1 if error, but how do we know its not epoch-1 (i.e. "1969-12-31T23:59:59.000Z")?
        {
            time_t res2;
            dt_p->tm_sec -= 1;
            res2 = timegm(dt_p);
            if(res == res2) //still an error
            {
                duk_push_null(ctx);
                return 1;
            }
            //else its -2 ("1969-12-31T23:59:58.000Z")
        }
    */

    duk_get_global_string(ctx, "Date");

    if(dt_p->tm_year<0)
    {
        /* what a hot mess: strptime won't do timezone offsets ("-0800") correctly for dates
           before 1900 and neither will duktape */
        duk_get_global_string(ctx, "Date");
        /*
        printf("INPUT datestr: %s\n", datestr);
        printf("FORMAT for JS DATE: %04d-%02d-%02d %02d:%02d:%02d  %+ld %d\n",
            1900 + dt_p->tm_year, 1+dt_p->tm_mon, dt_p->tm_mday,
            dt_p->tm_hour, dt_p->tm_min, dt_p->tm_sec, dt_p->tm_gmtoff, dt_p->tm_isdst
        );
        */
        duk_push_sprintf(ctx, "%04d-%02d-%02d %02d:%02d:%02d",
            1900 + dt_p->tm_year, 1+dt_p->tm_mon, dt_p->tm_mday,
            dt_p->tm_hour, dt_p->tm_min, dt_p->tm_sec
        );

        duk_new(ctx, 1);
        duk_push_string(ctx, "getTime");
        duk_call_prop(ctx, -2, 0);

        //printf("TZOFF=%ld, sizeof=%d, date=%f\n", tzoff, (int)sizeof(tzoff), duk_get_number(ctx, -1)/1000.0);

        res = (time_t) ( duk_get_number(ctx, -1)/1000.0);
        res -= tzoff;

        duk_pop_2(ctx); //date_obj and number

        msecs=(double) res * 1000.0;
    }
    else /* whew, year > 1899 */
    {
        res = timegm(dt_p);
        msecs = (double)(res - dateoff) * 1000.0;
    }

    duk_push_number(ctx, msecs);
    //prettyprintstack(ctx);
    duk_new(ctx, 1);
    duk_put_prop_string(ctx, -2, "date");
    //prettyprintstack(ctx);

    duk_push_number(ctx, tzoff);
    duk_put_prop_string(ctx, -2, "offset");

    duk_push_int(ctx, eix+add_to_fmt);
    duk_put_prop_string(ctx, -2, "endIndex");

    duk_push_string(ctx, matched);
    if(add_to_fmt) // if we simulated %Z above in rp_timezones
    {
        duk_push_string(ctx, " %Z");
        duk_concat(ctx, 2);
    }
    duk_put_prop_string(ctx, -2, "matchedFormat");

    setlocale(LC_ALL,locale_as_set);
    return 1;
}

/* scan a string date, optionally using a supplied format and an optional tz offset in seconds */
duk_ret_t duk_rp_scandate(duk_context *ctx)
{
    struct tm dt = {0}, *dt_p=&dt;
    const char *datestr = REQUIRE_STRING(ctx, 0, "scanDate(): first argument must be a String (date/time)"),
               *ifmt = NULL;
    double msecs=0;
    int end=0;

    time_t off=0;
    duk_idx_t off_idx=-1, fmt_idx=-1;

    if(duk_is_number(ctx, 1))
        off_idx=1;
    else if(duk_is_string(ctx, 1))
        fmt_idx=1;
    else if(!duk_is_undefined(ctx, 1))
        RP_THROW(ctx, "scanDate(): Optional second argument must be a Number (timezone offset in seconds)");

    if(off_idx==-1 && fmt_idx==-1 && !duk_is_undefined(ctx, 2))
        RP_THROW(ctx, "scanDate(): Optional second argument must be a Number (timezone offset in seconds)");

    if(duk_is_number(ctx, 2) && off_idx==-1)
        off_idx=2;
    else if(duk_is_string(ctx, 2) && fmt_idx==-1)
        fmt_idx=2;
    else if (!duk_is_undefined(ctx, 2))
        RP_THROW(ctx, "scanDate(): Optional third argument must be a String (date scan format)");

    if(off_idx!=-1)
        off = (time_t) duk_get_number(ctx, off_idx);

    if(fmt_idx!=-1)
        ifmt = duk_get_string(ctx, fmt_idx);

    if(scandate(dt_p, datestr, ifmt, 0, &end)==-1)
    {
        duk_push_null(ctx);
        return 1;
    }

    dt_p->tm_isdst=-1;

    // defaults to timezone in struct.  If no timezone in format, use timezone from 2nd arg.
    if(dt_p->tm_gmtoff)
        off = (time_t)dt_p->tm_gmtoff;

    msecs = (double)(timegm(dt_p) - off) * 1000.0;
    duk_get_global_string(ctx, "Date");
    duk_push_number(ctx, msecs);
    duk_new(ctx, 1);

    return 1;
}

/* scan a date, use a number of seconds or use a JS date,
   then return a formatted string using supplied format    */
duk_ret_t duk_rp_datefmt(duk_context *ctx)
{
    struct tm dt = {0}, *dt_p=&dt;
    const char *fmt = REQUIRE_STRING(ctx, 0, "dateFmt(): first argument must be a String (the format string)");
    char out[1024], *tfmt=NULL;
    time_t t, epoch;
    int dogmt=1, zcount=0, scount=0;
    double off=DBL_MAX;

    if(duk_is_string(ctx,1))
    {
        const char *str=duk_get_string(ctx,1);

        if(strcmp(str, "now")==0)
            duk_push_undefined(ctx);
        else
        {
            duk_push_c_function(ctx, rp_auto_scandate, 1);
            duk_dup(ctx, 1);
            duk_call(ctx, 1);

            if(duk_is_null(ctx, -1))
                return 1;

            if(duk_get_prop_string(ctx, -1, "errMsg"))
                RP_THROW(ctx, "dateFmt() - %s", duk_get_string(ctx, -1));
            duk_pop(ctx);

            duk_get_prop_string(ctx, -1, "date");
        }

        duk_replace(ctx, 1);
    }

    if(duk_is_object(ctx,1) && duk_has_prop_string(ctx, 1, "getMilliseconds") && duk_has_prop_string(ctx, 1, "getTime") )
    {
        duk_push_string(ctx, "getTime");
        duk_call_prop(ctx, 1, 0);
        t = (time_t)(duk_get_number(ctx, -1)/1000.0);
    }
    else if (duk_is_number(ctx, 1))
        t = (time_t)duk_get_number(ctx, 1);
    else if (duk_is_undefined(ctx, 1))
        time(&t);
    else
        RP_THROW(ctx, "dateFmt() - second argument must be a String, Date or Number");

    if(!duk_is_undefined(ctx, 2))
    {
        if(duk_is_number(ctx, 2))
            off = duk_get_number(ctx, 2);
        else
            dogmt= ! REQUIRE_BOOL(ctx, 2, "date - third argument (if present) must be a Boolean (fmtGmt) or a Number (offset)");
    }

    /* the instant itself, for %s: t is shifted below when an offset is given */
    epoch = t;

    /* count the %z and %s conversions ("%%z" is a literal percent and a z) */
    for (tfmt=(char *)fmt; *tfmt; tfmt++)
    {
        if (*tfmt != '%')
            continue;
        tfmt++;
        if (*tfmt == 'z')
        {
            dogmt=0;
            zcount++;
        }
        else if (*tfmt == 's')
            scount++;
        if (! *tfmt)
            break;
    }

    tfmt=NULL;

    if(off !=DBL_MAX)
    {
        t+=(time_t) ( off * 3600);
        dt_p = gmtime_r(&t,dt_p);
        /* somehow this doesn't change the output of %z on macos, we'll do it manually below */
        dt_p->tm_gmtoff = (time_t) ( off * 3600 );
    }
    else if(dogmt==1)
        dt_p = gmtime_r(&t,dt_p);
    else
        dt_p = localtime_r(&t,dt_p);

    /* example of the problem (which is now fixed):
        var d = new Date("1849-07-20T23:43:16.422Z");
        rampart.utils.printf("%s\n", rampart.utils.dateFmt('%c', d));

        // in it (in America/Los_Angeles) dt_p->tm_gmtoff == -28378
        // the printout with %z is -0800
    */

    if( dt_p->tm_gmtoff % 900 && off == DBL_MAX) // if not mult of quarter hour, no user offset provided
    {

        /* this only happens when third param is "true",
           just use system_standard_time_offset          */

        t+=system_standard_time_offset;
        dt_p = gmtime_r(&t,dt_p);
        dt_p->tm_gmtoff = system_standard_time_offset;

        /*  WAAAY to convoluted and sometimes wrong.
        printf("BEFORE: %04d-%02d-%02d %02d:%02d:%02d  %+ld %d\n",
            1900 + dt_p->tm_year, 1+dt_p->tm_mon, dt_p->tm_mday,
            dt_p->tm_hour, dt_p->tm_min, dt_p->tm_sec, dt_p->tm_gmtoff, dt_p->tm_isdst
        );

        time_t qhour = dt_p->tm_gmtoff/900;
        time_t diff = dt_p->tm_gmtoff - qhour * 900;
        //printf("qhour is %ld, diff is %ld\n", qhour, diff);
        if(diff < -449)
        {
            qhour--;
            diff+=900;
        }
        else if (diff > 449)
        {
            qhour++;
            diff-=900;
        }

        printf("dogmt=%d, zcount=%d, qhour is %ld, diff is %ld\n", dogmt, zcount, qhour, diff);
        t-=diff;
        memset(dt_p, 0, sizeof(struct tm));
        if(dogmt || !zcount)
            dt_p = gmtime_r(&t,dt_p);
        else
            dt_p = localtime_r(&t,dt_p);

        dt_p->tm_gmtoff = qhour * 900;

        printf("AFTER: %04d-%02d-%02d %02d:%02d:%02d  %+ld %d\n",
            1900 + dt_p->tm_year, 1+dt_p->tm_mon, dt_p->tm_mday,
            dt_p->tm_hour, dt_p->tm_min, dt_p->tm_sec, dt_p->tm_gmtoff, dt_p->tm_isdst
        );
        */
    }

    /* do %z manually for all systems for consistency */

    /* %s too: it is the instant, whatever zone the fields are shown in.
       strftime() derives it from the fields as local time (glibc: mktime),
       which is hours off for fields in GMT or at a given offset. */
    if(zcount || scount)
    {
        char *p = (char *)fmt, *t;
        int hh=(int)(dt_p->tm_gmtoff/3600);
        int ss= dt_p->tm_gmtoff - hh * 3600;
        int haveper=0, ahh=hh;

        if(ss<0) ss*=-1;

        // 3 = strlen("-0800") - strlen("%z"); 20 = most digits of a 64 bit number, with sign
        REMALLOC(tfmt, 1 + strlen(fmt) + zcount * 3 + scount * 20);
        t=tfmt;

        while(*p)
        {
            if(haveper && *p=='%')
            {
                /* "%%": a literal percent, not the start of a conversion */
                *(t++) = *(p++);
                haveper=0;
                continue;
            }
            if(haveper && *p=='s')
            {
                t--;
                t+= sprintf(t,"%lld", (long long)epoch);
                haveper=0;
                p++;
                continue;
            }
            if(haveper && *p=='z')
            {
                t--;
                if(hh<0)
                {
                    *t='-';
                    ahh=hh*-1;
                }
                else
                {
                    *t='+';
                    ahh=hh;
                }
                t++;
                t+= sprintf(t,"%02d%02d", ahh, ss/60);
                haveper=0;
                p++;
                continue;
            }
            if(*p=='%')
                haveper=1;
            else
                haveper=0;

            *(t++) = *(p++);
        }
        *t = '\0';     /* (it was left unterminated: whatever followed in memory was formatted too) */
        fmt = (const char *)tfmt;
    }
    //printf("tz=%f\n", (double)( dt_p->tm_gmtoff/3600) );



    if(!*fmt)
        duk_push_string(ctx, "");
    else if(strftime(out, sizeof(out), fmt, dt_p))
        duk_push_string(ctx, out);
    else
    {
        if(tfmt)
            free(tfmt);

        RP_THROW(ctx, "dateFmt() - Output string too large");
    }

    if(tfmt)
        free(tfmt);
    return 1;
}

static duk_ret_t print_simplified_err(duk_context *ctx)
{
    if(duk_is_object(ctx, 0))
    {
        if(duk_get_prop_string(ctx, 0, "simple"))
            rp_print_simplified_errors=REQUIRE_BOOL(ctx, -1, "errorConfig - property 'simple' must be a Boolean");
        if(duk_get_prop_string(ctx, 0, "lines"))
            rp_print_error_lines = REQUIRE_INT(ctx, -1, "errorConfig - property 'lines' must be an integer");
    }
    else if (duk_is_undefined(ctx,0))
    {
        RP_THROW(ctx, "errorConfig - first argument must be an Object, Number or a Boolean");
    }
    else
    {
        duk_idx_t sidx=-1,lidx=-1;
        if(duk_is_number(ctx, 0))
            lidx=0;
        else if(duk_is_boolean(ctx, -0))
            sidx=0;
        else
            RP_THROW(ctx, "errorConfig - first argument must be an Object, Number or a Boolean");

        if(!duk_is_undefined(ctx,1))
        {
            if(duk_is_number(ctx, 1))
            {
                if(lidx !=-1)
                     RP_THROW(ctx, "errorConfig - second argument must be a Boolean");
                lidx=1;
            }
            else if(duk_is_boolean(ctx,1))
            {
                if(sidx!=-1)
                    RP_THROW(ctx, "errorConfig - second argument must be a Number");
                sidx=1;
            }
            else if(sidx ==-1)
                RP_THROW(ctx, "errorConfig - second argument must be a Boolean");
            else if(lidx==-1)
                RP_THROW(ctx, "errorConfig - second argument must be a Number");
            else //this shouldn't happen cuz we should have one of lidx or sidx
                RP_THROW(ctx, "errorConfig - second argument must be an Number or a Boolean");
        }
        if(sidx>-1)
            rp_print_simplified_errors=duk_get_boolean(ctx, sidx);

        if(lidx>-1)
            rp_print_error_lines = duk_get_int(ctx, lidx);
    }
    return 0;
}

#define DEEPCOPY_APPENDARRAY 1
#define DEEPCOPY_COPYBUFFER  2

/* Returns 1 if obj at idx is a Map or Set instance.  Sets *is_set if non-NULL. */
static int rp_is_map_or_set(duk_context *ctx, duk_idx_t idx, int *is_set)
{
    if (!duk_is_object(ctx, idx) || duk_is_function(ctx, idx))
        return 0;
    if (!duk_has_prop_string(ctx, idx, DUK_HIDDEN_SYMBOL("map_store")))
        return 0;
    if (is_set)
        *is_set = duk_has_prop_string(ctx, idx, "add");
    return 1;
}

/* Returns 1 if obj at idx is a RegExp.  Uses duk_inspect_value's "class" field
   (DUK_HOBJECT_CLASS_REGEXP == 11) — that's internal but stable and the only
   accurate way short of installing a brand-check helper. */
#define RP_DUK_CLASS_REGEXP 11
static int rp_is_regexp(duk_context *ctx, duk_idx_t idx)
{
    int cls;
    if (!duk_is_object(ctx, idx) || duk_is_function(ctx, idx))
        return 0;
    duk_inspect_value(ctx, idx);
    duk_get_prop_string(ctx, -1, "class");
    cls = duk_get_int_default(ctx, -1, 0);
    duk_pop_2(ctx);
    return cls == RP_DUK_CLASS_REGEXP;
}

/* Push a fresh RegExp built from the source RegExp at srcidx
   (same pattern + flags + lastIndex).  Non-standard user-added own props
   propagate via the subsequent enumeration loop in _deepcopy. */
static void rp_push_regexp_clone(duk_context *ctx, duk_idx_t srcidx)
{
    srcidx = duk_normalize_index(ctx, srcidx);
    duk_get_global_string(ctx, "RegExp");
    duk_get_prop_string(ctx, srcidx, "source");
    duk_get_prop_string(ctx, srcidx, "flags");
    duk_new(ctx, 2);
    /* lastIndex is a non-enumerable own prop, so the deepcopy enum
       skips it.  Copy it explicitly. */
    duk_get_prop_string(ctx, srcidx, "lastIndex");
    duk_put_prop_string(ctx, -2, "lastIndex");
}

/* Returns 1 if obj at idx is an Error or one of its built-in subclasses
   (TypeError, RangeError, etc.).  All share DUK_HOBJECT_CLASS_ERROR == 7. */
#define RP_DUK_CLASS_ERROR 7
static int rp_is_error(duk_context *ctx, duk_idx_t idx)
{
    int cls;
    if (!duk_is_object(ctx, idx) || duk_is_function(ctx, idx))
        return 0;
    duk_inspect_value(ctx, idx);
    duk_get_prop_string(ctx, -1, "class");
    cls = duk_get_int_default(ctx, -1, 0);
    duk_pop_2(ctx);
    return cls == RP_DUK_CLASS_ERROR;
}

/* Push a fresh Error built from the source Error at srcidx.  The
   constructor is resolved by `name` (so TypeError stays a TypeError,
   etc.); falls back to Error for user-defined subclasses not on the
   global object.  `message` is set by the constructor; `stack` and
   user-added own enum props propagate via the enumeration loop. */
static void rp_push_error_clone(duk_context *ctx, duk_idx_t srcidx)
{
    const char *name;
    srcidx = duk_normalize_index(ctx, srcidx);

    duk_get_prop_string(ctx, srcidx, "name");
    name = duk_get_string(ctx, -1);

    if (!name || !duk_get_global_string(ctx, name) ||
        !duk_is_function(ctx, -1))
    {
        duk_pop(ctx);
        duk_get_global_string(ctx, "Error");
    }
    duk_remove(ctx, -2); /* name string */

    duk_get_prop_string(ctx, srcidx, "message");
    duk_new(ctx, 1);
}

static void _deepcopy(duk_context *ctx, duk_idx_t targidx, duk_idx_t srcidx, int flags);

/* Push a deep copy of the value currently at the top of the stack,
   replacing the original.  Primitives, buffers, functions, etc. are
   left in place.  The cyc-tracking object at stack[0] is consulted. */
static void _deepcopy_value(duk_context *ctx, int flags)
{
    int type = rp_gettype(ctx, -1);
    int v_is_set = 0;
    void *p;

    if (type == RP_TYPE_ARRAY || type == RP_TYPE_OBJECT) {
        p = duk_get_heapptr(ctx, -1);
        duk_push_sprintf(ctx, "d%p", p);
        if (duk_get_prop(ctx, 0)) {
            duk_replace(ctx, -2);
            return;
        }
        duk_pop(ctx);
    }

    if (type == RP_TYPE_ARRAY) {
        duk_push_array(ctx);
    } else if (type == RP_TYPE_OBJECT) {
        if (rp_is_map_or_set(ctx, -1, &v_is_set)) {
            duk_get_global_string(ctx, v_is_set ? "Set" : "Map");
            duk_new(ctx, 0);
        } else if (rp_is_regexp(ctx, -1)) {
            rp_push_regexp_clone(ctx, -1);
        } else if (rp_is_error(ctx, -1)) {
            rp_push_error_clone(ctx, -1);
        } else {
            duk_push_object(ctx);
        }
    } else {
        return;
    }

    duk_idx_t i = duk_get_top_index(ctx);
    _deepcopy(ctx, i, i-1, flags);
    duk_remove(ctx, -2);
}

static void _deepcopy(duk_context *ctx, duk_idx_t targidx, duk_idx_t srcidx, int flags)
{
    duk_idx_t i;
    void *p;
    int isdupobj=0;
    int src_is_set = 0;
    int src_is_ms = rp_is_map_or_set(ctx, srcidx, &src_is_set);

    //store target with src pointer for cyclic tracking
    p=duk_get_heapptr(ctx, srcidx);
    duk_push_sprintf(ctx, "d%p", p);
    duk_dup(ctx, targidx);
    duk_put_prop(ctx, 0);

    /* If source is a Map/Set, merge its entries into the target when the
       target is a Map/Set of the same kind.  The internal map_store is
       skipped by the regular enumeration loop below — only plain own
       properties propagate. */
    if (src_is_ms) {
        int tgt_is_set = 0;
        if (rp_is_map_or_set(ctx, targidx, &tgt_is_set) &&
            tgt_is_set == src_is_set)
        {
            duk_get_prop_string(ctx, srcidx, DUK_HIDDEN_SYMBOL("map_store"));
            duk_enum(ctx, -1, DUK_ENUM_OWN_PROPERTIES_ONLY);
            while (duk_next(ctx, -1, 1)) {
                /* [..., store, enum, keystr, entry] */
                duk_get_prop_string(ctx, -1, "k");
                _deepcopy_value(ctx, flags);
                if (src_is_set) {
                    duk_get_prop_string(ctx, targidx, "add");
                    duk_dup(ctx, targidx);
                    duk_pull(ctx, -3); /* copied_k */
                    duk_call_method(ctx, 1);
                    duk_pop(ctx);
                } else {
                    duk_get_prop_string(ctx, -2, "v");
                    _deepcopy_value(ctx, flags);
                    duk_get_prop_string(ctx, targidx, "set");
                    duk_dup(ctx, targidx);
                    duk_pull(ctx, -4); /* copied_k */
                    duk_pull(ctx, -4); /* copied_v */
                    duk_call_method(ctx, 2);
                    duk_pop(ctx);
                }
                duk_pop_2(ctx); /* entry, keystr */
            }
            duk_pop_2(ctx); /* enum, store */
        }
    }

    duk_enum(ctx, srcidx, DUK_ENUM_OWN_PROPERTIES_ONLY|DUK_ENUM_NO_PROXY_BEHAVIOR|DUK_ENUM_INCLUDE_HIDDEN|DUK_ENUM_INCLUDE_SYMBOLS|DUK_ENUM_SORT_ARRAY_INDICES);
    while(duk_next(ctx, -1, 1))
    {
        // [ ..., enum(-3), key(-2), value(-1) ]
        //printf("checking key %s\n", duk_get_string(ctx, -2));
        isdupobj=0;

        /* Skip the Map/Set internal store — entries are merged above. */
        if (src_is_ms) {
            const char *_ks = duk_get_string(ctx, -2);
            if (_ks && strcmp(_ks, DUK_HIDDEN_SYMBOL("map_store")) == 0) {
                duk_pop_2(ctx);
                continue;
            }
        }

        int type =rp_gettype(ctx, -1);

        // check for cyclic object references
        if(type == RP_TYPE_ARRAY || type == RP_TYPE_OBJECT) {
            p=duk_get_heapptr(ctx, -1);
            duk_push_sprintf(ctx, "d%p", p);
            if(duk_get_prop(ctx,0))
                isdupobj=1;
            else
                duk_pop(ctx);
        }

        if(isdupobj)
        {
            // [ ..., enum(-4), key(-3), value(-2), refvalue(-1) ]
            //replace object value with the one already copied below
            duk_replace(ctx, -2);
            // [ ..., enum(-3), key(-2), refvalue(-1) ]
        }
        else if(type == RP_TYPE_ARRAY)
        {
            if(flags & DEEPCOPY_APPENDARRAY)
            {
                duk_dup(ctx, -2); //the key
                if(duk_get_prop(ctx, targidx)) //check if key in target
                {
                    if(rp_gettype(ctx,-1)!=RP_TYPE_ARRAY)
                    {
                        //if not an array, overwrite
                        duk_pop(ctx);
                        duk_push_array(ctx);
                    }
                    // else we are appending the array
                }
                else
                {
                    //no key, use empty array
                    duk_pop(ctx);//undefined
                    duk_push_array(ctx);
                }
            }
            else
                duk_push_array(ctx);
            // [ ..., enum(-4), key(-3), value(-2), emptyArr(-1) ]
            i=duk_get_top_index(ctx);
            //printf("CopyArray\n");
            //prettyprintstack(ctx);
            _deepcopy(ctx, i, i-1, flags);

            // [ ..., key(-3), array(-2), copiedArr(-1) ]
            duk_remove(ctx, -2);
            // [ ..., key(-2), copiedArr(-1) ]
        }
        else if ( type == RP_TYPE_OBJECT)
        {
            int val_is_set = 0;
            int val_is_ms = rp_is_map_or_set(ctx, -1, &val_is_set);
            int val_is_re = !val_is_ms && rp_is_regexp(ctx, -1);
            int val_is_err = !val_is_ms && !val_is_re && rp_is_error(ctx, -1);

            duk_dup(ctx, -2); //the key
            int target_exists = duk_get_prop(ctx, targidx); //check if key in target

            if (val_is_re) {
                /* RegExp source/flags are intrinsic — always replace target slot. */
                duk_pop(ctx); /* target_at_key or undef */
                rp_push_regexp_clone(ctx, -1); /* source at -1 */
            }
            else if (val_is_err) {
                /* Error subclass/message are intrinsic — always replace target slot. */
                duk_pop(ctx);
                rp_push_error_clone(ctx, -1);
            }
            else if (!target_exists)
            {
                duk_pop(ctx);//undefined;
                if (val_is_ms) {
                    duk_get_global_string(ctx, val_is_set ? "Set" : "Map");
                    duk_new(ctx, 0);
                } else {
                    duk_push_object(ctx);
                }
            }
            else
            {
                if (val_is_ms) {
                    /* require existing target to be a Map/Set of the same kind,
                       else replace with a fresh one */
                    int t_set = 0;
                    if (!rp_is_map_or_set(ctx, -1, &t_set) || t_set != val_is_set) {
                        duk_pop(ctx);
                        duk_get_global_string(ctx, val_is_set ? "Set" : "Map");
                        duk_new(ctx, 0);
                    }
                } else if (rp_gettype(ctx, -1) != RP_TYPE_OBJECT) {
                    //overwrite value if value is not an object
                    duk_pop(ctx);
                    duk_push_object(ctx);
                }
            }
            //new target is at -1;
            i=duk_get_top_index(ctx);
            _deepcopy(ctx, i, i-1, flags);
            // [ ..., key(-3), object(-2), copiedObj(-1) ]
            duk_remove(ctx, -2);
            // [ ..., key(-2), copiedObj(-1) ]
        }
        else if ( (flags & DEEPCOPY_COPYBUFFER) && type==RP_TYPE_BUFFER)
        {
            duk_size_t sz;
            void *u8a, *constructor=NULL, *p2, *p = duk_get_buffer_data(ctx, -1, &sz);

            // less complicated to do this each time, rather than setting a global or thread local
            // and having to figure out from which thread and from which ctx/htctx/wsctx it originated.
            duk_get_global_string(ctx, "Uint8Array");
            u8a = duk_get_heapptr(ctx, -1);
            duk_pop(ctx);

            //if not a Uint8Array, create a new buffer using 'var ret=new oldbuffer.constructor(oldbuffer.length)'
            if(duk_get_prop_string(ctx, -1, "constructor"))
            {
                if(rp_gettype(ctx, -1) == RP_TYPE_FUNCTION)
                {
                    constructor = duk_get_heapptr(ctx, -1);
                    if(constructor != u8a)
                    {
                        duk_get_prop_string(ctx, -2, "length");
                        duk_new(ctx, 1);
                        p2=duk_get_buffer_data(ctx, -1, &sz);
                    }
                    else
                        constructor=NULL;
                }
            }

            if (!constructor)
            {
                // its some type of plain buffer (Uint8Array)
                duk_pop(ctx); // from get_prop(constructor) - undef or u8a constructor or something that wasn't a function

                if(duk_is_dynamic_buffer(ctx, -1))
                    p2=duk_push_dynamic_buffer(ctx, sz);
                else
                    p2=duk_push_fixed_buffer(ctx, sz);
            }

            memcpy(p2, p, (size_t)sz);  //copy data

            //  [ ..., enum(-4), key(-3), oldBuffer(-2), newBuffer(-1) ]
            duk_replace(ctx, -2);  //replace old object with copied object
            //  [ ..., enum(-3), key(-2), newBuffer(-1) ]
        }
        // else, [ ..., enum(-3), key(-2), value(-1) ] already in place

        if( (flags &DEEPCOPY_APPENDARRAY) && rp_gettype(ctx, targidx) == RP_TYPE_ARRAY)
        {
           duk_put_prop_index(ctx, targidx, duk_get_length(ctx,targidx));
           duk_pop(ctx);//unused index
        }
        else
            duk_put_prop(ctx, targidx);
        //printf("after:\n");
        //prettyprintstack(ctx);
        // [ ..., enum(-1) ]
    }

    duk_remove(ctx, -1); //enum
}

static duk_ret_t deepCopy(duk_context *ctx) {
    duk_idx_t top, i;
    int flags=DEEPCOPY_COPYBUFFER;

    if(duk_is_boolean(ctx, 0))
    {
        if(duk_get_boolean(ctx,0))
            flags |= DEEPCOPY_APPENDARRAY;
        duk_remove(ctx, 0);
    }

    if(duk_is_boolean(ctx, 0))
    {
        if(!duk_get_boolean(ctx,0))
            flags &= ~(DEEPCOPY_COPYBUFFER);
        duk_remove(ctx, 0);
    }

    // for cyclic/self referencing object detection
    duk_push_object(ctx);
    duk_insert(ctx, 0);

    top=duk_get_top(ctx);

    for(i=1;i<top;i++)
        if(rp_gettype(ctx, i) != RP_TYPE_OBJECT)
            RP_THROW(ctx, "deepCopy: arguments must be plain Objects");

    for(i=2;i<top;i++)
        _deepcopy(ctx, 1, i, flags);

    duk_pull(ctx, 1);
    return 1;
}

static void libevent_message_callback (int severity, const char *msg)
{
    const char *s;
    RPTHR * thr = get_current_thread();
    duk_context *ctx = thr->ctx;
    duk_idx_t top = duk_get_top(ctx);

    switch (severity) {
        case _EVENT_LOG_DEBUG: s = "debug"; break;
        case _EVENT_LOG_MSG:   s = "msg";   break;
        case _EVENT_LOG_WARN:  s = "warn";  break;
        case _EVENT_LOG_ERR:   s = "error"; break;
        default:               s = "?";     break; /* never reached */
    }

    if(duk_get_global_string(ctx, DUK_HIDDEN_SYMBOL("libevent_msg_callback")))
    {
        duk_push_string(ctx, s);
        duk_push_string(ctx, msg);
        if(duk_pcall(ctx, 2))
        {
            const char *errmsg = rp_push_error(ctx, -1, "eventCallback:", 0);
            fprintf(stderr, "%s\n", errmsg);
        }
    }
    else
        fprintf(stderr, "libevent: [%s] %s\n", s, msg);

    duk_set_top(ctx,top);

    return;
}

static duk_ret_t register_libevent_msg_callback(duk_context *ctx)
{
    REQUIRE_FUNCTION(ctx, 0, "eventCallback: argument must be a function (callback for event messages)");

    duk_put_global_string(ctx, DUK_HIDDEN_SYMBOL("libevent_msg_callback"));
    return 0;
}

/* Start wordReplace functions */
#define MAX_LINE_LEN 1024

typedef struct {
    char *key;         // lowercase word used as hash key
    char *substitute;  // replacement word
} WordEntry;

typedef struct {
    WordEntry **list;
    size_t      len;
    size_t      refs;
} WordMap;

static void trim_beg(char *str)
{
    while (isspace((unsigned char)*str)) memmove(str, str + 1, strlen(str));
}
#define WPARSEERR_NONE 0
#define WPARSEERR_DQ 1
#define WPARSEERR_SQ 2
#define WPARSEERR_SP 3
#define WPARSEERR_CL 4
static char *wparseerr[] = {
    "",
    "unmatched double quote",
    "unmatched single quote",
    "search word cannot contain white space",
    "missing colon"
};

static int trim(char *str, int check_whitespace) {
    trim_beg(str);
    size_t len = strlen(str);
    if(*str == '"')
    {
        char *p=str;
        memmove(str, str + 1, strlen(str));
        len=0;
        while(*p && *p!='"')
            len++,p++;
        if(!*p)
            return WPARSEERR_DQ;
        *p='\0';
        return WPARSEERR_NONE;
    }
    else if(*str == '\'')
    {
        char *p=str;;
        memmove(str, str + 1, strlen(str));
        len=0;
        while(*p && *p!='\'')
            len++,p++;
        if(!*p)
            return WPARSEERR_SQ;
        *p='\0';
        return WPARSEERR_NONE;
    }

    while (len > 0 && isspace((unsigned char)str[len - 1]))
        str[--len] = '\0';

    if(check_whitespace)
    {
        while(*str)
        {
            if(isspace(*str))
                return WPARSEERR_SP;
            str++;
        }
    }

    return WPARSEERR_NONE;
}

WordMap *new_WordMap()
{
    WordMap *map=NULL;
    REMALLOC(map, sizeof(WordMap));
    map->list=NULL;
    map->len=0;
    map->refs=1;
    return map;
}

char *utf8proc_str_tolower(const char *input) {
    if (!input) return NULL;

    utf8proc_uint8_t *lowered = NULL;

    utf8proc_ssize_t result = utf8proc_map(
        (const utf8proc_uint8_t *)input,
        -1, // NUL-terminated input
        &lowered,
        UTF8PROC_CASEFOLD | UTF8PROC_COMPOSE | UTF8PROC_NULLTERM
    );

    if (result < 0) {
        // Error occurred, result is negative error code
        return NULL;
    }

    return (char *)lowered; // malloc'd UTF-8 string; caller must free
}

// Add a mapping
static void add_entry(WordMap *map, const char *original, const char *substitute, int casecmp)
{
    char *key = strdup(original);
    if (!key) exit(EXIT_FAILURE);

    if(casecmp)
    {
        char *p = utf8proc_str_tolower(key);
        if(p){
            free(key);
            key=p;
        }
    }

    WordEntry *entry = NULL;
    REMALLOC(entry, sizeof(WordEntry));
    if (!entry) exit(EXIT_FAILURE);

    entry->key = key;
    entry->substitute = strdup(substitute);
    if (!entry->substitute)
    {
        free(entry->key);
        free(entry);
        exit(EXIT_FAILURE);
    }
    map->len++;
    REMALLOC(map->list, sizeof(WordEntry*) * map->len);
    map->list[map->len-1] = entry;
}

static int compare_entries(void const *a, void const *b)
{
  char *as = (char *)(*(WordEntry **)a)->key;
  char *bs = (char *)(*(WordEntry **)b)->key;
  return strcmp(as, bs);
}

static void sort_WordMap(WordMap *map)
{
    qsort(map->list, map->len, sizeof(WordEntry*), compare_entries);
}

static char * find_entry(WordMap *map, const char *key)
{
    WordEntry entry, *entry_p=&entry, **res;
    entry.key=(char*)key;
    res = bsearch(&entry_p, map->list, map->len, sizeof(WordEntry*), compare_entries);
    if(res)
        return (*res)->substitute;
    return NULL;
}

// Load mappings from a string with lines like "word: replacement"
static int load_mappings_from_string(WordMap *map, const char *input, int casecmp, int *lineno)
{
    char line[MAX_LINE_LEN];
    const char *ptr = input;
    int ret=0;

    *lineno=0;

    while (*ptr)
    {
        size_t len = 0, i=0;
        while (*ptr && *ptr != '\n' && len < MAX_LINE_LEN - 1)
            line[len++] = *ptr++;
        if (*ptr == '\n') ptr++;
        line[len] = '\0';

        (*lineno)++;
        //blank lines and comments
        if (len == 0 || *line == '#')
            continue;
        for (i=0;i<len;i++)
        {
            if(!isspace(line[i]))
                break;
        }
        if(i==len) //all spaces
            continue;;

        char *colon = strchr(line, ':');
        if (!colon)
            return WPARSEERR_CL;

        *colon = '\0';
        char *key = line;
        char *val = colon + 1;

        if( (ret=trim(key,1)) )
            return ret;
        if( (ret=trim(val,0)) )
            return ret;

        //printf("adding %s -> %s\n", key, val);
        if (strlen(key) > 0 && strlen(val) > 0) {
            add_entry(map, key, val, casecmp);
        }
    }
    sort_WordMap(map);
    return 0;
}

// Free the hash map
static WordMap *free_map(WordMap *map) {
    WordEntry *cur;
    int i=0;
    if(!map)
        return NULL;
    for(;i<map->len;i++)
    {
        cur=map->list[i];
        free(cur->key);
        free(cur->substitute);
        free(cur);
    }
    free(map->list);
    free(map);
    return NULL;
}

static int load_mappings_from_object(duk_context *ctx, WordMap *map, duk_idx_t obj_idx, int casecmp)
{
    //load from filehandle
    if( duk_has_prop_string(ctx,0,DUK_HIDDEN_SYMBOL("filehandle")) )
    {
        // in order for duk_rp_fread to have a proper stack, we must call indirectly
        duk_push_c_function(ctx, duk_rp_fread, 4);
        duk_dup(ctx, 0);
        duk_push_true(ctx);
        duk_push_undefined(ctx);
        duk_push_undefined(ctx);
        duk_call(ctx, 4);
        const char *s = duk_get_string(ctx, -1);
        int lineno;
        int err=load_mappings_from_string(map, s, casecmp, &lineno);
        if(err)
        {
            free_map(map);
            RP_THROW(ctx, "rampart.utils.wordReplace(): %s on line %d", wparseerr[err], lineno);
        }
        duk_pop(ctx);// the file
        return 0;
    }

    char *key, *val, *p;
    duk_enum(ctx, obj_idx, 0);
    while(duk_next(ctx, -1, 1))
    {
        key=strdup(duk_get_string(ctx,-2));
        p=key;
        while(*p)
        {
            if(isspace(*p))
            {
                free_map(map);
                RP_THROW(ctx, "rampart.utils.wordReplace(): %s in key '%s'", wparseerr[WPARSEERR_SP], key);
            }

            p++;
        }
        val=strdup(duk_safe_to_string(ctx, -1));
        add_entry(map, key, val, casecmp);
        duk_pop_2(ctx);
    }
    duk_pop(ctx);//enum
    sort_WordMap(map);
    return 0;
}

#define REPLACE_SPLIT_ON_PUNCT         (1<<0)
#define REPLACE_INCLUDE_LEADING_PUNCT  (1<<1)
#define REPLACE_INCLUDE_TRAILING_PUNCT (1<<2)
#define REPLACE_RESPECT_CASE           (1<<3)
#define REPLACE_IGNORE_HYPHEN          (1<<4)


int is_utf8_alnum(const char *s, size_t *len) {

    if (!*s || !len)
    {
        *len=1;
        return 0;
    }

    utf8proc_int32_t codepoint;
    ssize_t charlen = utf8proc_iterate((const utf8proc_uint8_t *)s, -1, &codepoint);

    if (charlen <= 0) {
        *len = 1; // fail-safe: move 1 byte to avoid infinite loop
        return 0;
    }

    *len = (size_t)charlen;

    utf8proc_category_t cat = utf8proc_category(codepoint);

    switch (cat) {
        case UTF8PROC_CATEGORY_LU: // Uppercase letter
        case UTF8PROC_CATEGORY_LL: // Lowercase letter
        case UTF8PROC_CATEGORY_LT: // Titlecase letter
        case UTF8PROC_CATEGORY_LM: // Modifier letter
        case UTF8PROC_CATEGORY_LO: // Other letter
        case UTF8PROC_CATEGORY_ND: // Decimal digit
        case UTF8PROC_CATEGORY_NL: // Letter number
        case UTF8PROC_CATEGORY_NO: // Other number
            return 1;
        default:
            return 0;
    }
}

// Append buffer safely with auto-expanding realloc
int append_to_output(char **output, size_t *out_len, size_t *out_cap, const char *text, size_t len) {
    if (*out_len + len + 1 >= *out_cap) {
        *out_cap = (*out_len + len + 1) * 2;
        char *new_buf = realloc(*output, *out_cap);
        if (!new_buf) return 0;
        *output = new_buf;
    }
    memcpy(*output + *out_len, text, len);
    *out_len += len;
    (*output)[*out_len] = '\0';
    return 1;
}

int is_utf8_space(const char *s, size_t *len_out) {
    if (!s) return 0;

    utf8proc_int32_t codepoint;
    ssize_t len = utf8proc_iterate((const utf8proc_uint8_t *)s, -1, &codepoint);

    if (len <= 0) {
        if(len_out)
            *len_out = 1;
        return 0;
    }

    if(len_out)
        *len_out = (size_t)len;

    utf8proc_category_t cat = utf8proc_category(codepoint);
    return (cat == UTF8PROC_CATEGORY_ZS || codepoint == 0x0009 || codepoint == 0x000A ||
            codepoint == 0x000B || codepoint == 0x000C || codepoint == 0x000D);
}

static char* replace_words(const char *input, WordMap *map, unsigned int flags) {
    size_t in_len = strlen(input);
    size_t out_cap = in_len * 2;
    char *output = NULL;

    REMALLOC(output, out_cap);
    output[0] = '\0';

    size_t out_len = 0;
    size_t i = 0;
    while (i < in_len)
    {
        size_t readlen = 0;
        // 1. Skip and copy whitespace (or punctuation if not splitting on it)
        if ( is_utf8_space(&input[i], &readlen) )
        {
            if (!append_to_output(&output, &out_len, &out_cap, &input[i], readlen))
                return NULL;

            i+=readlen;
            continue;
        }

        // Optionally treat punctuation as separators
        if (
              (flags & REPLACE_SPLIT_ON_PUNCT) &&
              !is_utf8_alnum(&input[i], &readlen)
           )
        {
            if (!append_to_output(&output, &out_len, &out_cap, &input[i], readlen))
                return NULL;
            if(
               !(flags & REPLACE_IGNORE_HYPHEN) ||
               input[i] != '-'
            )
            {
                i += readlen;
                continue;
            }
        }
        // Leading punctuation
        while (
                !(flags & REPLACE_INCLUDE_LEADING_PUNCT) &&
                i<in_len &&
                !is_utf8_alnum(&input[i], &readlen)
              )
        {
            if (!append_to_output(&output, &out_len, &out_cap, &input[i], readlen))
                return NULL;
            i += readlen;
            continue;
        }

        // Word core
        size_t word_start = i;
        while (i < in_len && !is_utf8_space(&input[i], NULL))
        {
            size_t temp_len = 0;
            if (
                !is_utf8_alnum(&input[i], &temp_len) &&
                flags & REPLACE_SPLIT_ON_PUNCT
            ) {
                //printf("splitting on '%c'\n", input[i]);
                break;
            }
            i+=temp_len;
        }
        size_t word_len = i - word_start;

        // Trailing punctuation: Yippee!!!! -> Yippee
        // scan from beginning of word in order to get utf-8
        size_t trailing_start = i, trailing_len=0;
        if( !(flags & REPLACE_INCLUDE_TRAILING_PUNCT) ){
            size_t marker = 0, j=word_start;

            while(j<i)
            {
                if( !is_utf8_alnum(&input[j], &readlen) )
                {
                    if(!marker) // the beginning of a new run of punct
                        marker=j;
                    j+=readlen;
                }
                else
                {
                    marker=0; // non-punctuation
                    j+=readlen;
                }
            }
            // if it ends in punct, marker will be non-zero and the position
            // of the last run of punct.
            if( marker )
            {
                word_len = marker - word_start;
                trailing_start = marker;
                trailing_len = i - marker;
            }
        }

        // Isolate and lowercase word for lookup
        char *lookup = strndup(&input[word_start], word_len);
        if (!lookup)
        {
            free(output);
            return NULL;
        }
        if ( !(flags & REPLACE_RESPECT_CASE) )
        {
            char *p=utf8proc_str_tolower(lookup);
            if(p) {
                free(lookup);
                lookup=p;
            }
        }
        //printf("lookup='%s'\n",lookup);
        char *entry = find_entry(map, lookup);
        //printf("lookup='%s'  entry='%s'\n", lookup, entry);
        free(lookup);

        // 3. Append output: [replacement or word][trailing]
        if (entry)
        {
            if (!append_to_output(&output, &out_len, &out_cap, entry, strlen(entry)) )
                return NULL;
        }
        else
        {
            if (!append_to_output(&output, &out_len, &out_cap, &input[word_start], word_len))
                return NULL;
        }

        if (trailing_len && !append_to_output(&output, &out_len, &out_cap, &input[trailing_start], trailing_len))
            return NULL;
    }

    return output;
}

duk_ret_t word_replace_finalizer(duk_context *ctx)
{
    WordMap *map;

    if(! duk_get_prop_string(ctx, 0, DUK_HIDDEN_SYMBOL("wordmap")) )
        RP_THROW(ctx, "rampart.utils.wordReplace: No word map found"); //won't happen

    map = (WordMap *)duk_get_pointer(ctx, -1);

    map->refs--;
    if(!map->refs)
        free_map(map);

    return 0;
}

duk_ret_t word_thread_copy_callback(duk_context *ctx)
{
    WordMap *map;

    if(!duk_get_prop_string(ctx, 0, DUK_HIDDEN_SYMBOL("wordmap")))
        RP_THROW(ctx, "error in copy of wordReplace instance to new thread");
    map=duk_get_pointer(ctx, -1);

    if(!map)
        RP_THROW(ctx, "error in copy of wordReplace instance to new thread");

    (map->refs)++;

    return 0;
}


duk_ret_t word_replace_main(duk_context *ctx)
{
    WordMap *map;
    unsigned int flags=0;
    const char *rs = REQUIRE_STRING(ctx, 0, "rampart.utils.wordReplace: String required as argument");

    duk_push_this(ctx);

    if(! duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("wordmap")) )
        RP_THROW(ctx, "rampart.utils.wordReplace: No word map found"); //won't happen
    map = (WordMap *)duk_get_pointer(ctx, -1);
    duk_pop(ctx);

    if(duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("flags")))
    {
        flags=duk_get_int_default(ctx, -1, 0);
    }
    duk_pop(ctx);

    if(duk_is_boolean(ctx, 1))
    {
        if(duk_get_boolean(ctx,1))
            flags |= REPLACE_RESPECT_CASE;
        else
            flags &= ~REPLACE_RESPECT_CASE;
    }
    else if (!duk_is_undefined(ctx, 1))
    {
        REQUIRE_OBJECT(ctx, 1, "rampart.utils.wordReplace():  second argument must be a Boolean (respectCase) or an Object");
        duk_enum(ctx, 1, 0);
        while(duk_next(ctx, -1, 1))
        {
            const char *key = duk_get_string(ctx, -2);
            unsigned int val=REQUIRE_BOOL(ctx, -1, "rampart.utils.wordReplace(list, {\"%s\":...}): values for all options must be a Boolean", key);
            int setflag=0;
            if( !strcasecmp(key,"respectcase") ) {
                setflag = REPLACE_RESPECT_CASE;
            } else if( !strcasecmp(key,"includetrailingpunct") ) {
                setflag = REPLACE_INCLUDE_TRAILING_PUNCT;
            } else if( !strcasecmp(key,"includeleadingpunct") ) {
                setflag = REPLACE_INCLUDE_LEADING_PUNCT;
            } else if( !strcasecmp(key,"splitonpunct") ) {
                setflag = REPLACE_SPLIT_ON_PUNCT;
            } else if( !strcasecmp(key,"ignorehyphen") ) {
                setflag = REPLACE_IGNORE_HYPHEN;
            } else {
                RP_THROW(ctx, "rampart.utils.wordReplace(list, {\"%s\":...}): option unknown", key);
            }
            duk_pop_2(ctx); // key, val from duk_next

            if(val)
                flags |= setflag;
            else
                flags &= ~setflag;
        }
        duk_pop(ctx); // enum
    }

    char *output = replace_words(rs, map, flags);
    if(output)
    {
        duk_push_string(ctx, output);
        free(output);
    }
    else //some kind of error
        duk_dup(ctx, 0);

    return 1;
}

duk_ret_t word_replace_new(duk_context *ctx)
{
    WordMap *map=NULL;
    int err, flags=0;

    if (!duk_is_constructor_call(ctx))
        RP_THROW(ctx, "rampart.utils.wordReplace():  Must be called with 'new rampart.utils.wordReplace(list[, options])");

    int type = rp_gettype(ctx, 0);

    if(type != RP_TYPE_STRING && type != RP_TYPE_OBJECT && type != RP_TYPE_FILEHANDLE)
        RP_THROW(ctx, "rampart.utils.wordReplace():  Must be called with 'new rampart.utils.wordReplace(list[, options])");

    if(duk_is_boolean(ctx, 1) && duk_get_boolean(ctx, 1))
        flags |= REPLACE_RESPECT_CASE;
    else if (!duk_is_undefined(ctx, 1))
    {
        REQUIRE_OBJECT(ctx, 1, "rampart.utils.wordReplace():  second argument must be a Boolean (respectCase) or an Object");
        duk_enum(ctx, 1, 0);
        while(duk_next(ctx, -1, 1))
        {
            const char *key = duk_get_string(ctx, -2);
            int val=REQUIRE_BOOL(ctx, -1, "rampart.utils.wordReplace(list, {\"%s\":...}): values for all options must be a Boolean", key);
            int setflag=0;
            if( !strcasecmp(key,"respectcase") ) {
                setflag = REPLACE_RESPECT_CASE;
            } else if( !strcasecmp(key,"includetrailingpunct") ) {
                setflag = REPLACE_INCLUDE_TRAILING_PUNCT;
            } else if( !strcasecmp(key,"includeleadingpunct") ) {
                setflag = REPLACE_INCLUDE_LEADING_PUNCT;
            } else if( !strcasecmp(key,"splitonpunct") ) {
                setflag = REPLACE_SPLIT_ON_PUNCT;
            } else if( !strcasecmp(key,"ignorehyphen") ) {
                setflag = REPLACE_IGNORE_HYPHEN;
            } else {
                RP_THROW(ctx, "rampart.utils.wordReplace(list, {\"%s\":...}): option unknown", key);
            }
            duk_pop_2(ctx); // key, val from duk_next

            if(val)
                flags |= setflag;
        }
        duk_pop(ctx); // enum
    }

    int case_ignore = !( flags & REPLACE_RESPECT_CASE);

    duk_push_object(ctx);
    map = new_WordMap();
    if(type==RP_TYPE_STRING)
    {
        const char *s = duk_get_string(ctx, 0);
        int lineno;
        err=load_mappings_from_string(map, s, case_ignore, &lineno);
        if(err)
        {
            free_map(map);
            RP_THROW(ctx, "rampart.utils.wordReplace(): %s on line %d\n", wparseerr[err], lineno);
        }
    }
    else
    {
        load_mappings_from_object(ctx, map, 0, case_ignore);
    }

    duk_push_pointer(ctx, map);
    duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("wordmap"));

    duk_push_c_function(ctx, word_replace_main, 2);
    duk_put_prop_string(ctx, -2, "exec");

    duk_push_c_function(ctx, word_replace_main, 2);
    duk_put_prop_string(ctx, -2, "replace");

    duk_push_c_function(ctx, word_thread_copy_callback, 1);
    duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("objOnCopyCallback"));

    duk_push_int(ctx, flags);
    duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("flags"));

    duk_push_c_function(ctx, word_replace_finalizer,1);
    duk_set_finalizer(ctx, -2);

    return 1;
}

/* End wordReplace functions */

static int locale_supports_utf8() {
    const char *loc = setlocale(LC_CTYPE, NULL);
    if (loc && strstr(loc, "UTF-8")) return 1;

    const char *cs = nl_langinfo(CODESET);
    if (cs && strstr(cs, "UTF-8")) return 1;

    // Try encoding a known wide character as UTF-8
    mbstate_t state = {0};
    wchar_t wc = L'é';
    char mb[MB_CUR_MAX];
    size_t len = wcrtomb(mb, wc, &state);
    return (len == 2 && (unsigned char)mb[0] == 0xC3 && (unsigned char)mb[1] == 0xA9);
}

/* printf funcs, string funcs, file funcs and other misc - a bit of a misnomer now */
/* Once per process: this init runs for every thread's context, and must not
   re-init a mutex another thread holds.  The output locks are recursive since
   formatting can run JS that prints (a toJSON calling printf). */
static pthread_once_t rampart_locks_once = PTHREAD_ONCE_INIT;

static void rampart_locks_init(void)
{
    pthread_mutexattr_t attr;

    if (pthread_mutexattr_init(&attr) != 0 ||
        pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE) != 0 ||
        pthread_mutex_init(&pflock, &attr) != 0 ||
        pthread_mutex_init(&pflock_err, &attr) != 0 ||
        pthread_mutex_init(&loglock, &attr) != 0 ||
        pthread_mutex_init(&errlock, &attr) != 0)
    {
        fprintf(stderr, "could not init output locks\n");
        exit(1);
    }
    pthread_mutexattr_destroy(&attr);
    RP_PTINIT(&blist_lock);
}

void duk_printf_init(duk_context *ctx)
{
    //libevent callback for warn/error/etc messages
    event_set_log_callback(libevent_message_callback);

    if (!duk_get_global_string(ctx, "rampart"))
    {
        duk_pop(ctx);
        duk_push_object(ctx);
    }
    if(!duk_get_prop_string(ctx,-1,"utils"))
    {
        duk_pop(ctx);
        duk_push_object(ctx);
    }

    duk_push_c_function(ctx, word_replace_new, 2 /*nargs*/);
    duk_put_prop_string(ctx, -2, "wordReplace");

    duk_push_c_function(ctx, deepCopy, DUK_VARARGS);
    duk_put_prop_string(ctx, -2, "deepCopy");

    duk_push_c_function(ctx, duk_rp_to_json_safe, 1);
    duk_put_prop_string(ctx, -2, "toJsonSafe");

    duk_push_c_function(ctx, duk_rp_printf, DUK_VARARGS);
    duk_put_prop_string(ctx, -2, "printf");

    duk_push_c_function(ctx, duk_rp_sprintf, DUK_VARARGS);
    duk_put_prop_string(ctx, -2, "sprintf");

    duk_push_c_function(ctx, duk_rp_fprintf, DUK_VARARGS);
    duk_put_prop_string(ctx, -2, "fprintf");

    duk_push_c_function(ctx, duk_rp_bprintf, DUK_VARARGS);
    duk_put_prop_string(ctx, -2, "bprintf");

    duk_push_c_function(ctx, duk_rp_abprintf, DUK_VARARGS);
    duk_put_prop_string(ctx, -2, "abprintf");

    duk_push_c_function(ctx, duk_rp_fopen, 3);
    duk_put_prop_string(ctx, -2, "fopen");

    duk_push_c_function(ctx, duk_rp_fopen_buffer, 2);
    duk_put_prop_string(ctx, -2, "fopenBuffer");

    duk_push_c_function(ctx, duk_rp_forkpty, DUK_VARARGS);
    duk_put_prop_string(ctx, -2, "forkpty");

    duk_push_c_function(ctx, duk_rp_forkpipe, DUK_VARARGS);
    duk_put_prop_string(ctx, -2, "forkpipe");

    duk_push_c_function(ctx, rp_fork, DUK_VARARGS);
    duk_put_prop_string(ctx, -2, "fork");

    duk_push_c_function(ctx, rp_daemon, DUK_VARARGS);
    duk_put_prop_string(ctx, -2, "daemon");

    duk_push_c_function(ctx, rp_newpipe, 0);
    duk_put_prop_string(ctx, -2, "newPipe");

#ifdef RP_UTILS_ENABLE_MMAP
    // this never worked properly, and when it did work, wasn't faster than just using pipe
    duk_push_c_function(ctx,  rp_new_memmap, 2);
    duk_put_prop_string(ctx, -2, "newMmap");
#endif

    duk_push_c_function(ctx, duk_rp_fclose, 1);
    duk_put_prop_string(ctx, -2, "fclose");

    duk_push_c_function(ctx, duk_rp_fflush, 1);
    duk_put_prop_string(ctx, -2, "fflush");

    duk_push_c_function(ctx, duk_rp_fseek, 3);
    duk_put_prop_string(ctx, -2, "fseek");

    duk_push_c_function(ctx, duk_rp_ftell, 1);
    duk_put_prop_string(ctx, -2, "ftell");

    duk_push_c_function(ctx, duk_rp_rewind, 1);
    duk_put_prop_string(ctx, -2, "rewind");

    duk_push_c_function(ctx, duk_rp_fread, 4);
    duk_put_prop_string(ctx, -2, "fread");

    duk_push_c_function(ctx, duk_rp_fgets, 3);
    duk_put_prop_string(ctx, -2, "fgets");

    duk_push_c_function(ctx, duk_rp_getchar, 2);
    duk_put_prop_string(ctx, -2, "getchar");

    duk_push_c_function(ctx, rp_repl, 1);
    duk_push_c_function(ctx, repl_refresh, 0);
    duk_put_prop_string(ctx, -2, "refresh");
    duk_push_c_function(ctx, repl_interrupt, 1);
    duk_put_prop_string(ctx, -2, "interrupt");
    duk_push_c_function(ctx, repl_get_history, 0);
    duk_put_prop_string(ctx, -2, "getHistory");
    duk_push_c_function(ctx, repl_replace_history, 1);
    duk_put_prop_string(ctx, -2, "replaceHistory");
    duk_push_c_function(ctx, repl_append_history, 1);
    duk_put_prop_string(ctx, -2, "appendHistory");
    duk_put_prop_string(ctx, -2, "repl");

    duk_push_c_function(ctx, duk_rp_fwrite, 4);
    duk_put_prop_string(ctx, -2, "fwrite");

    duk_push_c_function(ctx, duk_rp_getType, 1);
    duk_put_prop_string(ctx, -2, "getType");

    duk_push_c_function(ctx, duk_rp_datefmt, 4);
    duk_put_prop_string(ctx, -2, "dateFmt");

    duk_push_c_function(ctx, duk_rp_scandate, 3);
    duk_put_prop_string(ctx, -2, "scanDate");

    duk_push_c_function(ctx, rp_auto_scandate, 2);
    duk_put_prop_string(ctx, -2, "autoScanDate");

    duk_push_c_function(ctx, load_tz_info, 1);
    duk_put_prop_string(ctx, -2, "timezone");

    duk_push_object(ctx);
    duk_push_string(ctx,"accessLog");
    duk_put_prop_string(ctx,-2,"stream");
    mark_as_fh();
    pushffunc("fprintf",    func_fprintf,   DUK_VARARGS );
    pushffunc("fflush",     func_fflush,    0           );
    pushffunc("fwrite",     func_fwrite,    3           );
    duk_put_prop_string(ctx, -2,"accessLog");

    duk_push_object(ctx);
    duk_push_string(ctx,"errorLog");
    duk_put_prop_string(ctx,-2,"stream");
    mark_as_fh();
    pushffunc("fprintf",    func_fprintf,   DUK_VARARGS );
    pushffunc("fflush",     func_fflush,    0           );
    pushffunc("fwrite",     func_fwrite,    3           );
    duk_put_prop_string(ctx, -2,"errorLog");

    duk_push_object(ctx);
    duk_push_string(ctx,"stdout");
    duk_put_prop_string(ctx,-2,"stream");
    mark_as_fh();
    pushffunc("fprintf",    func_fprintf,   DUK_VARARGS );
    pushffunc("fflush",     func_fflush,    0           );
    pushffunc("fwrite",     func_fwrite,    3           );
    duk_put_prop_string(ctx, -2,"stdout");

    duk_push_object(ctx);
    duk_push_string(ctx,"stderr");
    duk_put_prop_string(ctx,-2,"stream");
    mark_as_fh();
    pushffunc("fprintf",    func_fprintf,   DUK_VARARGS );
    pushffunc("fflush",     func_fflush,    0           );
    pushffunc("fwrite",     func_fwrite,    3           );
    duk_put_prop_string(ctx, -2,"stderr");

    duk_push_object(ctx);
    duk_push_string(ctx,"stdin");
    duk_put_prop_string(ctx,-2,"stream");
    mark_as_fh();
    pushffunc("fread",      func_fread,     3           );
    pushffunc("readLine",   func_readline,  0           );
    pushffunc("fgets",      func_fgets,     1           );
    duk_push_c_function(ctx, duk_rp_getchar, 1);
    duk_put_prop_string(ctx, -2, "getchar");
    duk_put_prop_string(ctx, -2, "stdin");

    duk_push_c_function(ctx, print_simplified_err, 2);
    duk_put_prop_string(ctx, -2, "errorConfig");

    duk_push_c_function(ctx,register_libevent_msg_callback, 1);
    duk_put_prop_string(ctx, -2, "eventCallback");

    duk_put_prop_string(ctx, -2,"utils");
    duk_put_global_string(ctx,"rampart");

    duk_get_global_string(ctx, "Duktape");
    duk_push_c_function(ctx, rp_error_throw, 1);
    duk_put_prop_string(ctx, -2, "errThrow");
    duk_pop(ctx);


    pthread_once(&rampart_locks_once, rampart_locks_init);


    /* init all first */
    if (setlocale(LC_ALL, "") == NULL)
            setlocale(LC_ALL, "en_US.UTF-8");

    /* initialize locale from env */
    char *loc;
#define rp_initloc(x) do{\
    loc = getenv(#x);\
    if(loc)\
        setlocale(x, loc);\
    else\
        setlocale(x, "");\
}while(0)

    rp_initloc(LC_COLLATE);
    rp_initloc(LC_CTYPE);
    rp_initloc(LC_MESSAGES);
    rp_initloc(LC_MONETARY);
    rp_initloc(LC_NUMERIC);
    rp_initloc(LC_TIME);

    int haveutf8=0;

    do {
        if (setlocale(LC_CTYPE, "") && locale_supports_utf8()) {
            haveutf8=1;
            break;
        }

        // some fallback UTF-8 locales
        const char *utf8_locales[] = {
            "en_US.UTF-8", "C.UTF-8", "POSIX.UTF-8", "en_GB.UTF-8", NULL
        };

        for (int i = 0; utf8_locales[i]; i++) {
            const char *loc=utf8_locales[i];
            if(!loc)
                break;
            if (setlocale(LC_CTYPE, loc) && locale_supports_utf8()) {
                haveutf8=1;
                break;
            }
        }
    } while(0);

    if(!haveutf8)
        fprintf(stderr, "warning - could not set a utf-8 locale.  Some functions may fail.\n");

    loc = setlocale(LC_ALL, NULL);
    strcpy(locale_as_set, loc);

    /* initialize locale date formats *
    char *dtf = nl_langinfo(D_T_FMT);

    strcpy(dfmt, nl_langinfo(D_FMT));
    if(dfmt[7]=='y')
    {
        strcpy(dfmtY, dfmt);
        dfmtY[7]='Y';
        sprintf(dtfmtY, "%s %s", dfmtY, nl_langinfo(T_FMT));
        sprintf(dtfmtYa, "%s %%I:%%M:%%S %%p", dfmtY);
        sprintf(dtfmtYz, "%s %s %%z", dfmtY, nl_langinfo(T_FMT));
        sprintf(dtfmtYaz, "%s %%I:%%M:%%S %%p %%z", dfmtY);
        strcpy(dmfmt, dfmt);
        dmfmt[5]='\0'; // "%m/%d" or "%d/%m"
    }
    else if(dfmt[7]=='Y')
    {
        strcpy(dfmtY, dfmt);
        dfmtY[7]='y';
        sprintf(dtfmtY, "%s %s", dfmtY, nl_langinfo(T_FMT));
        sprintf(dtfmtYa, "%s %%I:%%M:%%S %%p", dfmtY);
        sprintf(dtfmtYz, "%s %s %%z", dfmtY, nl_langinfo(T_FMT));
        sprintf(dtfmtYaz, "%s %%I:%%M:%%S %%p %%z", dfmtY);
        strcpy(dmfmt, dfmt);
        dmfmt[5]='\0'; // "%m/%d" or "%d/%m"
    }
    else //this shoudn't happen
    {
        *dfmtY  ='\0';
        *dtfmtY ='\0';
        *dtfmtYa ='\0';
        *dtfmtYz ='\0';
        *dtfmtYaz ='\0';
        *dmfmt  ='\0';
    }
    //strcpy(dtfmt, dtf);
    strcpy(tfmt, nl_langinfo(T_FMT));
    sprintf(dtfmt3, "%s %s", dfmt, tfmt);
    sprintf(dtfmt3a, "%s %%I:%%M:%%S %%p", dfmt);
    sprintf(dtfmt3az, "%s %%I:%%M:%%S %%p %%z", dfmt);

    if(dtf[0]=='%' && dtf[1]=='a' && dtf[2]==' ')
        strcpy(dtfmt2, &dtf[3]);
    else
        *dtfmt3='\0';

    strcpy(cfmtz, dtf);
    strcat(cfmtz, " %z");

    */

}

/*  duk_console.c
 *  Minimal 'console' binding.
 *
 *  https://github.com/DeveloperToolsWG/console-object/blob/master/api.md
 *  https://developers.google.com/web/tools/chrome-devtools/debug/console/console-reference
 *  https://developer.mozilla.org/en/docs/Web/API/console
 */

// with additions for rampart

/* XXX: Add some form of log level filtering. */

/* XXX: Should all output be written via e.g. console.write(formattedMsg)?
 * This would make it easier for user code to redirect all console output
 * to a custom backend.
 */

/* XXX: Init console object using duk_def_prop() when that call is available. */

static duk_ret_t duk__console_log_helper(duk_context *ctx, const char *error_name) {
    duk_uint_t flags = (duk_uint_t) duk_get_current_magic(ctx);
    FILE *output = (flags & DUK_CONSOLE_STDOUT_ONLY) ? stdout : stderr;
    const char *out;
    duk_idx_t n = duk_get_top(ctx);
    duk_idx_t i;

    duk_get_global_string(ctx, "console");
    duk_get_prop_string(ctx, -1, "format");

    for (i = 0; i < n; i++) {
/*        if(duk_is_error(ctx, i))
        {
            (void)rp_push_error(ctx, -1, NULL, rp_print_error_lines);
            duk_replace(ctx, i);
        }
        else
*/        if (duk_check_type_mask(ctx, i, DUK_TYPE_MASK_OBJECT))
        {
            /* Slow path formatting. */
            duk_dup(ctx, -1);  /* console.format */
            duk_dup(ctx, i);
            duk_call(ctx, 1);
            duk_replace(ctx, i);  /* arg[i] = console.format(arg[i]); */
        }
    }

    duk_pop_2(ctx);

    duk_push_string(ctx, " ");
    duk_insert(ctx, 0);
    duk_join(ctx, n);

    if (error_name) {
        duk_push_error_object(ctx, DUK_ERR_ERROR, "%s", duk_require_string(ctx, -1));
        /// *
        duk_push_string(ctx, "name");
        duk_push_string(ctx, error_name);
        duk_def_prop(ctx, -3, DUK_DEFPROP_FORCE | DUK_DEFPROP_HAVE_VALUE);  // to get e.g. 'Trace: 1 2 3'
        duk_get_prop_string(ctx, -1, "stack");
        //*/
        //(void)rp_push_error(ctx, -1, NULL, rp_print_error_lines);
    }
    out=duk_to_string(ctx, -1);
    if(strchr(out,0xED)) {
        char *utf8_out = to_utf8(out);
        fprintf(output, "%s\n", utf8_out);
        free(utf8_out);
    } else
        fprintf(output, "%s\n", out);
    if (flags & DUK_CONSOLE_FLUSH) {
        fflush(output);
    }
    return 0;
}

static duk_ret_t duk__console_assert(duk_context *ctx) {
    if (duk_to_boolean(ctx, 0)) {
        return 0;
    }
    duk_remove(ctx, 0);

    return duk__console_log_helper(ctx, "AssertionError");
}

static duk_ret_t duk__console_log(duk_context *ctx) {
    return duk__console_log_helper(ctx, NULL);
}

static duk_ret_t duk__console_trace(duk_context *ctx) {
    return duk__console_log_helper(ctx, "Trace");
}

static duk_ret_t duk__console_info(duk_context *ctx) {
    return duk__console_log_helper(ctx, NULL);
}

static duk_ret_t duk__console_warn(duk_context *ctx) {
    return duk__console_log_helper(ctx, NULL);
}

static duk_ret_t duk__console_error(duk_context *ctx) {
    return duk__console_log_helper(ctx, "Error");
}

static duk_ret_t duk__console_dir(duk_context *ctx) {
    /* For now, just share the formatting of .log() */
    return duk__console_log_helper(ctx, 0);
}

static void duk__console_reg_vararg_func(duk_context *ctx, duk_c_function func, const char *name, duk_uint_t flags) {
    duk_push_c_function(ctx, func, DUK_VARARGS);
    duk_push_string(ctx, "name");
    duk_push_string(ctx, name);
    duk_def_prop(ctx, -3, DUK_DEFPROP_HAVE_VALUE | DUK_DEFPROP_FORCE);  /* Improve stacktraces by displaying function name */
    duk_set_magic(ctx, -1, (duk_int_t) flags);
    duk_put_prop_string(ctx, -2, name);
}

void duk_console_init(duk_context *ctx, duk_uint_t flags) {
    duk_uint_t flags_orig;

    /* If both DUK_CONSOLE_STDOUT_ONLY and DUK_CONSOLE_STDERR_ONLY where specified,
     * just turn off DUK_CONSOLE_STDOUT_ONLY and keep DUK_CONSOLE_STDERR_ONLY.
     */
    if ((flags & DUK_CONSOLE_STDOUT_ONLY) && (flags & DUK_CONSOLE_STDERR_ONLY)) {
        flags &= ~DUK_CONSOLE_STDOUT_ONLY;
    }
    /* Remember the (possibly corrected) flags we received. */
    flags_orig = flags;

    duk_push_object(ctx);

    /* Custom function to format objects; user can replace.
     * For now, try JX-formatting and if that fails, fall back
     * to ToString(v).
     */
    duk_eval_string(ctx,
        "(function (E) {"
            "return function format(v){"
                        "if(v instanceof Error) {"
                            "return String(v.stack);"
                        "}"
                "try{"
                    "return E('jx',v);"
                "}catch(e){"
                    "return String(v);"  /* String() allows symbols, ToString() internal algorithm doesn't. */
                "}"
            "};"
        "})(Duktape.enc)");
    duk_put_prop_string(ctx, -2, "format");

    flags = flags_orig;
    if (!(flags & DUK_CONSOLE_STDOUT_ONLY) && !(flags & DUK_CONSOLE_STDERR_ONLY)) {
        /* No output indicators were specified; these levels go to stdout. */
        flags |= DUK_CONSOLE_STDOUT_ONLY;
    }
    duk__console_reg_vararg_func(ctx, duk__console_assert, "assert", flags);
    duk__console_reg_vararg_func(ctx, duk__console_log, "log", flags);
    duk__console_reg_vararg_func(ctx, duk__console_log, "debug", flags);  /* alias to console.log */
    duk__console_reg_vararg_func(ctx, duk__console_trace, "trace", flags);
    duk__console_reg_vararg_func(ctx, duk__console_info, "info", flags);

    flags = flags_orig;
    if (!(flags & DUK_CONSOLE_STDOUT_ONLY) && !(flags & DUK_CONSOLE_STDERR_ONLY)) {
        /* No output indicators were specified; these levels go to stderr. */
        flags |= DUK_CONSOLE_STDERR_ONLY;
    }
    duk__console_reg_vararg_func(ctx, duk__console_warn, "warn", flags);
    duk__console_reg_vararg_func(ctx, duk__console_error, "error", flags);
    duk__console_reg_vararg_func(ctx, duk__console_error, "exception", flags);  /* alias to console.error */
    duk__console_reg_vararg_func(ctx, duk__console_dir, "dir", flags);

    duk_put_global_string(ctx, "console");

    /* Proxy wrapping: ensures any undefined console method calls are
     * ignored silently.  This was required specifically by the
     * DeveloperToolsWG proposal (and was implemented also by Firefox:
     * https://bugzilla.mozilla.org/show_bug.cgi?id=629607).  This is
     * apparently no longer the preferred way of implementing console.
     * When Proxy is enabled, whitelist at least .toJSON() to avoid
     * confusing JX serialization of the console object.
     */

    if (flags & DUK_CONSOLE_PROXY_WRAPPER) {
        /* Tolerate failure to initialize Proxy wrapper in case
         * Proxy support is disabled.
         */
        (void) duk_peval_string_noresult(ctx,
            "(function(){"
                "var D=function(){};"
                "var W={toJSON:true};"  /* whitelisted */
                "console=new Proxy(console,{"
                    "get:function(t,k){"
                        "var v=t[k];"
                        "return typeof v==='function'||W[k]?v:D;"
                    "}"
                "});"
            "})();"
        );
    }
}

/* create a thread to watch a pid.
 * Exit when pid process terminates
 * Used in rampart-sql and rampart-python
 */
typedef struct {
    pid_t       pid;
    const char *msg;
} rp_watcher_t;

static void *do_watcher(void *arg)
{
    rp_watcher_t *w = (rp_watcher_t *)arg;
    pid_t pid = w->pid;
    const char *msg = w->msg;

    free(arg);

    while(1)
    {
        if(kill(pid,0))
        {
            fprintf(stderr, "%s: parent process died - exiting\n", msg);
            exit(0);
        }
        sleep(1);
    }
}

int rp_watch_pid(pid_t pid, const char * msg)
{
    rp_watcher_t *w=NULL;
    pthread_t thread;
    pthread_attr_t attr;

    REMALLOC(w, sizeof(rp_watcher_t));
    w->pid=pid;
    w->msg=msg;

    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);

    if( pthread_create(&thread, &attr, do_watcher, (void *)w) )
        return 0;

    return 1;
}
