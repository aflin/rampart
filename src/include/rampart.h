/* Copyright (C) 2026 Aaron Flin - All Rights Reserved
 * You may use, distribute or alter this code under the
 * terms of the MIT license
 * see https://opensource.org/licenses/MIT
 */

#if !defined(RP_H_INCLUDED)
#define RP_H_INCLUDED

/* RP_WINDOWS: the native Windows build.  Tested instead of _WIN32 because
   code built with texis's view of the platform (rampart-sql.c, through
   cmake/windows/texis/rp_texis_posix.h) has _WIN32 hidden. */
#if (defined(_WIN32) || defined(RP_TEXIS_POSIX_WIN)) && !defined(__CYGWIN__)
#define RP_WINDOWS 1
#endif
#include <limits.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <unistd.h>
#include <pthread.h>
#include <string.h>
#include "duktape.h"
#include "sys/queue.h"
#include "rp_string.h"

#if defined(__cplusplus)
extern "C"
{
#endif

// How errors are reported when thrown
extern int rp_print_simplified_errors;
// How many source lines to print with error message
extern int rp_print_error_lines;

/* *******************************************************
   macros to help with require_* and throwing errors with
   a stack trace.
   ******************************************************* */

#define RP_THROW(ctx,...) do {\
    duk_push_error_object(ctx, DUK_ERR_ERROR, __VA_ARGS__);\
    (void) duk_throw(ctx);\
} while(0)

#define RP_SYNTAX_THROW(ctx,...) do {\
    duk_push_error_object(ctx, DUK_ERR_SYNTAX_ERROR, __VA_ARGS__);\
    (void) duk_throw(ctx);\
} while(0)

#define RP_TYPE_THROW(ctx,...) do {\
    duk_push_error_object(ctx, DUK_ERR_TYPE_ERROR, __VA_ARGS__);\
    (void) duk_throw(ctx);\
} while(0)

#define RP_RANGE_THROW(ctx,...) do {\
    duk_push_error_object(ctx, DUK_ERR_RANGE_ERROR, __VA_ARGS__);\
    (void) duk_throw(ctx);\
} while(0)

/* A JS string becoming bytes for anything outside duktape (file, socket,
   pipe, hash, database, another library) must be UTF-8.  Duktape holds a
   character above U+FFFF that was made in JS (escape, JSON.parse,
   String.fromCharCode) as two 3-byte surrogates (CESU-8: ED A0-AF xx
   ED B0-BF xx), while the same character read from outside is 4-byte
   UTF-8.

   duk_rp_utf8_lstring() returns the string at idx as UTF-8.  When it holds
   such a pair the value at idx is REPLACED by the converted string and the
   new pointer and length are returned; otherwise the original pointer.
   NULL (len 0) when idx is not a string.  Only complete pairs change; lone
   surrogates and every other byte pass through.

   Lifetime: the converted string is also held (duk_rp_hold) until the
   native function that is running returns, so the usual
       duk_get_prop_string(); p = ...(ctx, -1); duk_pop(ctx);
   stays valid.  Called with no native function running (C code on an empty
   call stack, e.g. after duk_pcall returned), it is held until the next call
   made from that level.  Like any duktape string pointer, copy it if it has
   to outlive that.

   Both live in the executable (src/duktape/core/duktape.c). */
const char *duk_rp_utf8_lstring(duk_context *ctx, duk_idx_t idx, duk_size_t *lenp);
/* keep the value at idx alive until the running native function returns */
void duk_rp_hold(duk_context *ctx, duk_idx_t idx);
#define duk_rp_utf8_string(ctx, idx) duk_rp_utf8_lstring((ctx), (idx), NULL)

/* the duk_require_ / duk_to_ / duk_safe_to_ forms: same checks or coercion
   as the duktape call, then UTF-8 as above */
#define duk_rp_require_utf8_lstring(ctx, idx, lenp) ({\
    duk_idx_t __rp_ui=(idx);\
    (void)duk_require_string((ctx), __rp_ui);\
    duk_rp_utf8_lstring((ctx), __rp_ui, (lenp));\
})
#define duk_rp_require_utf8_string(ctx, idx) duk_rp_require_utf8_lstring((ctx), (idx), NULL)
#define duk_rp_to_utf8_lstring(ctx, idx, lenp) ({\
    duk_idx_t __rp_ui=(idx);\
    (void)duk_to_string((ctx), __rp_ui);\
    duk_rp_utf8_lstring((ctx), __rp_ui, (lenp));\
})
#define duk_rp_to_utf8_string(ctx, idx) duk_rp_to_utf8_lstring((ctx), (idx), NULL)
#define duk_rp_safe_to_utf8_lstring(ctx, idx, lenp) ({\
    duk_idx_t __rp_ui=(idx);\
    (void)duk_safe_to_string((ctx), __rp_ui);\
    duk_rp_utf8_lstring((ctx), __rp_ui, (lenp));\
})
#define duk_rp_safe_to_utf8_string(ctx, idx) duk_rp_safe_to_utf8_lstring((ctx), (idx), NULL)
/* JSON text of the value at idx (replaced, like duk_json_encode), as UTF-8 */
#define duk_rp_json_encode_utf8(ctx, idx) ({\
    duk_idx_t __rp_ui=(idx);\
    (void)duk_json_encode((ctx), __rp_ui);\
    duk_rp_utf8_lstring((ctx), __rp_ui, NULL);\
})

/* REQUIRE_STRING leaves the string as duktape holds it (use it for names
   that stay inside JS: property keys, option words).  REQUIRE_UTF8 and
   every length-taking macro below hand out UTF-8, see above. */
#define REQUIRE_UTF8(ctx,idx,...) ({\
    duk_idx_t __rp_i=(idx);\
    if(!duk_is_string((ctx),__rp_i)) {\
        RP_THROW((ctx), __VA_ARGS__ );\
    }\
    const char *r=duk_rp_utf8_lstring((ctx),__rp_i,NULL);\
    r;\
})

#define REQUIRE_STRING(ctx,idx,...) ({\
    duk_idx_t __rp_i=(idx);\
    if(!duk_is_string((ctx),__rp_i)) {\
        RP_THROW((ctx), __VA_ARGS__ );\
    }\
    const char *r=duk_get_string((ctx),__rp_i);\
    r;\
})

#define REQUIRE_LSTRING(ctx,idx,len,...) ({\
    duk_idx_t __rp_i=(idx);\
    if(!duk_is_string((ctx),__rp_i)) {\
        RP_THROW((ctx), __VA_ARGS__ );\
    }\
    const char *r=duk_rp_utf8_lstring((ctx),__rp_i,(len));\
    r;\
})

#define REQUIRE_INT(ctx,idx,...) ({\
    duk_idx_t __rp_i=(idx);\
    if(!duk_is_number((ctx),__rp_i)) {\
        RP_THROW((ctx), __VA_ARGS__ );\
    }\
    int r=duk_get_int((ctx),__rp_i);\
    r;\
})

#define REQUIRE_UINT(ctx,idx,...) ({\
    duk_idx_t __rp_i=(idx);\
    if(!duk_is_number((ctx),__rp_i)) {\
        RP_THROW((ctx), __VA_ARGS__ );\
    }\
    double rd=duk_get_number((ctx),__rp_i);\
    if(rd<0.0) RP_THROW((ctx), __VA_ARGS__ );\
    unsigned int r = (unsigned int)rd;\
    r;\
})

#define REQUIRE_POSINT(ctx,idx,...) ({\
    duk_idx_t __rp_i=(idx);\
    if(!duk_is_number((ctx),__rp_i)) {\
        RP_THROW((ctx), __VA_ARGS__ );\
    }\
    int r=duk_get_int((ctx),__rp_i);\
    if(r<0) RP_THROW((ctx), __VA_ARGS__ );\
    r;\
})

#define REQUIRE_INT64(ctx,idx,...) ({\
    duk_idx_t __rp_i=(idx);\
    if(!duk_is_number((ctx),__rp_i)) {\
        RP_THROW((ctx), __VA_ARGS__ );\
    }\
    int64_t r=(int64_t) duk_get_number((ctx),__rp_i);\
    r;\
})

#define REQUIRE_UINT64(ctx,idx,...) ({\
    duk_idx_t __rp_i=(idx);\
    if(!duk_is_number((ctx),__rp_i)) {\
        RP_THROW((ctx), __VA_ARGS__ );\
    }\
    double rd=duk_get_number((ctx),__rp_i);\
    if(rd<0.0) RP_THROW((ctx), __VA_ARGS__ );\
    uint64_t r = (uint64_t)rd;\
    r;\
})

#define REQUIRE_BOOL(ctx,idx,...) ({\
    duk_idx_t __rp_i=(idx);\
    if(!duk_is_boolean((ctx),__rp_i)) {\
        RP_THROW((ctx), __VA_ARGS__ );\
    }\
    int r=duk_get_boolean((ctx),__rp_i);\
    r;\
})

#define REQUIRE_NUMBER(ctx,idx,...) ({\
    duk_idx_t __rp_i=(idx);\
    if(!duk_is_number((ctx),__rp_i)) {\
        RP_THROW((ctx), __VA_ARGS__ );\
    }\
    double r=duk_get_number((ctx),__rp_i);\
    r;\
})

#define REQUIRE_FUNCTION(ctx,idx,...) ({\
    duk_idx_t __rp_i=(idx);\
    if(!duk_is_function((ctx),__rp_i)) {\
        RP_THROW((ctx), __VA_ARGS__ );\
    }\
})

#define REQUIRE_OBJECT(ctx,idx,...) ({\
    duk_idx_t __rp_i=(idx);\
    if(!duk_is_object((ctx),__rp_i)) {\
        RP_THROW((ctx), __VA_ARGS__ );\
    }\
})

#define REQUIRE_PLAIN_OBJECT(ctx,idx,...) ({\
    duk_idx_t __rp_i=(idx);\
    if(!duk_is_object((ctx),__rp_i) || duk_is_array((ctx),__rp_i) || duk_is_function((ctx),__rp_i) ) {\
        RP_THROW((ctx), __VA_ARGS__ );\
    }\
})

#define REQUIRE_ARRAY(ctx,idx,...) ({\
    duk_idx_t __rp_i=(idx);\
    if(!duk_is_array((ctx),__rp_i)) {\
        RP_THROW((ctx), __VA_ARGS__ );\
    }\
})

#define REQUIRE_BUFFER_DATA(ctx,idx,sz,...) ({\
    duk_idx_t __rp_i=(idx);\
    if(!duk_is_buffer_data((ctx),__rp_i)) {\
        RP_THROW((ctx), __VA_ARGS__ );\
    }\
    void *r=duk_get_buffer_data((ctx),__rp_i,(sz));\
    r;\
})

#define REQUIRE_STR_TO_BUF(ctx, idx, sz, ...) ({\
    void *r=NULL;\
    duk_idx_t __rp_i=(idx);\
    if( duk_is_string( (ctx), __rp_i ) )\
    {\
        (void)duk_rp_utf8_lstring( (ctx), __rp_i, NULL );\
        r=duk_to_buffer( (ctx), __rp_i, (sz) );\
    }\
    else if ( duk_is_buffer_data( (ctx), __rp_i ) )\
        r=duk_get_buffer_data( (ctx), __rp_i, (sz) );\
    else\
        RP_THROW( (ctx), __VA_ARGS__);\
    r;\
})

#define REQUIRE_STR_OR_BUF(ctx, idx, sz, ...) ({\
    const char *r=NULL;\
    duk_idx_t __rp_i=(idx);\
    if( duk_is_string( (ctx), __rp_i ) )\
        r=duk_rp_utf8_lstring( (ctx), __rp_i, (sz) );\
    else if ( duk_is_buffer_data( (ctx), __rp_i ) )\
        r=(const char *)duk_get_buffer_data( (ctx), __rp_i, (sz) );\
    else\
        RP_THROW( (ctx), __VA_ARGS__);\
    r;\
})

// macro to empty stack
#define RP_EMPTY_STACK(rpctx) duk_set_top((rpctx),0)


/* ***************debugging macros ***************** */
#define printstack(ctx)                           \
    do                                            \
    {                                             \
        duk_push_context_dump((ctx));             \
        printf("%s\n", duk_to_string((ctx), -1)); \
        duk_pop((ctx));                           \
    } while (0)

#define prettyprintstack(ctx)                       \
    do                                              \
    {                                               \
        duk_push_context_dump((ctx));               \
        duk_get_global_string((ctx), "Duktape");    \
        duk_push_string((ctx), "dec");              \
        duk_push_string((ctx), "jx");               \
        duk_pull((ctx), -4);                        \
        const char *res=duk_to_string(((ctx)), -1); \
        char *ob=strstr(res,"stack=")+6;            \
        printf("%.*s\n", (int)(ob-res), res);       \
        duk_push_string((ctx), ob);                 \
        duk_remove((ctx),-2);                       \
        duk_call_prop((ctx), -4, 2);                \
        duk_remove((ctx),-2);                       \
        duk_get_global_string((ctx), "JSON");       \
        duk_push_string((ctx), "stringify");        \
        duk_pull((ctx), -3);                        \
        duk_push_null((ctx));                       \
        duk_push_int((ctx), 4);                     \
        duk_call_prop((ctx), -5, 3);                \
        printf("%s\n", duk_to_string((ctx), -1));   \
        duk_pop_2((ctx));                           \
    } while (0)

//when stack contains cyclic objects
#define safeprintstack(ctx)                           \
    do {                                              \
        duk_idx_t i=0, top=duk_get_top(ctx);          \
        char *s;                                      \
        printf("ctx: top=%d, stack(%p)={\n", (int)top, ctx);   \
        while (i<top) {                               \
            if(i) printf(",\n");                      \
            s=str_rp_to_json_safe(ctx, i, NULL,1);    \
            printf("   %d: %s", (int)i, s);           \
            free(s);                                  \
            i++;                                      \
        }                                             \
        printf("\n}\n");                              \
    } while (0)

//when stack contains cyclic objects
#define safeprettyprintstack(ctx)                           \
    do {                                              \
        duk_idx_t i=0, top=duk_get_top(ctx);          \
        char *s;                                      \
        printf("ctx: top=%d, stack(%p)={\n", (int)top, ctx);   \
        while (i<top) {                               \
            if(i) printf(",\n");                      \
            s=str_rp_to_json_safe(ctx, i, NULL,1);    \
            duk_get_global_string((ctx), "JSON");     \
            duk_push_string(ctx, "parse");            \
            duk_push_string(ctx, s);                  \
            duk_call_prop(ctx, -3, 1);                \
            duk_push_string((ctx), "stringify");      \
            duk_pull(ctx, -2);                        \
            duk_push_null((ctx));                     \
            duk_push_int((ctx), 4);                   \
            duk_call_prop((ctx), -5, 3);              \
            free(s);                                  \
            s=(char*)duk_to_string(ctx, -1);          \
            if(strchr(s,'{'))                         \
                printf("   %d:\n%s", (int)i, s);       \
            else                                      \
                printf("   %d: %s", (int)i, s);      \
            duk_pop_2(ctx);                           \
            i++;                                      \
        }                                             \
        printf("\n}\n");                              \
    } while (0)

#define printenum(ctx, idx)                                                                                          \
    do                                                                                                               \
    {                                                                                                                \
        const char *s;                                                                                               \
        duk_enum((ctx), (idx), DUK_ENUM_NO_PROXY_BEHAVIOR | DUK_ENUM_INCLUDE_NONENUMERABLE |                         \
                               DUK_ENUM_INCLUDE_HIDDEN | DUK_ENUM_INCLUDE_SYMBOLS);                                  \
        while (duk_next((ctx), -1, 1))                                                                               \
        {                                                                                                            \
            s = duk_get_string((ctx), -2);                                                                           \
            if(*s=='\xff') printf("DUK_HIDDEN_SYMBOL(%s) -> %s\n", s+1, duk_safe_to_string((ctx), -1));              \
            else printf("%s -> %s\n", s, duk_safe_to_string((ctx), -1));                                             \
            duk_pop_2((ctx));                                                                                        \
        }                                                                                                            \
        duk_pop((ctx));                                                                                              \
    } while (0)

#define printat(ctx, idx)                                                 \
    do                                                                    \
    {                                                                     \
        char *s=str_rp_to_json_safe(ctx, idx, NULL, 1);                   \
        printf("at %d: %s\n", (int)(idx), s);                             \
        free(s);                                                          \
    } while (0)

#define printfuncs(ctx)                                                                  \
    do                                                                                   \
    {                                                                                    \
        duk_idx_t i = 0;                                                                 \
        while (duk_get_top(ctx) > i)                                                     \
        {                                                                                \
            if (duk_is_function(ctx, i))                                                 \
            {                                                                            \
                duk_get_prop_string(ctx, i, "fname");                                    \
                if (!duk_is_undefined(ctx, -1))                                          \
                {                                                                        \
                    printf("func->fname at %d: %s()\n", (int)i, duk_to_string(ctx, -1)); \
                    duk_pop(ctx);                                                        \
                }                                                                        \
                else                                                                     \
                {                                                                        \
                    duk_pop(ctx);                                                        \
                    duk_get_prop_string(ctx, i, "name");                                 \
                    printf("func->name at %d: %s()\n", (int)i, duk_to_string(ctx, -1));  \
                    duk_pop(ctx);                                                        \
                }                                                                        \
            }                                                                            \
            i++;                                                                         \
        }                                                                                \
    } while (0)

/*********** globals for convenience *******/
extern char **rampart_argv;                  // same as argv
extern int   rampart_argc;                   // same as argc
extern char argv0[PATH_MAX];                 // in rampart-server argv[0] is changed.  Original is saved here.
extern char rampart_exec[PATH_MAX];          // the full path to the executable
extern char rampart_dir[PATH_MAX];           // the base directory
extern char rampart_bin[PATH_MAX];           // the base directory - with /bin if executable is in bin
extern char modules_dir[PATH_MAX];           // where modules live
extern int  rp_has_zip_payload;              // 1 if SFX-style zip is appended to rampart_exec
extern off_t rp_zip_eocd_off;                // absolute offset of EOCD within rampart_exec
extern duk_context *main_ctx;                // the context if/when single threaded

/* fd 0 (stdin) ownership.  Set when linenoise puts the terminal into
   raw mode for a prompt and cleared when it returns to cooked mode.
   Cleared on the way out.  nodeshim's process.stdin event-driven
   data pump consults this before installing its libevent EV_READ
   reader, and throws if a REPL session currently owns the fd —
   they're mutually exclusive (vanilla rampart linenoise vs.
   node-style stdin events).  Symmetric: nodeshim sets it to
   RP_STDIN_NODESHIM when its pump is active, and the REPL entry
   points throw if they find that. */
#define RP_STDIN_NONE      0
#define RP_STDIN_REPL      1
#define RP_STDIN_NODESHIM  2
extern int rp_stdin_owner;
extern struct event_base **thread_base;      // each thread (or pair or ctxs) gets an event loop
extern int totnthreads;                      // when threading in server - number of ctx contexts
extern struct evdns_base **thread_dnsbase;   // list of dns resolvers in event loops
extern int nthread_dnsbase;                  // number of above
#ifndef RP_WINDOWS                           /* a macro in <stdlib.h> there */
extern char **environ;
#endif
extern char *RP_script_path;
extern char *RP_script;

/*************  Rampart threads ************/

#ifdef __APPLE__

typedef uint64_t rp_tid;
#define rp_gettid() ({\
    uint64_t  tid;\
    if(pthread_threadid_np(NULL, &tid))\
        tid=0;\
    (rp_tid)tid;\
})

#else

//linux
typedef pid_t rp_tid;
#define rp_gettid() (rp_tid) syscall(SYS_gettid)

#endif

/******************** THREAD AND LOCK RELATED *********************/
typedef void (*rpthr_fin_cb)(void *fin_cb_arg);
/* evdns_base_new(), with "localhost" known.  On Windows libevent loads the
   system hosts file, where the localhost lines are commented out (Windows
   resolves the name itself), so an asynchronous lookup of "localhost" went
   to the DNS server and usually found nothing.  Loading a NULL hosts file
   adds libevent's built-in entries for it. */
#ifdef _WIN32
#define rp_evdns_base_new(b, f) ({ struct evdns_base *rp_db_ = evdns_base_new((b), (f)); \
                                   if (rp_db_) (void)evdns_base_load_hosts(rp_db_, NULL); rp_db_; })
#else
#define rp_evdns_base_new(b, f) evdns_base_new((b), (f))
#endif

#define RPTHR struct rampart_thread_s

/* Forward decl so RPTHR can carry a list of pending doevent args.
 * Full definition lives in rampart-event.c. */
struct jsev_args;

RPTHR {
    duk_context       *ctx;         // js context paired with this thread.  One of the two below.
    duk_context       *wsctx;       // only for server threads and websocket requests
    duk_context       *htctx;       // only for server threads and NON-websocket requests
    struct event_base *base;        // libevent base for event loop
    struct evdns_base *dnsbase;     // libevent base for event loop
    void             **fin_cb_arg;  // user data array for finalizer callback
    rpthr_fin_cb      *fin_cb;      // finalizer callbacks
    pthread_t          self;        // unneeded now.
    RPTHR             *parent;      // Parent, if not main.  Otherwise NULL
    RPTHR            **children;    // child threads.  monitor and don't exit if still active
    pthread_mutex_t    flaglock;    // lock for flags
    uint16_t           flags;       // some flags
    uint16_t           index;       // index pos in **rpthread; remove if not used
    uint16_t           ncb;         // how many of above fin_cb
    uint16_t           nchildren;   // number of child threads.
    int                reader;      // reader for thread.waitfor()
    int                writer;      // writer for thread.waitfor()
    void              *evthr;       // evthr_t* for server threads (used by proxy re-dispatch)
    struct jsev_args  *pending_jsev_head; // LIFO of pending rampart.event doevent args
};

/* Sweep any pending rampart.event doevents queued to `thr` and
 * account for them as if they had run (decrement refcount, cleanup on
 * last decrement), without invoking their callbacks.  Call from the
 * thread-being-closed's own close path, BEFORE its ctx is destroyed
 * and its event_base is freed.  Defined in rampart-event.c. */
void rp_jsev_sweep_thread(RPTHR *thr);

#define RPTHR_FLAG_IN_USE     0x01  // if struct is in use and ctxs are set up
#define RPTHR_FLAG_THR_SAFE   0x02  // if we can execute texis or python without forking
#define RPTHR_FLAG_SERVER     0x04  // if called from server (and we need wsctx initialized)
#define RPTHR_FLAG_BASE       0x08  // event base has been created 
#define RPTHR_FLAG_FINAL      0x10  // finalizer called
#define RPTHR_FLAG_FORKED     0x20  // for python - flag that we've already forked
#define RPTHR_FLAG_ACTIVE     0x40  // flag that this thread is running JS in a duk_pcall()
#define RPTHR_FLAG_WAITING    0x80  // flag that we are waiting in thread.waitfor()
#define RPTHR_FLAG_KEEP_OPEN  0x100 //  do not autoclose when thread event base is empty
#define RPTHR_FLAG_TERMINATING 0x200 // thr.terminate() requested forcible shutdown
#define RPTHR_FLAG_UNREF      0x800 // rampart.event listeners alone do not keep this thread (and the process) open
#define RPTHR_FLAG_BARE       0x400 // minimal-globals thread: skip rpthr_copy_global + skip non-essential rampart surface (for vm sandbox)


#define RP_USE_LOCKLOCKS

#define RPTHR_LOCK struct rampart_thread_lock_s
RPTHR_LOCK {
    pthread_mutex_t *lock;
#ifdef RP_USE_LOCKLOCKS
    pthread_mutex_t  locklock;
#endif
    RPTHR_LOCK      *next;
    pthread_mutex_t  flaglock;    // lock for flags
    uint16_t         thread_idx;
    uint16_t         flags;
};

#define RPTHR_LOCK_FLAG_LOCKED    0x01  // if the lock is currently held
#define RPTHR_LOCK_FLAG_JSLOCK    0x02  // if this is a javascript based user lock
#define RPTHR_LOCK_FLAG_TEMP      0x04  // if this is a temporary lock set before forking
#define RPTHR_LOCK_FLAG_JSFIN     0x08  // if this is a lock that will be unlocked in a js finalizer
                                        // as a result, when there is a fork by rampart-server, it 
                                        // will never be, or need to be unlocked.
#define RPTHR_LOCK_FLAG_FREELOCK  0x10  // pthread mutex was alloced. Needs to be freed
#define RPTHR_LOCK_FLAG_REINIT    0x20  // a lock from another thread that could not be unlocked before forking


int           rp_lock(RPTHR_LOCK *thrlock);	    //obtain the lock
int           rp_unlock(RPTHR_LOCK *thrlock);       //release the lock
RPTHR_LOCK   *rp_init_lock(pthread_mutex_t *lock);  //may be null and it will be alloced
int           rp_remove_lock(RPTHR_LOCK *thrlock);  //remove lock from list and dealloc
void          rp_claim_all_locks(); 		    //do before forking
void          rp_unlock_all_locks(int isparent);    //do after forking in parent and child
void          rp_thread_preinit();

/* for locks and threads flags */
extern pthread_mutex_t testset_lock;
#define FLAGLOCK(_thr)   RP_PTLOCK(&_thr->flaglock)
#define FLAGUNLOCK(_thr) RP_PTUNLOCK(&_thr->flaglock)
#define RPTHR_SET(thread, flag)   do{ FLAGLOCK(thread); ( (thread)->flags |=  (flag) ); FLAGUNLOCK(thread);}while(0)
#define RPTHR_CLEAR(thread, flag) do{ FLAGLOCK(thread); ( (thread)->flags &= ~(flag) ); FLAGUNLOCK(thread);}while(0)
#define RPTHR_TEST(thread, flag)  ({uint16_t _ret; FLAGLOCK(thread); _ret=(thread)->flags & (flag); FLAGUNLOCK(thread);_ret;})
#define RPTHR_TESTSET(thr, flag) ({\
    FLAGLOCK(thr);\
    int ret = (thr)->flags & (flag);\
    (thr)->flags |=  (flag);\
    FLAGUNLOCK(thr);\
    ret;\
})

/* mutex locking in general */
#define RP_PTLOCK(lock) do{\
    int e;\
    if ((e=pthread_mutex_lock((lock))) != 0)\
        {fprintf(stderr,"could not obtain lock in %s at %d %d -%s\n",__FILE__,__LINE__,e,strerror(e));exit(1);}\
} while(0)

#define RP_PTUNLOCK(lock) do{\
    if (pthread_mutex_unlock((lock)) != 0)\
        {fprintf(stderr,"could not release lock in %s at %d\n",__FILE__,__LINE__);exit(1);}\
} while(0)

#define RP_PTINIT(lock) do{\
    if (pthread_mutex_init((lock),NULL) != 0)\
        {fprintf(stderr,"could not create lock in %s at %d\n",__FILE__,__LINE__);exit(1);}\
} while(0)

#define RP_PTINIT_COND(cond) do{\
    if (pthread_cond_init((cond),NULL) != 0)\
        {fprintf(stderr,"could not create pthread_cond in %s at %d\n",__FILE__,__LINE__);exit(1);}\
} while(0)


/* mutex locking with tracking for some internal locks and all new rampart.thread.lock()s */
#define RP_MLOCK(lock) do{\
    /*printf("(%d:%d) locking %s %p at %s:%d\n", (int)getpid(), (int)get_thread_num(), #lock, lock, __FILE__, __LINE__);*/\
    if (rp_lock((lock)) != 0)\
        {fprintf(stderr,"could not obtain lock in %s at %d\n",__FILE__,__LINE__);exit(1);}\
} while(0)

#define RP_MTRYLOCK(lock) ({\
    int ret=1;\
    /*printf("(%d:%d) trying lock %s %p at %s:%d\n", (int)getpid(), (int)get_thread_num(), #lock, lock, __FILE__, __LINE__);*/\
    ret = rp_trylock((lock));\
    ret;\
})

#define RP_MUNLOCK(lock) do{\
    /*printf("(%d:%d) unlocking %s %p at %s:%d\n", (int)getpid(), (int)get_thread_num(), #lock, lock, __FILE__, __LINE__);*/\
    int r;\
    if ((r=rp_unlock((lock))) != 0)\
        {fprintf(stderr,"could not release lock in %s at %d - ret=%d\n",__FILE__,__LINE__,r);exit(1);}\
} while(0)

#define RP_MINIT(lock) ({\
    RPTHR_LOCK *ret=NULL;\
    /*printf("(%d:%d) creating %s %p at %s:%d\n", (int)getpid(), (int)get_thread_num(), #lock, lock, __FILE__, __LINE__);*/\
    if ( (ret=rp_init_lock((lock))) == NULL )\
        {fprintf(stderr,"could not create lock in %s at %d\n",__FILE__,__LINE__);exit(1);}\
    ret;\
})

/* mutex for locking main_ctx when in a thread with other duk stacks open */
// mainly for the server, which abandons the main thread (but keeps it around for its global vars)
extern pthread_mutex_t ctxlock;
extern RPTHR_LOCK *rp_ctxlock;
#define CTXLOCK RP_MLOCK(rp_ctxlock)
#define CTXUNLOCK RP_MUNLOCK(rp_ctxlock)

extern RPTHR **rpthread;                     //every thread in a global array
extern uint16_t nrpthreads;                  //number of threads malloced in **rpthread
extern RPTHR *mainthr;                       //the thread of the main process

// create new thread struct in **rpthread, add base and ctx
// if ctx is NULL, a new context is created
RPTHR *rp_new_thread(uint16_t flags, duk_context *ctx);         // create new thread struct in **rpthread, add base and ctx
struct evdns_base *rp_make_dns_base(
  duk_context *ctx, struct event_base *base);// create dns base for new server
void rp_dns_base_add_system_nameservers(struct evdns_base *dnsbase); // resolv.conf or the Windows equivalent
#ifdef __CYGWIN__
int rp_cygwin_add_dns_servers(struct evdns_base *dnsbase);
/* Convert a Cygwin POSIX path to /c/... form.  On full MSYS2, returns
   the input path unchanged.  On relocated Cygwin, converts root-relative
   paths like /rampart-install to /c/Users/.../rampart-install.
   buf must be at least PATH_MAX bytes.  Returns buf on success, NULL on failure. */
char *rp_cygwin_to_posixpath(const char *posixpath, char *buf, size_t bufsz);
/* Callback to trigger Python's cyclic garbage collector.
   Set by rampart-python.c when Python is initialized.
   Called by rampart-thread.c before spawning worker threads
   to close any Python-held file handles (e.g. sqlite3 connections). */
extern void (*rp_python_gc_callback)(void);
#endif

/* copy vars between stacks functions */
int  rpthr_copy_obj    (duk_context *ctx, duk_context *tctx, int objid, int skiprefcnt);
// objects are marked to avoid recursion while copying.  They need to be cleaned of marks.
void rpthr_clean_obj   (duk_context *ctx, duk_context *tctx);
// copy all global vars from one ctx to another tctx
void rpthr_copy_global (duk_context *ctx, duk_context *tctx);
duk_ret_t duk_rp_bytefunc(duk_context *ctx);


/* **************************************************
   like duk_put_prop_string but makes it read only
   ************************************************** */
void duk_rp_put_prop_string_ro(duk_context *ctx, duk_idx_t idx, const char *s);


/* getting, setting thread local thread number */
void set_thread_num(int thrno);  //don't use this outside of rampart-thread.c
int get_thread_num();

// return current thread via above
// convenient for getting the current duktape stack regardless of where you are:
// i.e. duk_context *ctx = get_current_thread()->ctx;
RPTHR *get_current_thread();

// get number of threads that are active
// if alist is not NULL, fill it with an array of ints (active thread numbers)
int get_thread_count(int **alist);

/* cleanup after fork for rampart-server */
void rp_post_fork_clean_threads();

/* closing children at end of main loop when finalizer is not called 
   returns 1 if finalizers were actually set
*/
int rp_thread_close_children();

// set a callback to be run when thread is closed
// may be called more than once.  Executed fifo
// data must be malloced
// see typedef void (*rpthr_fin_cb)(void *fin_cb_arg); above
void set_thread_fin_cb(RPTHR *thr, rpthr_fin_cb cb, void *data);

// a lock for manipulating RPTHR **rpthread and others
extern pthread_mutex_t thr_lock;
extern RPTHR_LOCK *rp_thr_lock;
#define THRLOCK do{RP_MLOCK(rp_thr_lock);/* printf("lock at %s:%d\n",__FILE__,__LINE__);*/}while(0)
#define THRUNLOCK RP_MUNLOCK(rp_thr_lock)

/************* END THREAD AND LOCK RELATED ************************/

// main macro for malloc uses realloc.  Set var to null to initiate
#define REMALLOC(s, t) do{                                        \
    (s) = realloc((s), (t));                                      \
    if ((char *)(s) == (char *)NULL)                              \
    {                                                             \
        fprintf(stderr, "error: realloc(var, %d) in %s at %d\n",  \
            (int)(t), __FILE__, __LINE__);                        \
        abort();                                                  \
    }                                                             \
} while(0)

#define CALLOC(s, t) do{                                          \
    (s) = calloc(1, (t));                                         \
    if ((char *)(s) == (char *)NULL)                              \
    {                                                             \
        fprintf(stderr, "error: calloc(var, %d) in %s at %d\n",   \
            (int)(t), __FILE__, __LINE__);                        \
        abort();                                                  \
    }                                                             \
} while(0)

#ifdef PUTMSG_STDERR
    pthread_mutex_t printlock;
#endif

extern void rp_register_functions(duk_context *ctx);

/*
#define SET_THREAD_UNSAFE(ctx)                                       \
do                                                               \
{                                                                \
    duk_push_false(ctx);                                         \
    duk_put_global_string(ctx, DUK_HIDDEN_SYMBOL("threadsafe")); \
} while (0)
*/

//currently unused, probably can be removed
#define SET_THREAD_UNSAFE(ctx) /* nada */

// used for no timeout in server
#define RP_TIME_T_FOREVER -1

// When in threads and copying vars between, i.e. rampart.thread.put()
// a devoted "clipboard" duktape stack is used

/* copy from/to the clipboard stack */
duk_ret_t get_from_clipboard(duk_context *ctx, char *key);
duk_ret_t del_from_clipboard(duk_context *ctx, char *key);
void put_to_clipboard(duk_context *ctx, duk_idx_t val_idx, char *key);

/* generic copy from ctx at idx to tctx (top of stack) */
void rpthr_copy(duk_context *ctx, duk_context *tctx, duk_idx_t idx);

/* func from rampart-utils.c */
extern void duk_misc_init(duk_context *ctx);
extern char *rp_ca_bundle;

/* query string processing */
#define ARRAYREPEAT 0
#define ARRAYBRACKETREPEAT 1
#define ARRAYCOMMA 2
#define ARRAYJSON 3
char *duk_rp_object2querystring(duk_context *ctx, duk_idx_t qsidx, int atype);
void  duk_rp_querystring2object(duk_context *ctx, char *q);
duk_ret_t duk_rp_object2q(duk_context *ctx);

/* random utility functions. TODO: add descriptions */
char *strcatdup(char *s, char *adds);
char *strjoin(char *s, char *adds, char c);
char *duk_rp_url_encode(char *str, int len);
char *duk_rp_url_decode(char *str, int *len);
void duk_rp_toHex(duk_context *ctx, duk_idx_t idx, int ucase);
int duk_rp_get_int_default(duk_context *ctx, duk_idx_t i, int def);
/* byte offset of the first sequence duktape's string walker would
   reject (bare continuation lead, 0xff lead, truncated tail), -1 if
   safe */
ssize_t duk_rp_utf8_invalid_at(const char *s, duk_size_t len);
/* duk_push_lstring, but bytes that would make JS string ops throw are
   replaced with U+FFFD; no copy when the input is already safe.  For
   text crossing a boundary rampart does not control (SQL fields, file
   reads, network bodies). */
const char *duk_rp_push_lstring_safe(duk_context *ctx, const char *s, duk_size_t len);
/* recombine duktape's CESU-8 surrogate pairs (astral chars from JS
   strings) into standard 4-byte UTF-8.  NULL when src has none (use
   src as is), else a malloc'd nul-terminated copy, *outLen set when
   non-NULL.  For JS strings crossing OUT of duktape (SQL parameters,
   HTTP bodies, files, terminals). */
char *duk_rp_cesu8_to_utf8(const char *src, size_t len, size_t *outLen);
/* nul-terminated form of the above; always returns a malloc'd copy */
char *to_utf8(const char *in_str);
duk_ret_t duk_rp_values_from_object(duk_context *ctx, duk_idx_t idx);
duk_ret_t duk_rp_read_file(duk_context *ctx);// rampart.utils.readFile()
// unused, maybe later
// FILE *duk_rp_push_fopen_buffer(duk_context *ctx, size_t chunk);
duk_ret_t duk_rp_push_current_module(duk_context *ctx);
duk_ret_t rp_auto_scandate(duk_context *ctx);

/* getType(): alternate to typeof, with only one answer
  Init cap to distinguish from typeof */
#define RP_TYPE_STRING 0
#define RP_TYPE_ARRAY 1
#define RP_TYPE_NAN 2
#define RP_TYPE_NUMBER 3
#define RP_TYPE_FUNCTION 4
#define RP_TYPE_BOOLEAN 5
#define RP_TYPE_BUFFER 6
#define RP_TYPE_NULL 7
#define RP_TYPE_UNDEFINED 8
#define RP_TYPE_SYMBOL 9
#define RP_TYPE_DATE 10
#define RP_TYPE_OBJECT 11
#define RP_TYPE_FILEHANDLE 12
#define RP_TYPE_VECTOR 13
#define RP_TYPE_UNKNOWN 14
#define RP_NTYPES 15

int rp_gettype(duk_context *ctx, duk_idx_t idx);

//returns a safe json-like string.  prints cyclic references as paths in object.
//needs free
char *str_rp_to_json_safe(duk_context *ctx, duk_idx_t idx, char *r, int dohidden);

// standard error printing after pcall()
// * msg is a message to preppend, or NULL
// * nlines is the number of lines in source file to print
const char* rp_push_error(duk_context *ctx, duk_idx_t eidx, char *msg, int nlines);
// support for above
duk_ret_t rp_get_line(duk_context *ctx, const char *filename, int line_number, int nlines);

/* ******* setTimeout and similar ****** */

/* we might want to do something right before the timeout when using generically */
typedef int (timeout_callback)(void *, int);

/* setTimeout functions */
duk_ret_t duk_rp_insert_timeout(duk_context *ctx, int repeat, const char *fname, timeout_callback *cb, void *arg, 
        duk_idx_t func_idx, duk_idx_t arg_start_idx, double to);
duk_ret_t duk_rp_set_to(duk_context *ctx, int repeat, const char *fname, timeout_callback *cb, void *arg);
void timespec_add_ms(struct timespec *ts, duk_double_t add);
duk_double_t timespec_diff_ms(struct timespec *ts1, struct timespec *ts2);

/* event functions */
duk_ret_t duk_rp_trigger_event(duk_context *ctx);

typedef int (net_callback)(void *);

#define RPPATH struct rp_path_s
RPPATH {
    struct stat stat;
    char path[PATH_MAX];
};
RPPATH rp_find_path_vari(char *file, ...);
#define rp_find_path(file, ...) rp_find_path_vari(file, __VA_ARGS__, NULL)
RPPATH rp_find_path_zip_vari(char *file, ...);
#define rp_find_zip_path(file, ...) rp_find_path_zip_vari(file, __VA_ARGS__, NULL)

/* Render the module search path (in walk order) into buf for diagnostics.
   modpath == the calling module's directory, or NULL at top level. */
char *rp_module_search_path_str(char *buf, size_t sz, const char *modpath);

int rp_mkdir_parent(const char *path, mode_t mode);
RPPATH rp_get_home_path(char *file, char *subdir);

/* Call from a native module's duk_open_module() to keep that module (and
   the libraries it links/dlopens) mapped for the life of the process --
   i.e. skip the dlclose() of its handle during shutdown.  Needed when the
   module or a dependency registers atexit()/.fini callbacks that would
   otherwise be invoked after the mapping is torn down (segfault at exit).
   No-op if called outside module load. */
void rp_module_no_unload(void);

/* A module's own version, once at the top of its main file:
       RP_MODULE_VERSION("0.8.1");
   rampart refuses to load a module whose major.minor is not its own, and
   sets the module's `version` export from it.  Bump it when the module
   changes, to the next release number. */
#define RP_MODULE_VERSION_TAG "@(#)rampart-module "
#if defined(__GNUC__) && !defined(_WIN32)
#define RP_MODULE_VERSION(v) \
    extern const char rp_module_version[]; \
    __attribute__((used, visibility("default"))) \
    const char rp_module_version[] = RP_MODULE_VERSION_TAG v
#else
#define RP_MODULE_VERSION(v) \
    extern const char rp_module_version[]; \
    const char rp_module_version[] = RP_MODULE_VERSION_TAG v
#endif


/* ****************** babelize in cmdline.c **************** */
extern char *main_babel_opt;
extern int duk_rp_globalbabel;
// no options
#define babel_setting_none 0
// remove use strict
#define babel_setting_nostrict 1
// dont exit, return malloced error string or NULL, remove use strict
#define babel_setting_eval 2

const char *duk_rp_babelize(duk_context *ctx, char *fn, char *src, time_t src_mtime, int setting, char *opt);

/* ****************** tickify in cmdline.c **************** */
/* end states for tickify */
#define ST_NONE 0
#define ST_DQ   1
#define ST_SQ   2
#define ST_BT   3
#define ST_TB   4
#define ST_BS   5
#define ST_SR   6  //for string raw

#define ST_PM   20
#define ST_PN   21

char *tickify(char *src, size_t sz, int *err, int *ln);
char *tickify_err(int err);

extern pthread_mutex_t loglock;
extern pthread_mutex_t errlock;
extern FILE *access_fh;
extern FILE *error_fh;

/* ****** functions to be run upon exit or before loop ****** */
typedef void (*rp_vfunc)(void* arg);
void add_exit_func(rp_vfunc func, void *arg);
void duk_rp_exit(duk_context *ctx, int ec);

/* Request a clean process exit from inside the main event loop.
   Sets a pending-exit flag and event_base_loopbreak()s the main base
   so the dispatcher unwinds; the natural wait-for-children drain at the
   top of main() then runs and duk_rp_exit is called once, from outside
   any event_base_loop. */
void rp_request_exit(int ec);

/* Non-zero while the main thread is inside event_base_loop on
   mainthr->base.  process.exit() checks this to decide whether the
   synchronous duk_rp_exit teardown is safe (false) or whether it must
   defer via rp_request_exit (true) to avoid nesting event_base_loop. */
extern volatile int rp_in_main_loop;

/* Terminate every live worker thread (skipping server threads and any
   marked RPTHR_FLAG_KEEP_OPEN).  Each worker's current JS callback
   completes naturally; queued-but-not-fired events get C-side cleanup
   (no JS dispatch) via do_thread_setup's sweep; then rp_close_thread
   destroys the worker heap and decrements mainthr->nchildren.
   Used by duk_rp_exit's shutdown path.                                */
void rp_thread_terminate_children(void);

/* Cancel JS execution in the CURRENT pthread.
   ctx must be the duk_context running on this pthread (used to force
   the bytecode interrupt to fire promptly; pass NULL on disarm).
   timeout_ms < 0 : disarm (no cancellation pending).
   timeout_ms = 0 : cancel immediately (next bytecode interrupt).
   timeout_ms > 0 : cancel after the given delay.
   print_cb is consulted when the deadline fires; its return value
   selects the unwind mode:
     0 => silent unwind via DUK_LJ_TYPE_RETURN (duk_pcall returns success,
          no error is propagated, finally blocks fire).
     1 => throw RangeError("execution timeout") (normal error path).
   The TLS deadline auto-resets per-pthread, so script_runner threads
   that exit after each callback don't need explicit disarm. */
void duk_cancel(duk_context *ctx, int timeout_ms, int (*print_cb)(void));

/* functions to be run before a new thread starts its loop */
void add_b4loop_func(rp_vfunc func, void *arg);
void run_b4loop_funcs();


extern void duk_rp_fatal(void *udata, const char *msg);

/* Check if the transpiler's Promise polyfill is available.
   Returns 1 if _TrN_Sp exists on the global and Promise is a function.
   Does not alter the Duktape stack. */
int rp_have_promise(duk_context *ctx);
#define DUK_SCOPE_LOCAL   0
#define DUK_SCOPE_CLOSURE 1
#define DUK_SCOPE_WITH    2
#define DUK_SCOPE_GLOBAL  3
extern void duk_rp_get_scope_vars(duk_context *ctx, duk_int_t call_stack_level, int type, const char *varname);
extern void duk_rp_localize(duk_context *ctx, duk_int_t call_stack_level, duk_idx_t obj_idx, duk_idx_t filter_arr_idx, duk_bool_t ignore_conflicts);

/*
#define DUK_USE_FATAL_HANDLER(udata,msg) do { \
    const char *fatal_msg = (msg); \
    (void) udata; \
    fprintf(stderr, "*** FATAL ERROR (%d) (%s:%d) ***: %s\n", (int)getpid(),__FILE__, __LINE__,fatal_msg ? fatal_msg : "no message"); \
    fflush(stderr); \
    abort(); \
} while (0)
*/

/* a list of timeouts pending */
#define EVARGS struct ev_args

EVARGS {
    duk_context *ctx;
    struct event *e;
    double key;
    int repeat;
    struct timeval timeout;
    struct timespec start_time;
    timeout_callback *cb;
    void *cbarg;
    SLIST_ENTRY(ev_args) entries;
    /* UAF guard.  rp_el_doevent sets `dispatching` while the timer
       callback chain (C and/or JS) is on the stack.  If clearTimeout
       fires during that window, it sets `clear_pending` and returns
       without freeing — rp_el_doevent performs the deferred cleanup
       when it unwinds, so post-callback code in rp_el_doevent never
       touches a freed EVARGS. */
    int dispatching;
    int clear_pending;
};

extern pthread_mutex_t slistlock;
extern RPTHR_LOCK *rp_slistlock;
#define SLISTLOCK RP_MLOCK(rp_slistlock)
#define SLISTUNLOCK RP_MUNLOCK(rp_slistlock)

SLIST_HEAD(slisthead, ev_args);

#ifndef SLIST_FOREACH_SAFE
#define SLIST_FOREACH_SAFE(var, head, field, tvar)      \
    for ((var) = SLIST_FIRST((head));                   \
      (var) && ((tvar) = SLIST_NEXT((var), field), 1);  \
      (var) = (tvar))
#endif

#if (defined __NetBSD__ || defined __FreeBSD__ || defined __OpenBSD__ || __linux || defined __APPLE__ )
#define USE_SETPROCTITLE
#endif

#if (defined __linux || defined __APPLE__)
#define RP_SPT_NEEDS_INIT
void spt_init(int argc, char *argv[]);
void setproctitle(const char *fmt, ...);
#endif

#ifdef __APPLE__

//clock_gettime for macos < sierra
#ifndef CLOCK_MONOTONIC
#include <mach/mach.h>
#include <mach/clock.h>
#include <mach/mach_time.h>
#define CLOCK_REALTIME CALENDAR_CLOCK
#define CLOCK_MONOTONIC SYSTEM_CLOCK
#define NEEDS_CLOCK_GETTIME
typedef int clockid_t;
int clock_gettime(clockid_t type, struct timespec *rettime);
#endif //CLOCK_MONOTONIC

#endif //__APPLE__

/* An absolute path: on Windows also "C:/x", "C:\x" and "\x" */
#ifdef RP_WINDOWS
#define RP_IS_ABS_PATH(p) ((p)[0] == '/' || (p)[0] == '\\' || ((p)[0] && (p)[1] == ':'))
#else
#define RP_IS_ABS_PATH(p) ((p)[0] == '/')
#endif

/* struct stat on Windows has no st_blksize or st_blocks */
#ifdef RP_WINDOWS
#define RP_ST_BLKSIZE(st) 4096
#define RP_ST_BLOCKS(st)  (((st).st_size + 511) / 512)
#else
#define RP_ST_BLKSIZE(st) ((st).st_blksize)
#define RP_ST_BLOCKS(st)  ((st).st_blocks)
#endif

//#define debug_pipe

#ifdef debug_pipe

#define rp_pipe(x) ({\
    int r=pipe((x));\
    printf("created pipe %d:%d at %s line %d\n",(x)[0], (x)[1], __FILE__,__LINE__);\
    r;\
})
// don't close a pipe twice, it might be recreated elsewhere with same int
#define rp_pipe_close(x,i) ({\
    int p=(x)[(i)];\
    if( p != -111111 ) {\
        close(p);\
        (x)[(i)] = -111111;\
    }\
    else printf("did NOT ");\
    printf("close pipe %d at %s line %d\n", p, __FILE__,__LINE__);\
})

#else //debug_pipe

/* Close once, then mark the slot closed.  A second close of the same int
   would close whatever another thread opened with that number meanwhile
   (exec() closed stdin_pipe[1] twice; under load it closed a server
   thread's start/done pipe, which then crossed with another thread's).  */
#define rp_pipe_close(x,i) ({\
    if((x)[(i)] >= 0) {\
        close((x)[(i)]);\
        (x)[(i)] = -1;\
    }\
})

#define rp_pipe(x) rp_pipe_cloexec((x))

#endif //debug_pipe

/* Create a pipe whose ends are CLOSED ON exec().
 *
 * Without this, every pipe leaks into every process the engine spawns
 * afterwards, from any thread.  The failure that motivated it: exec()
 * ("which cc", from cmodule) was blocked in read() waiting for EOF on
 * its child's pipe, while an unrelated thread launched a long-lived
 * sql_helper that had inherited that pipe's WRITE end -- so EOF never
 * came and exec() hung forever, holding exec_sigchld_lock and stalling
 * every other thread behind it.
 *
 * CLOEXEC does NOT affect fork(): a forked child still inherits these
 * normally, so rampart.utils.fork()/newPipe() are unaffected.  It also
 * does not affect fds moved with dup2() (dup2 clears FD_CLOEXEC), so
 * exec()'s own stdin/stdout/stderr redirection keeps working.
 *
 * Callers that must hand a raw fd NUMBER to an exec'd program (the
 * rampart-sql and rampart-python helpers do: they pass fd ints in the
 * -c script text) must clear FD_CLOEXEC on those fds IN THE CHILD after
 * fork() and before exec() -- see rp_fd_keep_on_exec().  Clearing in
 * the parent would re-open the leak for every other subprocess.
 *
 * Defined in rampart-utils.c (not inline here: rampart.h must not pull
 * in fcntl.h -- rampart-graphicsmagick.c defines its own open()). */
int  rp_pipe_cloexec(int *fds);
void rp_fd_keep_on_exec(int fd);

/* rp_launch(path, argv, keepfds, nkeep): fork, and in the child close every
 * descriptor except 0-2 and the `nkeep' listed in `keepfds', then execv.
 * Evaluates to the child's pid in the parent, or -1 if fork failed.
 *
 * A long-lived child must not inherit what other threads have open: a
 * client connection it holds is never seen as closed by the peer, and a
 * pipe it holds never reaches EOF.  Close-on-exec at each open() cannot
 * cover third-party libraries, so close everything here instead.
 *
 * A macro, not a function in the rampart executable, so a module built
 * with it still loads on an older rampart 0.8.x.  The child uses only
 * async-signal-safe calls (the parent is multi-threaded). */
#ifndef RP_WINDOWS

/* rp_launch_closefrom_(lo): close every descriptor >= lo.  One call where
 * the system has one; a loop over the descriptor limit can be 200,000+
 * close()s (65ms measured on FreeBSD), so it is only the fallback, and
 * then stops at RP_LAUNCH_MAXFD. */
#define RP_LAUNCH_MAXFD 65536
#define rp_launch_closeloop_(lo) do {\
    long rl_max_ = sysconf(_SC_OPEN_MAX);\
    int rl_c_;\
    if (rl_max_ < 0 || rl_max_ > RP_LAUNCH_MAXFD)\
        rl_max_ = RP_LAUNCH_MAXFD;\
    for (rl_c_ = (lo); rl_c_ < rl_max_; rl_c_++) close(rl_c_);\
} while (0)

#if defined(__FreeBSD__)
#define rp_launch_closefrom_(lo) closefrom(lo)
#elif defined(__linux__)
#include <sys/syscall.h>
#ifdef SYS_close_range
#define RP_SYS_close_range_ SYS_close_range
#else
#define RP_SYS_close_range_ 436     /* the same number on every architecture */
#endif
/* kernel 5.9+; ENOSYS before that */
#define rp_launch_closefrom_(lo) do {\
    if (syscall(RP_SYS_close_range_, (unsigned int)(lo), ~0U, 0U) != 0)\
        rp_launch_closeloop_(lo);\
} while (0)
#else
#define rp_launch_closefrom_(lo) rp_launch_closeloop_(lo)
#endif

/* rp_close_fds_except(keepfds, nkeep): for a child between fork() and
 * exec().  Closes every descriptor above 2 except the `nkeep' listed, and
 * makes those survive the exec. */
#define rp_close_fds_except(keepfds, nkeep) do {\
    const int *rc_keep_ = (keepfds);\
    int rc_nkeep_ = (nkeep), rc_fd_, rc_i_, rc_hi_ = 2;\
    for (rc_i_ = 0; rc_i_ < rc_nkeep_; rc_i_++)\
        if (rc_keep_[rc_i_] > rc_hi_) rc_hi_ = rc_keep_[rc_i_];\
    /* one by one up to the highest kept, then all the rest at once */\
    for (rc_fd_ = 3; rc_fd_ < rc_hi_; rc_fd_++) {\
        for (rc_i_ = 0; rc_i_ < rc_nkeep_; rc_i_++)\
            if (rc_keep_[rc_i_] == rc_fd_) break;\
        if (rc_i_ == rc_nkeep_) close(rc_fd_);\
    }\
    rp_launch_closefrom_(rc_hi_ + 1);\
    for (rc_i_ = 0; rc_i_ < rc_nkeep_; rc_i_++)\
        rp_fd_keep_on_exec(rc_keep_[rc_i_]);\
} while (0)

#define rp_launch(path, argv, keepfds, nkeep) ({\
    const char *rl_path_ = (path);\
    char *const *rl_argv_ = (argv);\
    const int *rl_keep_ = (keepfds);\
    int rl_nkeep_ = (nkeep);\
    pid_t rl_pid_ = fork();\
    if (rl_pid_ == 0) {\
        rp_close_fds_except(rl_keep_, rl_nkeep_);\
        execv(rl_path_, rl_argv_);\
        _exit(127);\
    }\
    rl_pid_;\
})
#endif

/* Ask for SIGCHLD auto-reap (SIG_IGN) process-wide.  Use instead of
   signal(SIGCHLD, SIG_IGN): it is deferred while any utils.exec() is
   waiting on a child, which needs SIG_DFL to get its exit status. */
void rp_sigchld_ignore(void);

/* Re-point rampart's cached home directory (and $HOME) -- see
   rampart-utils.c.  Used after a privilege drop, since setuid() leaves
   the environment (and therefore ~/.rampart lookups) pointing at the
   original user's home. */
int rp_set_home_dir(const char *newhome);

/* duk_console_init: provided by the duktape fork as
 * duk_rp_install_console_extended (auto-installed at heap-create when
 * DUK_RP_USE_CONSOLE_EXTENDED is on).  The DUK_CONSOLE_* flag constants
 * below remain available for legacy callers, but the install function
 * itself is no longer declared here. */
#define DUK_CONSOLE_PROXY_WRAPPER (1U << 0)

/* Flush output after every call. */
#define DUK_CONSOLE_FLUSH (1U << 1)

/* Send output to stdout only (default is mixed stdout/stderr). */
#define DUK_CONSOLE_STDOUT_ONLY (1U << 2)

/* Send output to stderr only (default is mixed stdout/stderr). */
#define DUK_CONSOLE_STDERR_ONLY (1U << 3)

//create thread to watch a pid, exit if it disappears
int rp_watch_pid(pid_t pid, const char *msg);

//modes for rampart-crypto-passwd
#define crypto_passwd_unset 0  //unused
#define crypto_passwd_crypt 1
#define crypto_passwd_md5 2
#define crypto_passwd_apr1 3
#define crypto_passwd_aixmd5 4
#define crypto_passwd_sha256 5
#define crypto_passwd_sha512 6

/* vector types */
typedef enum {
    rp_vec_unknown = 0,
    rp_vec_f64,
    rp_vec_f32,
    rp_vec_f16,
    rp_vec_bf16,
    rp_vec_i8,
    rp_vec_u8,
    rp_vec_b8   /* packed 1-bit-per-dimension (binary) vector */
} rp_vec_type;

/* push new native vector type given a buffer (at idx), a type and dim (dim is metadata: sz/elsz) */
void rp_push_new_vector(duk_context *ctx, rp_vec_type type, size_t dim, duk_idx_t idx);

/* vector conversions */
// no checks on *dst size.  You must provide a buffer of the proper size.
// e.g. for f16_to_f32, dst must be malloc(n*sizeof(float))
// Float <-> Float
void rpvec_f16_to_f32(const uint16_t* src, float* dst, size_t n);
void rpvec_f32_to_f16(const float* src, uint16_t* dst, size_t n);
void rpvec_f64_to_f32(const double* src, float* dst, size_t n);
void rpvec_f32_to_f64(const float* src, double* dst, size_t n);
void rpvec_f64_to_f16(const double* src, uint16_t* dst, size_t n);
void rpvec_f16_to_f64(const uint16_t* src, double* dst, size_t n);
void rpvec_bf16_to_f32(const uint16_t* src, float* dst, size_t n);
void rpvec_f32_to_bf16(const float* src, uint16_t* dst, size_t n);
void rpvec_f64_to_bf16(const double* src, uint16_t* dst, size_t n);
void rpvec_bf16_to_f64(const uint16_t* src, double* dst, size_t n);

// Float <-> U8 (quantization)
void rpvec_f32_to_u8(const float* src, uint8_t* dst, size_t n, float scale, int zp);
void rpvec_u8_to_f32(const uint8_t* src, float* dst, size_t n, float scale, int zp);
void rpvec_f64_to_u8(const double* src, uint8_t* dst, size_t n, double scale, int zp);
void rpvec_u8_to_f64(const uint8_t* src, double* dst, size_t n, double scale, int zp);
void rpvec_f16_to_u8(const uint16_t* src, uint8_t* dst, size_t n, float scale, int zp);
void rpvec_u8_to_f16(const uint8_t* src, uint16_t* dst, size_t n, float scale, int zp);

// Float <-> I8 (quantization)
void rpvec_f32_to_i8(const float* src, int8_t* dst, size_t n, float scale, int zp);
void rpvec_i8_to_f32(const int8_t* src, float* dst, size_t n, float scale, int zp);
void rpvec_f64_to_i8(const double* src, int8_t* dst, size_t n, double scale, int zp);
void rpvec_i8_to_f64(const int8_t* src, double* dst, size_t n, double scale, int zp);
void rpvec_f16_to_i8(const uint16_t* src, int8_t* dst, size_t n, float scale, int zp);
void rpvec_i8_to_f16(const int8_t* src, uint16_t* dst, size_t n, float scale, int zp);

// Bit pack / unpack (double <-> b8)
void rpvec_f64_to_b8_threshold(const double* src, uint8_t* dst_bits, size_t n, double thresh);
void rpvec_b8_to_u8_bytes(const uint8_t* src_bits, uint8_t* dst_bytes, size_t n);

// untested and currently unused:
void rpvec_i8_to_i4(const int8_t *in, uint8_t *out, size_t dim);
void rpvec_i4_to_i8(const uint8_t *in, int8_t *out, size_t dim);


/* ------------------------------------------------------------------ *
 * charset detection and conversion to UTF-8   (rampart-utils.c)
 * ------------------------------------------------------------------ *
 *
 * WHY THIS IS IN THE CORE BINARY AND NOT IN A MODULE.  Three callers
 * need it and they cannot depend on each other:
 *
 *   - TextDecoder, which lives in the duktape fork and today rejects
 *     every label except utf-8, contrary to the WHATWG Encoding
 *     Standard;
 *   - rampart-totext.so, whose text converters copy file bytes straight
 *     into a duktape string -- a string holding invalid UTF-8 throws a
 *     bare "internal error" from the first String.replace() that
 *     touches it, naming neither the cause nor the document;
 *   - JS callers holding bytes and a charset from somewhere this
 *     library will never see: an HTTP Content-Type header, a MIME part,
 *     an upload, a database blob.
 *
 * Modules resolve these symbols from the rampart process at dlopen
 * time, the same way rampart-totext.so already resolves libdeflate.
 *
 * The conversion itself is iconv(3), which is in libc on Linux (since
 * glibc 2.2.5, verified on the manylinux 2_17 floor) and on FreeBSD
 * (verified on 14.3); macOS links the system libiconv with -liconv
 * (verified on 11.7).  No process is ever spawned.
 */

typedef enum {
    RP_CS_SRC_BOM = 0,      /* a byte order mark decided it            */
    RP_CS_SRC_DECLARED,     /* the caller supplied the charset         */
    RP_CS_SRC_VALID_UTF8,   /* it already is valid UTF-8 (or ASCII)    */
    RP_CS_SRC_ASSUMED,      /* not valid UTF-8; assumed windows-1252   */
    RP_CS_SRC_UNKNOWN
} rp_charset_source;

typedef struct {
    const char       *charset;   /* canonical name, static string      */
    rp_charset_source source;
    int               is_ascii;  /* 7-bit only: no conversion needed   */
    size_t            tail_at;   /* offset of an INCOMPLETE final
                                  * sequence, or len if there is none.
                                  * Valid UTF-8 that simply stops mid
                                  * character is still not a string a
                                  * caller may hold -- see the fast path
                                  * in rp_charset_to_utf8.              */
} rp_charset_info;

typedef struct {
    char   *text;        /* malloc'd UTF-8, NUL terminated; caller frees */
    size_t  len;
    size_t  repairs;     /* undecodable bytes replaced with U+FFFD       */
    size_t  tail;        /* bytes left unconsumed: an incomplete final
                          * sequence, which a streaming caller must
                          * carry into the next chunk rather than
                          * replace                                     */
    const char *charset; /* what it was decoded AS                      */
    rp_charset_source source;
} rp_charset_result;

#define RP_CS_FATAL   1  /* fail on undecodable input instead of U+FFFD */
#define RP_CS_STREAM  2  /* keep an incomplete final sequence as `tail' */

/* Look at the bytes and decide what they are.  Never fails. */
void rp_charset_detect(const unsigned char *buf, size_t len,
                       const char *declared, rp_charset_info *out);

/* Convert to UTF-8.  `from' may be NULL to detect.  Returns 0 on
 * success, -1 on failure (with *err set to a static message). */
int rp_charset_to_utf8(const unsigned char *buf, size_t len,
                       const char *from, int flags,
                       rp_charset_result *out, const char **err);

void rp_charset_result_free(rp_charset_result *r);

/* WHATWG Encoding Standard label -> a name iconv understands.
 * Returns NULL for a label the standard does not define. */
const char *rp_charset_from_label(const char *label);

// calculate distance/score using simsimd
double rp_vector_distance(void *a, void *b, size_t bytesize, const char *metric, const char *datatype, const char **err);

#if defined(__cplusplus)
}
#endif /* end 'extern "C"' wrapper */

#endif /* RP_H_INCLUDED */
