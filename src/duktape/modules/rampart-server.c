/* Copyright (C) 2026  Aaron Flin - All Rights Reserved
 * You may use, distribute or alter this code under the
 * terms of the MIT license
 * see https://opensource.org/licenses/MIT
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <errno.h>
#include <ctype.h>
#include <arpa/inet.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/stat.h>
#ifdef __linux__
#include <sys/syscall.h>
#endif
#include <unistd.h>
#include <fcntl.h>
#include <time.h>
#include <signal.h>
#include <sys/wait.h>
#include <sys/mman.h>
#include <sys/param.h>
#include <grp.h>
#include <poll.h>

#ifdef __APPLE__
#include <uuid/uuid.h>
#include <sys/sysctl.h>
#ifdef __APPLE__
#include <pthread/qos.h>
#endif
#endif

#if defined(__FreeBSD__)
#include <sys/socket.h>
#include <netinet/in.h>
#endif

#if !defined(NO_SYS_UN) && !defined(_WIN32)
#include <sys/un.h>
#endif

#include <pwd.h>

#include "evhtp/evhtp.h"
#include "../ws/evhtp_ws.h"
#include "rp_zip.h"
#include "rp_server.h"

/* this module's version; bump it when the module changes (see rampart.h) */
RP_MODULE_VERSION("0.8.1");
#include "../core/module.h"
#include "mime.h"
#include "../register.h"
#include "../globals/printf.h"
#include "libdeflate.h"
#include "event2/dns.h"

//#define RP_TO_DEBUG
//#define RP_TIMEO_DEBUG

#define SOCKBACKLOG 2048

RP_MTYPES *allmimes=rp_mimetypes;
int n_allmimes =nRpMtypes;
struct timeval ctimeout;
int rp_server_logging=0;
size_t default_range_bytes=1<<23;

extern int RP_TX_isforked;
extern char *RP_script_path;
extern int rp_has_zip_payload;
uid_t unprivu=0;
gid_t unprivg=0;
/* home dir and name of the unprivileged `user:', copied from its passwd
   entry while we are still root; applied to $HOME at the privilege drop
   (setuid() does not change the environment). */
static char unprivhome[PATH_MAX]="";
static char unprivname[256]="";
#ifdef __linux__
int   allow_user_switch=0;
#endif

//#define RP_TIMEO_DEBUG
#ifdef RP_TIMEO_DEBUG
#define debugf(...) printf(__VA_ARGS__);
#else
#define debugf(...) /* Do nothing */
#endif


#define xxdprintf(...) do{\
    printf("(%d) at %d (thread %d): ", (int)getpid(),__LINE__, get_thread_num());\
    printf(__VA_ARGS__);\
    fflush(stdout);\
}while(0)


int rp_have_log_func=0;
volatile int gl_threadno = 0;
int rampart_server_started=0;
int developer_mode=0;
__thread int thread_local_server_thread_num=0;

/* Set on threads that have no Duktape context of their own (proxy-only
   threads).  They never call set_thread_num, so get_current_thread()
   there resolves to the MAIN thread -- running JS on it would use
   another thread's heap. */
__thread int thread_local_no_js=0;

/* Depth guard for the error handlers.  A notFound/500 handler that throws
   sends another 500, which runs the handler again -- unbounded recursion
   until the stack ran out.  Nonzero means we are already inside one. */
__thread int thread_local_in_err_handler=0;
//extern duk_context **thread_ctx;

RPTHR **server_thread=NULL;

int rp_using_ssl = 0;
static char *scheme="http://";

/* DEBUGGING MACROS */

static const char *method_strmap[] = {
    "GET",
    "HEAD",
    "POST",
    "PUT",
    "DELETE",
    "MKCOL",
    "COPY",
    "MOVE",
    "OPTIONS",
    "PROPFIND",
    "PROPATCH",
    "LOCK",
    "UNLOCK",
    "TRACE",
    "CONNECT",
    "PATCH",
    "UNKNOWN"
};

/*
static const char *scheme_strmap[] = {
    "",
    "ftp://",
    "http://",
    "htps://",
    "nfs://",
    ""
};
*/

/* a duk http request struct
    keeps info about request, callback,
    timeout and thread number for thread specific info
*/

#define MODULE_NONE 0
#define MODULE_FILE 1
#define MODULE_FILE_RELOAD 2 //unused
#define MODULE_PATH 3

#define AUX_BUF_CHUNK 16384

#define DHS struct duk_rp_http_s
DHS
{
    int   mod_exact_from;   /* Windows, macOS: offset in module_name where the URL-derived part starts (0: none) */
    duk_context       *ctx;          // duk context for this thread (updated in thread), both normal and websockets
    evhtp_request_t   *req;          // the evhtp request struct for the current request (updated in thread, upon each request)
    int                timeout;      // timeout for the duk script
    uint16_t           threadno;     // our current thread number
    uint16_t           pathlen;      // length of the url path if module==MODULE_PATH
    char              *module_name;  // name of the module
    char              *reqpath;      // same as dhs->req->uri->path->full
    void              *aux;          // generic pointer - currently used for dirlist()
    void              *auxbuf;       // aux buffer for req.printf and req.put.
    size_t             bufsz;        // size of aux buffer.
    size_t             bufpos;       // end position of data in aux buffer.
    duk_idx_t          func_idx;     // location of the callback (set at server start, or for modules, upon require()) //4 bytes
    int16_t  module   :8,            // is 0 for normal fuction, 1 for js module, 3 for module path. only 2 bits needed
             unused   :8;
    uint16_t freeme   :1,            // whether this is a temporary struct that needs to be freed after use.
             skip_wrap:1,            // flag for 404, 500 etc, don't run the start script
             uunused  :14;
};


static DHS *dhs404 = NULL;
static DHS *dhs_dirlist = NULL;


//wrap functions, run before and after every main callback
static DHS *dhs_beginfunc_template = NULL;
static DHS **dhs_beginfuncs = NULL;
static int begin_run_on_file=0;

static DHS *dhs_endfunc_template = NULL;
static DHS **dhs_endfuncs = NULL;

/* ---- authMod: session authentication ---- */

/* protected path config (parsed from authModConf JSON, stored in C) */
typedef struct rp_auth_ppath_s {
    char *path;
    int   pathlen;
    int   level;
    char *redirect;
} rp_auth_ppath;

static rp_auth_ppath *auth_ppaths = NULL;
static int auth_num_ppaths = 0;
/* Seconds between websocket revalidations, from `wsRecheckSeconds' in the
 * auth config.  Checking every inbound frame roughly halves frame
 * throughput (measured: 14k/s vs 30k/s on an empty handler), because the
 * whole req object goes through the auth function each time.  So the
 * default bounds how long a revoked or expired session may keep using an
 * already-open socket, rather than paying that on every frame.  Set 0 to
 * check every frame. */
static int auth_ws_recheck = 20;
static char **auth_redir_exts = NULL;
static int auth_num_redir_exts = 0;

static int auth_mod_active = 0;
/* Auth config as CBOR, encoded once on the main thread; each thread
   decodes its own copy in initThread. */
static void   *auth_conf_cbor = NULL;
static duk_size_t auth_conf_cbor_len = 0;
/* ---- end authMod declarations ---- */

/* forward declarations for rate limiter */
void sa_to_string(void *sa, char *buf, size_t bufsz);
static void sendresp(evhtp_request_t *request, evhtp_res code, int chunked);

/* ---- rate limiter: token bucket with per-bucket locks ---- */

#ifndef RP_RATELIMIT_BUCKETS
#define RP_RATELIMIT_BUCKETS 64
#endif

#if (RP_RATELIMIT_BUCKETS & (RP_RATELIMIT_BUCKETS - 1)) != 0
#error "RP_RATELIMIT_BUCKETS must be a power of 2"
#endif

/* Cap on tracked keys per bucket.  Keys that never repeat (per-cookie or
   per-User-Agent limits) would otherwise accumulate forever, since an
   entry is only reclaimed when its own key comes back. */
#ifndef RP_RATELIMIT_MAX_PER_BUCKET
#define RP_RATELIMIT_MAX_PER_BUCKET 512
#endif

#define RL_KEY_IP          0
#define RL_KEY_FINGERPRINT 1
#define RL_KEY_COOKIE      2

typedef struct rl_entry_s {
    char              *key;        /* hash key string (IP, fingerprint hash, cookie val) */
    double             tokens;     /* remaining tokens */
    double             last_time;  /* last refill time (seconds since epoch) */
    struct rl_entry_s *next;       /* hash chain */
} rl_entry;

typedef struct rl_rule_s {
    char  *path;                   /* URL path prefix to match */
    int    pathlen;
    int    rate;                   /* max requests per window */
    int    window;                 /* window in seconds */
    int    key_type;               /* RL_KEY_IP, RL_KEY_FINGERPRINT, RL_KEY_COOKIE */
    char  *cookie_name;            /* cookie name if key_type == RL_KEY_COOKIE */
} rl_rule;

static rl_rule *rl_rules = NULL;
static int rl_num_rules = 0;

static rl_entry *rl_buckets[RP_RATELIMIT_BUCKETS] = {0};
static pthread_mutex_t rl_locks[RP_RATELIMIT_BUCKETS];
static int rl_initialized = 0;

static void rl_init_locks(void)
{
    int i;
    if (rl_initialized) return;
    for (i = 0; i < RP_RATELIMIT_BUCKETS; i++)
        pthread_mutex_init(&rl_locks[i], NULL);
    rl_initialized = 1;
}

/* djb2 hash */
static unsigned int rl_hash(const char *str)
{
    unsigned int h = 5381;
    int c;
    while ((c = (unsigned char)*str++))
        h = ((h << 5) + h) + c;
    return h;
}

/* build the rate limit key from the request */
static const char *rl_build_key(evhtp_request_t *req, rl_rule *rule,
                                char *buf, int bufsz)
{
    evhtp_connection_t *conn = evhtp_request_get_connection(req);

    switch (rule->key_type)
    {
        case RL_KEY_IP:
        {
            sa_to_string((void *)conn->saddr, buf, bufsz);
            return buf;
        }
        case RL_KEY_FINGERPRINT:
        {
            /* hash of IP + User-Agent + Accept-Language + Accept-Encoding */
            char ipbuf[INET6_ADDRSTRLEN];
            const char *ua, *al, *ae;
            unsigned int h;

            sa_to_string((void *)conn->saddr, ipbuf, sizeof(ipbuf));
            ua = evhtp_kv_find(req->headers_in, "User-Agent");
            al = evhtp_kv_find(req->headers_in, "Accept-Language");
            ae = evhtp_kv_find(req->headers_in, "Accept-Encoding");

            h = rl_hash(ipbuf);
            if (ua) h ^= rl_hash(ua);
            if (al) h ^= rl_hash(al);
            if (ae) h ^= rl_hash(ae);

            snprintf(buf, bufsz, "fp:%08x", h);
            return buf;
        }
        case RL_KEY_COOKIE:
        {
            const char *cookie_hdr = evhtp_kv_find(req->headers_in, "Cookie");
            if (cookie_hdr && rule->cookie_name)
            {
                /* simple cookie extraction */
                const char *p = cookie_hdr;
                int nlen = (int)strlen(rule->cookie_name);
                while (*p)
                {
                    while (*p == ' ' || *p == ';' || *p == '\t') p++;
                    if (!*p) break;
                    if (strncmp(p, rule->cookie_name, nlen) == 0 && p[nlen] == '=')
                    {
                        const char *val = p + nlen + 1;
                        const char *end = val;
                        while (*end && *end != ';') end++;
                        if (end - val > 0 && (int)(end - val) < bufsz - 3)
                        {
                            buf[0] = 'c'; buf[1] = ':';
                            memcpy(buf + 2, val, end - val);
                            buf[2 + (end - val)] = '\0';
                            return buf;
                        }
                    }
                    while (*p && *p != ';') p++;
                }
            }
            /* cookie not found — fall back to IP */
            sa_to_string((void *)conn->saddr, buf, bufsz);
            return buf;
        }
    }
    sa_to_string((void *)conn->saddr, buf, bufsz);
    return buf;
}

/*
 * Check rate limit for a request.
 * Returns 1 if allowed, 0 if rate-limited.
 */
/*
 * Check one rule against a keyed entry. Returns 1 if allowed, 0 if denied.
 */
static int rl_check_one(const char *key, rl_rule *rule, double now_time)
{
    unsigned int bucket_idx = rl_hash(key) & (RP_RATELIMIT_BUCKETS - 1);
    double refill_rate = (double)rule->rate / (double)rule->window;
    rl_entry *e, **prev, *oldest = NULL;
    int allowed = 1, nentries = 0;

    pthread_mutex_lock(&rl_locks[bucket_idx]);

    prev = &rl_buckets[bucket_idx];
    e = *prev;
    while (e)
    {
        if (strcmp(e->key, key) == 0)
            break;
        /* remember the stalest entry in case the bucket is full */
        if (!oldest || e->last_time < oldest->last_time)
            oldest = e;
        nentries++;
        prev = &e->next;
        e = e->next;
    }

    if (!e)
    {
        /* Entries live until the same key returns after 2*window, so keys
           that never repeat (per-cookie, per-User-Agent) grew without
           bound.  Cap the bucket and recycle its stalest entry. */
        if (nentries >= RP_RATELIMIT_MAX_PER_BUCKET && oldest)
        {
            char *nk = strdup(key);

            if (!nk)              /* out of memory: fail open */
            {
                pthread_mutex_unlock(&rl_locks[bucket_idx]);
                return 1;
            }
            free(oldest->key);
            oldest->key = nk;
            e = oldest;
            e->tokens = (double)rule->rate - 1.0;
            e->last_time = now_time;
            pthread_mutex_unlock(&rl_locks[bucket_idx]);
            return 1;
        }
        e = malloc(sizeof(rl_entry));
        if (!e)                   /* out of memory: fail open */
        {
            pthread_mutex_unlock(&rl_locks[bucket_idx]);
            return 1;
        }
        e->key = strdup(key);
        if (!e->key)
        {
            free(e);
            pthread_mutex_unlock(&rl_locks[bucket_idx]);
            return 1;
        }
        e->tokens = (double)rule->rate - 1.0;
        e->last_time = now_time;
        e->next = rl_buckets[bucket_idx];
        rl_buckets[bucket_idx] = e;
    }
    else
    {
        double elapsed = now_time - e->last_time;
        if (elapsed > 0)
        {
            e->tokens += elapsed * refill_rate;
            if (e->tokens > (double)rule->rate)
                e->tokens = (double)rule->rate;
            e->last_time = now_time;
        }

        if (e->tokens >= 1.0)
        {
            e->tokens -= 1.0;
        }
        else
        {
            allowed = 0;
        }

        if (e->tokens >= (double)rule->rate && elapsed > (double)rule->window * 2)
        {
            *prev = e->next;
            free(e->key);
            free(e);
        }
    }

    pthread_mutex_unlock(&rl_locks[bucket_idx]);
    return allowed;
}

/*
 * Check rate limit for a request.
 * Checks ALL matching rules — the request must pass every one.
 * Returns 1 if allowed, 0 if any rule denies.
 */
static int rl_check(evhtp_request_t *req)
{
    char keybuf[256];
    double now_time;
    int i, allowed = 1, matched = 0;
    const char *request_path;

    if (rl_num_rules == 0)
        return 1;

    request_path = req->uri->path->full;
    now_time = (double)time(NULL);

    for (i = 0; i < rl_num_rules; i++)
    {
        rl_rule *rule = &rl_rules[i];

        if (strncmp(request_path, rule->path, rule->pathlen) != 0)
            continue;

        matched = 1;

        /* build key with rule path prefix */
        {
            /* snprintf returns what it WOULD have written, so a long
               configured path made plen exceed the buffer: the offset
               ran past keybuf and the remaining size underflowed. */
            int plen = snprintf(keybuf, sizeof(keybuf), "%s|", rule->path);
            if (plen < 0)
                plen = 0;
            if ((size_t)plen >= sizeof(keybuf) - 1)
                plen = (int)sizeof(keybuf) - 2;
            rl_build_key(req, rule, keybuf + plen, sizeof(keybuf) - (size_t)plen);
        }

        if (!rl_check_one(keybuf, rule, now_time))
            allowed = 0;
    }

    if (!matched)
        return 1;

    return allowed;
}

static void send429(evhtp_request_t *req)
{
    evhtp_headers_add_header(req->headers_out,
        evhtp_header_new("Content-Type", "text/html", 0, 0));
    evhtp_headers_add_header(req->headers_out,
        evhtp_header_new("Retry-After", "60", 0, 0));
    char msg[] = "<html><head><title>429 Too Many Requests</title></head>"
                 "<body><h1>Too Many Requests</h1>"
                 "<p>Rate limit exceeded. Please try again later.</p></body></html>";
    evbuffer_add(req->buffer_out, msg, strlen(msg));
    sendresp(req, 429, 0);
}

/* ---- thread limiter: pin URL prefixes to a subset of the JS threads ---- */

typedef struct tl_set_s {
    char *group;     /* group name, or NULL for a per-rule set */
    int   count;     /* threads requested in the config */
    int   nthreads;  /* threads assigned (count, clamped to what exists) */
    int  *threads;   /* server thread numbers in this set */
    char *inset;     /* inset[thrno] != 0 when thread thrno is a member */
    int   rr;        /* rotating start index so equal loads spread evenly */
} tl_set;

typedef struct tl_rule_s {
    char   *path;    /* URL path prefix */
    int     pathlen;
    int     setidx;  /* index into tl_sets while parsing */
    tl_set *set;     /* resolved once tl_sets is final */
} tl_rule;

static tl_rule *tl_rules = NULL;
static int      tl_num_rules = 0;
static tl_set  *tl_sets = NULL;
static int      tl_num_sets = 0;

/* longest matching prefix wins; NULL when no rule matches */
static tl_rule *tl_match(const char *path)
{
    tl_rule *best = NULL;
    int i;

    for (i = 0; i < tl_num_rules; i++)
    {
        tl_rule *r = &tl_rules[i];
        if (strncmp(path, r->path, r->pathlen) == 0 &&
            (best == NULL || r->pathlen > best->pathlen))
            best = r;
    }
    return best;
}

/* Hand out thread numbers to each set from the top of the JS pool
   downward, skipping thread 0 so one thread never runs a limited path.
   accept() prefers the lowest idle thread, so the top threads are the
   least busy.  When sets ask for more than exist, wrap around and share. */
static void tl_assign_threads(int njs)
{
    int avail = njs - 1;
    int cursor = njs - 1;
    int i, j;

    for (i = 0; i < tl_num_sets; i++)
    {
        tl_set *s = &tl_sets[i];

        s->nthreads = s->count;
        if (avail < 1)
            s->nthreads = 1;            /* single thread: everything runs on 0 */
        else if (s->nthreads > avail)
            s->nthreads = avail;

        CALLOC(s->threads, s->nthreads * sizeof(int));
        CALLOC(s->inset, njs);

        for (j = 0; j < s->nthreads; j++)
        {
            if (avail < 1)
                cursor = 0;
            else if (cursor < 1)
                cursor = njs - 1;
            s->threads[j] = cursor;
            s->inset[cursor] = 1;
            cursor--;
        }
    }
}

/* ---- end rate limiter ---- */

static DHS *new_dhs(duk_context *ctx, int idx)
{
    DHS *dhs = NULL;

    REMALLOC(dhs, sizeof(DHS));
    dhs->func_idx = (duk_idx_t)idx;
    dhs->module=MODULE_NONE;
    dhs->module_name=NULL;
    dhs->ctx = ctx;
    dhs->req = NULL;
    dhs->aux = NULL;
    dhs->reqpath=NULL;
    dhs->pathlen=0;
    /* afaik there is no TIME_T_MAX */
    dhs->timeout = RP_TIME_T_FOREVER;
    dhs->auxbuf = NULL;
    dhs->bufsz = 0;
    dhs->bufpos = 0;
    dhs->freeme = 0;
    dhs->skip_wrap = 0;
    return (dhs);
}

/* malloc, clone and steal aux buffer */
static DHS *clone_dhs(DHS *indhs)
{
    DHS *dhs = NULL;

    REMALLOC(dhs, sizeof(DHS));
    memcpy (dhs, indhs, sizeof(DHS));
    /*
    dhs->func_idx =       indhs->func_idx;
    dhs->module=          indhs->module;
    dhs->module_name=     indhs->module_name;
    dhs->ctx =            indhs->ctx;
    dhs->req =            indhs->req;
    dhs->aux =            indhs->aux;
    dhs->reqpath=         indhs->reqpath;
    dhs->pathlen=         indhs->pathlen;
    dhs->timeout =        indhs->timeout;
    dhs->auxbuf =         indhs->auxbuf;


    dhs->bufsz =          indhs->bufsz;
    dhs->bufpos =         indhs->bufpos;
    */
    dhs->freeme =         1;

    indhs->auxbuf=NULL;
    indhs->bufsz=0;
    indhs->bufpos =0;

    return (dhs);
}


/* mapping for url to filesystem */
#define DHMAP struct fsmap_s
DHMAP
{
    DHS *dhs;
    int nheaders;
    char **hkeys;
    char **hvals;
    char *key;
    char *val;
};
DHMAP **all_dhmaps=NULL;
int n_dhmaps=0;

/* ************************************************************
   REVERSE PROXY SUPPORT
   ************************************************************ */

#define PROXY_CONF struct proxy_conf_s
PROXY_CONF {
    char        *upstream_host;     /* hostname or IP of upstream */
    uint16_t     upstream_port;     /* port of upstream */
    char        *upstream_path;     /* path prefix on upstream (e.g. "/api/") */
    char        *local_path;        /* the mapped local path (e.g. "/api/") */
    int          local_path_len;    /* strlen of local_path for prefix stripping */
    int          use_ssl;           /* 1 if upstream is https */
#ifndef EVHTP_DISABLE_SSL
    SSL_CTX     *ssl_ctx;           /* OpenSSL context for outbound HTTPS */
#endif
    int          nheaders;          /* number of extra headers to inject */
    char       **hkeys;             /* extra header keys */
    char       **hvals;             /* extra header values */
    int          timeout_secs;      /* 0: 30s to response headers, then no limit.
                                       N: N s to headers, then N s idle between body pieces */
    int          insecure;          /* skip SSL certificate verification */
    char        *upstream_unix;     /* upstream is this unix socket, not host:port */
    int          ndrop;             /* request headers not to forward (headers: {Name: null}) */
    char       **drop;
    int          ndropcookies;      /* cookies passed in neither direction (dropCookies) */
    char       **dropcookies;
};

#define PROXY_STATE struct proxy_state_s
PROXY_STATE {
    evhtp_request_t    *client_req;     /* inbound request from client */
    evhtp_connection_t *upstream_conn;  /* outbound connection to upstream */
    PROXY_CONF         *conf;           /* route configuration */
    struct event_base  *base;           /* this thread's event base */
    struct event       *timeout_ev;     /* headers deadline, then idle timer */
    struct event       *teardown_ev;    /* deferred: free upstream_conn + ps outside its parser */
    int                 finished;       /* set once the client reply is done or the client is gone */
    int                 streaming;      /* client reply started with evhtp_send_reply_chunk_start */
    int                 paused;         /* upstream read paused until the client drains */
    int                 status;         /* upstream status, for the access log */
};

/* streaming backpressure: pause the upstream when this much is queued for
   the client, resume once it drains */
#define PROXY_HIGH_WATER (1024 * 1024)

/* WebSocket proxy relay state */
#define WS_PROXY_STATE struct ws_proxy_state_s
WS_PROXY_STATE {
    struct bufferevent *client_bev;      /* client-side bufferevent (taken from evhtp) */
    struct bufferevent *upstream_bev;    /* upstream bufferevent (raw TCP) */
    evhtp_request_t    *client_req;     /* kept only during handshake phase */
    evhtp_connection_t *client_conn;    /* evhtp connection, freed after takeover */
    PROXY_CONF         *conf;
    struct event       *timeout_ev;
    int                 handshake_done;  /* 1 after 101 received from upstream */
};

static int n_proxy_confs = 0;
static int proxy_extra_threads = 0;
static int js_thread_count = 0;      /* number of threads with Duktape contexts */

static void simplefree(void *arg)
{
    if(arg)
        free(arg);
}

static void duk_rp_json_safe_encode(duk_context *ctx, duk_idx_t idx)
{

    idx = duk_normalize_index(ctx, idx);
    duk_get_global_string(ctx, "JSON");
    duk_push_string(ctx, "stringify");
    duk_dup(ctx, idx);

    if(duk_pcall_prop(ctx, -3, 1))
    {
        if (duk_is_error(ctx, -1) )
        {
            duk_get_prop_string(ctx, -1, "stack");
            duk_remove(ctx, -2);
            duk_safe_to_string(ctx, -1);
            duk_push_sprintf(ctx, "{\"error\" : %s}", duk_json_encode(ctx, -1));
            duk_remove(ctx, -2);
        }
        else if (duk_is_string(ctx, -1))
        {
            duk_safe_to_string(ctx, -1);
            duk_push_sprintf(ctx, "{\"error\" : %s}", duk_json_encode(ctx, -1));
            duk_remove(ctx, -2);
        }
        else
        {
            duk_pop(ctx);
            duk_push_sprintf(ctx, "{\"error\" : \"unknown json conversion error\"}");
        }
    }
    duk_remove(ctx, -2); /* JSON */
    duk_replace(ctx, idx);
}


/* Internal helper: format a time_t as an HTTP-date string into buf. */
static void format_http_date(time_t secs, char *buf, size_t buflen)
{
    struct tm tm_buf;
    struct tm *ptm = gmtime_r(&secs, &tm_buf);
    /* Thu, 21 May 2020 01:41:20 GMT */
    strftime(buf, buflen, "%a, %d %b %Y %T GMT", ptm);
}

static void setdate_header(evhtp_request_t *req, time_t secs)
{
    if(!secs)
        secs=time(NULL);
    if(secs != -1)
    {
        char buf[128];
        format_http_date(secs, buf, sizeof(buf));
        evhtp_headers_add_header(req->headers_out, evhtp_header_new("Date", buf, 0, 1));
    }
}

static void setlastmodified_header(evhtp_request_t *req, time_t secs)
{
    if(secs > 0)
    {
        char buf[128];
        format_http_date(secs, buf, sizeof(buf));
        evhtp_headers_add_header(req->headers_out, evhtp_header_new("Last-Modified", buf, 0, 1));
    }
}

/* free the data after evbuffer is done with it */
static void frefcb(const void *data, size_t datalen, void *val)
{
    if(val)
        free((void *)val);
    else if(data)
        free((void *)data);
}

static int comp_min_size=1000;
static int compress_scripts = 0;

static int compress_resp(evhtp_request_t *req, int level, void **outbuf)
{
    struct libdeflate_compressor *compressor;
    size_t inlen=0, outlen=0;
    void *outgz = NULL;
    void *in = NULL;
    struct evbuffer *buf = req->buffer_out;

    inlen = evbuffer_get_length(buf);
    if (inlen < comp_min_size)
    {
        return 0;
    }
    in = (void*) evbuffer_pullup(buf, -1);

    compressor=libdeflate_alloc_compressor(level);
    if(!compressor)
        return 0;

    outlen = libdeflate_gzip_compress_bound(compressor, inlen);
    REMALLOC(outgz, outlen);
    outlen = libdeflate_gzip_compress(compressor, in, inlen, outgz, outlen);

    libdeflate_free_compressor(compressor);

    if (outlen == 0)
    {
        // bug fix: added free(outgz) when compression fails - 2026-02-27
        free(outgz);
        return 0;
    }

    // error check this. -1 return is an error - but then what?  Is the buffer still good?
    evbuffer_drain(buf, inlen);
    evbuffer_add_reference(buf, outgz, outlen, frefcb, outgz);
    if(outbuf)
        *outbuf = outgz;

    return outlen;
}

/* A client on a unix socket has no address: "unix:", as nginx has it */
void sa_to_string(void *sa, char *buf, size_t bufsz)
{
    if (((struct sockaddr *)sa)->sa_family == AF_INET6)
        inet_ntop(AF_INET6, &((struct sockaddr_in6 *)sa)->sin6_addr, buf, bufsz);
    else if (((struct sockaddr *)sa)->sa_family == AF_INET)
        inet_ntop(AF_INET, &((struct sockaddr_in *)sa)->sin_addr, buf, bufsz);
    else
        snprintf(buf, bufsz, "unix:");
}

#define printerr(args...) do {\
    time_t now = time(NULL);\
    struct tm ti_s, *timeinfo;\
    char date[32];\
    \
    timeinfo = localtime_r(&now,&ti_s);\
    strftime(date,32,"%d/%b/%Y:%H:%M:%S %z",timeinfo);\
    RP_PTLOCK(&errlock);\
    fprintf(error_fh, "%s ", date);\
    fprintf(error_fh, args);\
    fflush(error_fh);\
    RP_PTUNLOCK(&errlock);\
} while(0)

// for when behind a proxy like nginx, use this header for ip address
static const char *ip_in_header=NULL;

static void writelog(evhtp_request_t *req, int code)
{
    evhtp_connection_t *conn = evhtp_request_get_connection(req);
    void *sa = (void *)conn->saddr;
    time_t now = time(NULL);
    struct tm ti_s, *timeinfo;
    char *addr=NULL, address[INET6_ADDRSTRLEN], date[32],
        *q="", *qm="", *proto="";
    const char *length, *ua, *ref, *method_raw = evhtp_request_get_method_raw(req);
    int method = evhtp_request_get_method(req);
    evhtp_path_t *path = req->uri->path;

    if( ip_in_header )
        addr=(char *) evhtp_kv_find(req->headers_in, (char *)ip_in_header);

    if(!addr)
    {
        sa_to_string(sa, address, sizeof(address));
        addr=address;
    }

    timeinfo = localtime_r(&now,&ti_s);
    strftime(date,32,"%d/%b/%Y:%H:%M:%S %z",timeinfo);

    if (method >= 16)
        method = 16;

    if(req->uri->query_raw && strlen((char*)req->uri->query_raw))
    {
        qm="?";
        q=(char*)req->uri->query_raw;
    }

    if(req->proto==EVHTP_PROTO_10)
        proto="HTTP/1.0";
    else if (req->proto==EVHTP_PROTO_11)
        proto="HTTP/1.1";

    if( !(length=evhtp_kv_find(req->headers_out,"Content-Length")) )
        length="-";

    if( !(ref=evhtp_kv_find(req->headers_in,"Referer")) )
        ref="-";

    if( !(ua=evhtp_kv_find(req->headers_in,"User-Agent")) )
        ua="-";

    /* A proxy-only thread has no ctx of its own, and get_current_thread()
       would hand back the main thread's -- running the log function there
       would use another thread's heap concurrently. */
    if(rp_have_log_func && !thread_local_no_js)
    {
        RPTHR *thr = get_current_thread();
        duk_context *ctx = thr->ctx;

        //Our stack will be [setTimeout, logfunc, 0, reqinfo, log_line]

        //use timeout to insert into event loop
        duk_get_global_string(ctx, "setTimeout");

        //get logfunc
        duk_get_global_string(ctx, DUK_HIDDEN_SYMBOL("logfunc"));

        //timeout is 0 - run immediately after current event
        duk_push_int(ctx, 0);

        //assemble info
        duk_push_object(ctx);
        duk_push_string(ctx, addr);
        duk_put_prop_string(ctx, -2, "addr");
        duk_push_string(ctx, date);
        duk_put_prop_string(ctx, -2, "dateStr");
        duk_push_string(ctx, method_strmap[method]);
        duk_put_prop_string(ctx, -2, "method");
        duk_push_string(ctx, method_raw);
        duk_put_prop_string(ctx, -2, "methodRaw");
        duk_push_string(ctx, path->full);
        duk_put_prop_string(ctx, -2, "path");
        duk_push_string(ctx, q);
        duk_put_prop_string(ctx, -2, "query");
        duk_push_string(ctx, proto);
        duk_put_prop_string(ctx, -2, "protocol");
        duk_push_int(ctx, code);
        duk_put_prop_string(ctx, -2, "code");

        char *end;
        int len = strtol(length, &end, 10);
        if(*end)
            len=-1;

        duk_push_int(ctx, len);
        duk_put_prop_string(ctx, -2, "length");
        duk_push_string(ctx, ref);
        duk_put_prop_string(ctx, -2, "referer");
        duk_push_string(ctx, ua);
        duk_put_prop_string(ctx, -2, "userAgent");

        duk_push_sprintf(ctx, "%s - - [%s] \"%s %s%s%s %s\" %d %s \"%s\" \"%s\"",
            addr,date,method_strmap[method],
            path->full, qm, q, proto,
            code, length, ref, ua
        );

        if (duk_pcall(ctx, 4))
        {
            const char *errmsg = rp_push_error(ctx, -1, "error in logging function:", rp_print_error_lines);
            printerr("%s", errmsg);
        }

        RP_EMPTY_STACK(ctx);
        return;
    }

    RP_PTLOCK(&loglock);

    fprintf(access_fh,"%s - - [%s] \"%s %s%s%s %s\" %d %s \"%s\" \"%s\"\n",
        addr,date,method_strmap[method],
        path->full, qm, q, proto,
        code, length, ref, ua
    );
    fflush(access_fh);
    RP_PTUNLOCK(&loglock);
}


static void sendresp(evhtp_request_t *request, evhtp_res code, int chunked)
{
    if (!chunked)
        evhtp_send_reply(request, code);
    else
        evhtp_send_reply_chunk_start(request, code);

    if(rp_server_logging)
        writelog(request, (int)code);

}

#define putval(key, val) do {                      \
    if ((char *)(val) != (char *)NULL)             \
    {                                              \
        duk_push_string(ctx, (const char *)(val)); \
        duk_put_prop_string(ctx, -2, (key));       \
    }                                              \
} while(0)

/*
int putkvs(evhtp_kv_t *kv, void *arg)
{
    char *v, *k;
    duk_context *ctx = (duk_context *)arg;

    v = duk_rp_url_decode(kv->val, (int)kv->vlen);
    k = duk_rp_url_decode(kv->key, (int)kv->klen);
    putval(k, v);

    free(k);
    free(v);

    return 0;
}
*/

static int putheaders(evhtp_kv_t *kv, void *arg)
{
    duk_context *ctx = (duk_context *)arg;

    duk_push_lstring(ctx, kv->val, (duk_size_t)kv->vlen);
    duk_put_prop_lstring(ctx, -2, kv->key, (duk_size_t)kv->klen);

    return 0;
}

/* One multipart part-header line, e.g.
     Content-Disposition: form-data; name="x"; filename="y"\r\n
   -> {"Content-Disposition":"form-data", name:"x", filename:"y"}.
   All scans are bounded by the line; malformed lines are ignored. */
void parseheadline(duk_context *ctx, char *line, size_t linesz)
{
    char *end=line+linesz, *p, *e, *prop;
    size_t propsz;

    while(end>line && (end[-1]=='\r' || end[-1]=='\n'))
        end--;

    e=(char*)memchr(line, ':', (size_t)(end-line));
    if(!e)
        return;
    prop=line;
    propsz=(size_t)(e-line);

    p=e+1;
    if(p<end && isspace((unsigned char)*p))
        p++;
    e=p;
    while(e<end && *e!=';')
        e++;
    duk_push_lstring(ctx,p,(duk_size_t)(e-p));
    duk_put_prop_lstring(ctx,-2,prop,(duk_size_t)propsz);

    // get extra attributes after ';'
    p=e;
    while(p<end && *p==';')
    {
        p++;
        while(p<end && isspace((unsigned char)*p)) p++;
        if(p>=end)
            return;

        e=p+1;
        while(e<end && *e!='=')
            e++;
        if(e>=end)
            return;
        prop=p;
        propsz=(size_t)(e-p);

        p=e+1;
        if(p>=end)
        {
            duk_push_string(ctx,"");
            duk_put_prop_lstring(ctx,-2,prop,(duk_size_t)propsz);
            return;
        }
        if(*p=='"')
        {
            p++;
            e=p;
            while(e<end && *e!='"')
                e++;
            if(e>=end)
                return; // unterminated quote
            duk_push_lstring(ctx,p,(duk_size_t)(e-p));
            duk_put_prop_lstring(ctx,-2,prop,(duk_size_t)propsz);
            e++;
        }
        else
        {
            e=p;
            while(e<end && !isspace((unsigned char)*e))
                e++;
            duk_push_lstring(ctx,p,(duk_size_t)(e-p));
            duk_put_prop_lstring(ctx,-2,prop,(duk_size_t)propsz);
        }

        p=e;
        while(p<end && isspace((unsigned char)*p)) p++;
    }
}

void parsehead(duk_context *ctx,void *head, size_t headsz)
{
    char *line=(char *)head, *end=line+headsz;

    while(line<end)
    {
        char *eol=(char*)memmem(line,(size_t)(end-line),"\r\n",2);

        if(!eol)
        {
            parseheadline(ctx,line,(size_t)(end-line));
            break;
        }
        parseheadline(ctx,line,(size_t)(eol+2-line));
        line=eol+2;
    }
}

/* Parse a multipart body into [ {name:..., filename:..., content:Buffer}, ... ].
   content is an external buffer pointing into buf.  Every read is bounded by
   buf+bsz; a part without a blank line ending its headers is skipped. */
void push_multipart(duk_context *ctx, char *bound, void *buf, duk_size_t bsz)
{
    char *start=(char*)buf, *end=start+bsz, *b;
    size_t bound_sz=strlen(bound);

    if(!bound_sz)
        return;

    b=(char*)memmem(start,(size_t)bsz,bound,bound_sz);
    while (b)
    {
        char *begin, *next, *headend, *n;
        size_t sz;

        b+=bound_sz;
        /* "--bound\r\n" starts a part; "--bound--" (or anything else) ends */
        if(end-b >= 2 && b[0]=='\r' && b[1]=='\n')
            begin=b+2;
        else
            break;

        next=(char*)memmem(begin,(size_t)(end-begin),bound,bound_sz);
        if(!next)
            break;

        headend=(char*)memmem(begin,(size_t)(next-begin),"\r\n\r\n",4);
        if(!headend)
        {
            b=next;
            continue;
        }

        duk_push_object(ctx);
        parsehead(ctx,begin,(size_t)(headend+2-begin));
        begin=headend+4;

        /* the part ends before "\r\n--" + bound */
        n=next-1;
        if(n>=begin && *n=='-')n--;//end delim is "--"+bound
        if(n>=begin && *n=='-')n--;
        if(n>=begin && *n=='\n')n--;
        if(n>=begin && *n=='\r')n--;
        sz = (n>=begin) ? (size_t)(n-begin)+1 : 0;

        /* share the memory, and the love */
        duk_push_external_buffer(ctx);
        duk_config_buffer(ctx, -1, begin, sz);
        duk_put_prop_string(ctx,-2,"content");
        duk_put_prop_index(ctx,-2, (duk_uarridx_t)duk_get_length(ctx, -2));

        b=next;
    }
}

static void copy_post_vars(duk_context *ctx)
{
    int is_multipart=0;

    if (!duk_get_prop_string(ctx, -1, "postData"))
    {
        duk_pop(ctx);
        return;
    }

    /* content is an array for multipart, but also for a JSON array body */
    if(duk_get_prop_string(ctx, -1, "Content-Type") && duk_is_string(ctx, -1))
        is_multipart = !strcmp(duk_get_string(ctx, -1), "multipart/form-data");
    duk_pop(ctx);

    if( !duk_get_prop_string(ctx, -1, "content") )
    {
        duk_pop_2(ctx);
        return;
    }
    duk_remove(ctx, -2); /* discard postData ref, content is on top */

    /* multipart data */
    if(is_multipart && duk_is_array(ctx, -1))
    {
        duk_uarridx_t len, i=0;
        char *name=NULL;
        char *freename=NULL;
        const char *filename=NULL;
        size_t namelen=0;

        len=duk_get_length(ctx, -1);

        // [ ..., params_obj, req_obj, content_arr ]
        for (;i<len;i++)
        {
            filename=NULL;
            duk_get_prop_index(ctx, -1, i);
            // [ ..., params_obj, req_obj, content_arr, content_member_obj ]
            if(duk_get_prop_string(ctx, -1, "filename"))
            {
                filename=(char*)duk_get_string(ctx, -1);
            }
            duk_pop(ctx);

            /* a part without a name (no Content-Disposition name=) is skipped */
            duk_get_prop_string(ctx, -1, "name");
            name=(char*)duk_get_string(ctx, -1);
            duk_pop(ctx);
            if(!name)
            {
                duk_pop(ctx); // content_member_obj
                continue;
            }

            namelen=strlen(name);
            if( namelen > 1 && *(name + namelen -1) == ']')
            {
                int doobj=0;
                // look for Content-Disposition: form-data; name="upload[]" style naming
                if (*(name + namelen -2) == '[')
                {
                    name=strdup(name);
                    freename=name;
                    *(name + namelen -2) = '\0';
                    doobj=1;
                }
                else if (namelen > 3)
                {
                    //look for Content-Disposition: form-data; name="upload[somename]" style naming.
                    //TODO: test this.
                    char *p;

                    freename=strdup(name);
                    /* require at least one char between [] and one before [ */
                    p = freename + namelen - 3;
                    while(p > freename+1 && *p!='[')
                        p--;
                    if(*p == '[')
                    {
                        *p='\0';  //term name
                        name=freename;
                        filename=p+1;
                        *(name + namelen -1) = '\0'; //term filename
                        doobj=1;
                        // we should now have "upload\0somename\0
                    }
                }

                if(doobj)
                {
                    duk_uarridx_t idx=0;

                    if(!filename)
                    {
                        if(duk_get_prop_string(ctx, -4, name))
                        {
                            if(!duk_is_object(ctx, -1))
                            {
                                duk_push_array(ctx);
                                duk_pull(ctx, -2);
                                duk_put_prop_index(ctx, -2, 0);
                                idx=1;
                            }
                            else if (!duk_is_array(ctx, -1))
                            {
                                //its an object.  find the first unused numerical key in object
                                while(duk_has_prop_index(ctx, -1, idx))
                                {
                                    idx++;
                                    if(idx>4095)
                                    {
                                        idx=0;
                                        break;
                                    }
                                }
                            }
                            else //its an array
                                idx=duk_get_length(ctx, -1);
                        }
                        else
                        {
                            // new empty array, since it doesn't already exist in req.params
                            duk_pop(ctx);
                            duk_push_array(ctx);
                        }
                        duk_get_prop_string(ctx, -2, "content");
                        if(duk_is_buffer_data(ctx, -1))
                            duk_buffer_to_string(ctx, -1);
                        duk_put_prop_index(ctx, -2, idx);
                    }
                    else
                    {
                        //filename != NULL
                        if(duk_get_prop_string(ctx, -4, name))
                        {
                            if(!duk_is_object(ctx, -1))
                            {
                                duk_push_object(ctx);
                                duk_pull(ctx, -2);
                                duk_put_prop_index(ctx, -2, 0);
                            }
                            else if (duk_is_array(ctx, -1))
                            {
                                duk_uarridx_t l = duk_get_length(ctx, -1);
                                duk_push_object(ctx);
                                //copy array members to new object
                                for (idx=0;idx<l;idx++)
                                {
                                    duk_get_prop_index(ctx, -2, idx);
                                    duk_put_prop_index(ctx, -2, idx);
                                }
                                duk_remove(ctx, -2); //remove array
                            }
                            //else its an object
                        }
                        else
                        {
                            // new empty object, since it doesn't already exist in req.params
                            duk_pop(ctx);
                            duk_push_object(ctx);
                        }
                    }
                    duk_get_prop_string(ctx, -2, "content");
                    //keep file uploads as buffer
                    duk_put_prop_string(ctx, -2, filename);
                    filename=NULL;
                } 
                else
                {
                    duk_get_prop_string(ctx, -1, "content");
                    if(duk_is_buffer_data(ctx, -1))
                        duk_buffer_to_string(ctx, -1);
                }
            }
            else
            {
                duk_get_prop_string(ctx, -1, "content");
                if(duk_is_buffer_data(ctx, -1))
                    duk_buffer_to_string(ctx, -1);
            }

            if(filename)
                duk_put_prop_string(ctx, -5, filename);
            else
                duk_put_prop_string(ctx, -5, name);
            duk_pop(ctx); // content_member_obj
            if(freename)
            {
                free(freename);
                freename=NULL;
            }
        }
    }
    else if (duk_is_object(ctx, -1))
    {
        duk_enum(ctx,-1,DUK_ENUM_OWN_PROPERTIES_ONLY);
        while (duk_next(ctx,-1,1))
        {
            duk_put_prop(ctx,-6); //wow -where the hell am I?
        }
        duk_pop(ctx);
    }

    duk_pop(ctx);
}

#define copy_req_vars(prop) \
    if(duk_get_prop_string(ctx,-1,prop))\
    {\
        duk_enum(ctx,-1,DUK_ENUM_OWN_PROPERTIES_ONLY);\
        while (duk_next(ctx,-1,1))\
        {\
            duk_put_prop(ctx,-6);\
        }\
        duk_pop(ctx);\
    }\
    duk_pop(ctx);\

#define copy_single_req_var(prop,toprop) \
    if(duk_get_prop_string(ctx,-1,prop))\
        duk_put_prop_string(ctx,-3,toprop);\
    else duk_pop(ctx);\

static void flatten_vars(duk_context *ctx)
{
    duk_push_object(ctx);
    duk_dup(ctx,-2);

    /* lowest priority first */
    copy_post_vars(ctx);
    copy_req_vars("query")
    copy_req_vars("cookies")
    copy_req_vars("headers")
/*
    copy_single_req_var("ip","clientIp");
    copy_single_req_var("port","clientPort");
    copy_single_req_var("method","httpMethod");


    if(duk_get_prop_string(ctx,-1,"path"))
    {
        duk_remove(ctx,-2); // this
        copy_single_req_var("file","requestFile");
        copy_single_req_var("path","requestPath");
        copy_single_req_var("base","requestBase");
        copy_single_req_var("full","requestFullPath");
    }
*/
    duk_pop(ctx); /* leave only "flat" object on stack */
}

#define checkauxsize(dhs, size) do{\
    size_t required = dhs->bufpos + size;\
    if(dhs->bufsz < required)\
    {\
        while (dhs->bufsz < required)\
            dhs->bufsz += AUX_BUF_CHUNK;\
        REMALLOC(dhs->auxbuf, dhs->bufsz);\
    }\
} while(0)

/* req.printf output: append to the aux buffer, growing it as needed */
static void rp_out_aux(char character, void *buffer, size_t idx, size_t maxlen)
{
    DHS *dhs = (DHS *)buffer;
    (void)maxlen;

    checkauxsize(dhs, idx + 1);
    ((char *)dhs->auxbuf)[dhs->bufpos + idx] = character;
}

/* TODO: make this work with forking
duk_ret_t duk_server_add_cookie(duk_context *ctx)
{
    DHS *dhs;
    const char *cookie = NULL;

    duk_push_this(ctx);
    duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("dhs"));
    dhs=duk_get_pointer(ctx, -1);
    duk_pop_2(ctx);

    if(duk_is_string(ctx, 0))
    {
        cookie = duk_rp_utf8_string(ctx, 0);
        evhtp_headers_add_header(dhs->req->headers_out, evhtp_header_new("Set-Cookie", cookie, 0, 1));
    }
    else if (duk_is_array(ctx, 0))
    {
        duk_uarridx_t i = 0, len=(duk_uarridx_t) duk_get_length(ctx, 0);
        for(; i<len; i++)
        {
            duk_get_prop_index(ctx, 0, i);
            cookie = REQUIRE_UTF8(ctx, -1, "req.addCookie requires a String or array of Strings (cookie values)");
            evhtp_headers_add_header(dhs->req->headers_out, evhtp_header_new("Set-Cookie", cookie, 0, 1));
            duk_pop(ctx);
        }
    }
    else
        RP_THROW(ctx, "req.addCookie requires a String (cookie value)");
    return 0;
}

duk_ret_t duk_server_add_header(duk_context *ctx)
{
    DHS *dhs;

    duk_push_this(ctx);\
    duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("dhs"));\
    dhs=duk_get_pointer(ctx, -1);\
    duk_pop_2(ctx);\

    if(duk_is_string(ctx, 0))
    {
        const char *key = duk_rp_utf8_string(ctx, 0);
        const char *val = REQUIRE_UTF8(ctx, 1, "req.addHeader - second argument must be a string");
        evhtp_headers_add_header(dhs->req->headers_out, evhtp_header_new(key, val, 1, 1));
    }
    else if (duk_is_object(ctx, 0) && !duk_is_array(ctx, 0) && !duk_is_function(ctx, 0) )
    {
        const char *key, *val;
        duk_enum(ctx, 0, DUK_ENUM_OWN_PROPERTIES_ONLY);
        while(duk_next(ctx, -1, 1))
        {
            key = duk_rp_utf8_string(ctx, -2);
            if (duk_is_array(ctx, -1))
            {
                duk_uarridx_t i = 0, len=(duk_uarridx_t) duk_get_length(ctx, -1);
                for(; i<len; i++)
                {
                    duk_get_prop_index(ctx, -1, i);
                    val = REQUIRE_UTF8(ctx, -1, "req.addHeader(object) requires values that are a String or array of Strings");
                    evhtp_headers_add_header(dhs->req->headers_out, evhtp_header_new(key, val, 1, 1));
                    duk_pop(ctx);
                }
            }
            else
            {
                val = REQUIRE_UTF8(ctx, -1, "req.addHeader(object) requires values that are a String or array of Strings");
                evhtp_headers_add_header(dhs->req->headers_out, evhtp_header_new(key, val, 1, 1));
            }
            duk_pop_2(ctx);
        }
        duk_pop(ctx);
    }
    else
        RP_THROW(ctx, "req.addHeader requires a String or Object as its first argument");

    return 0;
}
*/

static void sendws(DHS *dhs);

/* in case of websockets, the dhs may have disappeared
   when http_callback returns.  We'll create a new one
   here as necessary for use in printf, put, wsSend, etc.  */
static DHS *get_dhs(duk_context *ctx)
{
    DHS *dhs=NULL;
    int thrno;

    // this is getting messy.  But for now, if defer, return defer_dhs
    duk_push_this(ctx);
    if (!duk_is_undefined(ctx, -1))
    {
        if(duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("defer_dhs")) )
        {
            dhs = (DHS *) duk_get_pointer(ctx, -1);
            duk_pop_2(ctx); //this, defer_dhs
            return dhs;
        }
        duk_pop(ctx); //undef
    }
    duk_pop(ctx); //this

    duk_get_global_string(ctx, DUK_HIDDEN_SYMBOL("dhs"));
    dhs=duk_get_pointer(ctx, -1);
    duk_pop(ctx);

    if(dhs)
        return dhs;

    dhs=new_dhs(ctx, -1);
    dhs->freeme=1;
    duk_push_this(ctx);
    if (duk_is_undefined(ctx, -1))
        RP_THROW(ctx, "server websockets- reference to req is no longer valid");
    if(!duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("evreq")))
        fprintf(stderr, "FIXME: evreq not found\n");
    else
        dhs->req = duk_get_pointer(ctx, -1);

    duk_pop_2(ctx);

    duk_get_global_string(ctx, "rampart");
    duk_get_prop_string(ctx, -1, "thread_id");
    thrno = duk_get_int(ctx, -1);
    duk_pop_2(ctx);

    dhs->threadno = thrno;

    /* the one we will use for now */
    duk_push_pointer(ctx, (void*)dhs);
    duk_put_global_string(ctx, DUK_HIDDEN_SYMBOL("dhs"));

    /* the one we need to free eventually */
    duk_push_pointer(ctx, (void*)dhs);
    duk_put_global_string(ctx, DUK_HIDDEN_SYMBOL("fdhs"));

    return dhs;
}

static DHS *free_dhs(DHS *dhs)
{
    duk_context *ctx = dhs->ctx;
    if(dhs->freeme)
    {
        if(dhs->auxbuf)
            free(dhs->auxbuf);
        free(dhs);
        dhs=NULL;
    }
    duk_push_pointer(ctx, (void*)NULL);
    duk_put_global_string(ctx, DUK_HIDDEN_SYMBOL("dhs"));

    duk_push_pointer(ctx, (void*)NULL);
    duk_put_global_string(ctx, DUK_HIDDEN_SYMBOL("fdhs"));
    return dhs;
}

/*
    save the callback for disconnect in stash
    indexed by the connection.

    the disconnect callback runs function then
    removes it from stash of callbacks.

*/

#define DISCB struct rp_ws_disconnect_s
DISCB {
    duk_context *ctx;
    uint32_t ws_id;
};

static int getfunction(DHS *dhs);
static int run_begin_end_func(DHS *dhs_func, duk_idx_t req_idx, int has_content, int wrap_type);
evhtp_hook ws_dis_cb(evhtp_connection_t * conn, short events, void * arg)
{
    DISCB *info = (DISCB*)arg;
    duk_context *ctx = info->ctx;
    double ws_id = (double)info->ws_id;

    /* Drop the hook before freeing info: the connection survives this
       callback, and a second event would re-enter with freed info. */
    if(conn)
        evhtp_connection_unset_hook(conn, evhtp_hook_on_event);
    free(info);
    duk_push_global_stash(ctx);

    if(duk_get_prop_string(ctx, -1, "wsdis"))
    {
        duk_push_number(ctx, ws_id);
        // [ global_stash, {wsdis}, ws_id ]
        if (duk_get_prop(ctx, -2))
        {
            // [ global_stash, {wsdis}, cbfunc() ]
            if (duk_pcall(ctx, 0))
            {
                const char *errmsg = rp_push_error(ctx, -1, "error in wsOnDisconnect callback:", rp_print_error_lines);
                printerr("%s", errmsg);
                duk_pop(ctx);
            }
            // [ global_stash, {wsdis}, ret/err ]
            duk_pop(ctx);//return value or err
            // [ global_stash, {wsdis} ]
            // remove the callback
            duk_push_number(ctx, ws_id);
            duk_del_prop(ctx, -2);
            // [ global_stash, {wsdis} ]
        } else {
            // [ global_stash, {wsdis}, undefined ]
            duk_pop(ctx);
        }
    }
    duk_pop_2(ctx); //global stash and undefined/{wsdis}

    if(dhs_endfuncs)
    {
        DHS *dhs_endfunc = dhs_endfuncs[thread_local_server_thread_num];
        duk_idx_t top = duk_get_top(ctx);

        dhs_endfunc->ctx = ctx;

        if(duk_get_global_string(ctx, DUK_HIDDEN_SYMBOL("wsreq")))
        {
            duk_push_number(ctx, ws_id);
            if(duk_get_prop(ctx, -2))
            {
                duk_push_object(ctx);
                duk_put_prop_string(ctx, -2, "reply");

                // this has been removed, put it back for getfunction
                duk_get_global_string(ctx, DUK_HIDDEN_SYMBOL("thread_funcstash")); //this should be at index 0;
                duk_insert(ctx, 0);

                if(!getfunction(dhs_endfunc))
                    fprintf(stderr, "internal error finding endFunc at %s %d\n",  __FILE__,__LINE__);
                else
                {
                    duk_pull(ctx, -2);
                    /* execute function "myfunc(req);" */
                    if (duk_pcall(ctx, 1))
                    {   //error in myfunc()
                        char msg[32];
                        sprintf(msg, "error in endFunc:\n");
                        const char *errmsg = rp_push_error(ctx, -1, msg, 0);
                        printerr("%s\n", errmsg);
                    };
                }
                //in websockets end - ignore return value
            }
        }
        duk_set_top(ctx, top);
    }

    /* null out req */
    if(!duk_get_global_string(ctx, DUK_HIDDEN_SYMBOL("wsreq")))
    {
        duk_pop(ctx);
        return 0;
    }

    // get saved request object
    duk_push_number(ctx, ws_id);
    if(duk_get_prop(ctx, -2))
    {
        /* other references might exist, so replace evhtp req with null */
        duk_push_pointer(ctx,(void*)NULL);
        duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("evreq"));
    }

    /* get rid of this reference */
    duk_push_number(ctx, ws_id);
    duk_del_prop(ctx, -2);
    RP_EMPTY_STACK(ctx);

    return 0;
}


duk_ret_t duk_server_ws_set_disconnect(duk_context *ctx)
{
    evhtp_request_t *req;

    if(!duk_is_function(ctx, 0))
        RP_THROW(ctx, "wsOnDisconnect argument must be a function");

    duk_push_this(ctx);
    if (duk_is_undefined(ctx, -1))
        RP_THROW(ctx, "server req.wsOnDisconnect- reference to req is no longer valid");
    duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("evreq"));
    req = (evhtp_request_t *)duk_get_pointer(ctx, -1);
    duk_pop_2(ctx);

    if(!req)
        return 0;

    duk_push_global_stash(ctx);

    if(!duk_get_prop_string(ctx, -1, "wsdis"))
    {
        duk_pop(ctx);
        duk_push_object(ctx);
    }

    duk_push_number(ctx, (double)req->ws_id);
    duk_dup(ctx, -1);
    /* only set it once */
    if(duk_has_prop(ctx, -3))
        return 0;

    duk_pull(ctx,0);
    duk_put_prop(ctx, -3);

    duk_put_prop_string(ctx, -2, "wsdis");

    return 0;
}


duk_ret_t duk_server_ws_end(duk_context *ctx)
{
    evhtp_request_t *req;
    DHS *dhs;
    int disconnect_timing = EVHTP_DISCONNECT_DEFER;

    if(duk_get_boolean_default(ctx, 0, 0))
    {
        disconnect_timing = EVHTP_DISCONNECT_IMMEDIATE;
    }

    duk_get_global_string(ctx, DUK_HIDDEN_SYMBOL("dhs"));
    dhs=duk_get_pointer(ctx, -1);
    duk_pop(ctx);
    if(dhs)
        dhs->req=NULL;

    duk_push_this(ctx);
    if (duk_is_undefined(ctx, -1))
        RP_THROW(ctx, "server req.wsEnd- reference to req is no longer valid");
    duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("evreq"));
    req = (evhtp_request_t *)duk_get_pointer(ctx, -1);
    duk_pop_2(ctx);

    if(!req)
        return 0;

    evhtp_ws_disconnect(req, disconnect_timing);

    duk_push_this(ctx);
    duk_push_pointer(ctx, (void*)NULL);
    duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("evreq"));
    return 0;
}

duk_ret_t duk_server_ws_send(duk_context *ctx)
{
    DHS newdhs={0}, *dhs = (DHS*)&newdhs;

    dhs->ctx=ctx;

    duk_push_this(ctx);
    duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("evreq"));
    dhs->req=duk_get_pointer(ctx, -1);
    duk_pop_2(ctx);

    if(!dhs->req)
    {
        duk_push_false(ctx);
        return 1;
    }
    sendws(dhs);

    //dhs = free_dhs(dhs);
    duk_push_true(ctx);
    return 1;
}

duk_ret_t duk_server_printf(duk_context *ctx)
{
    DHS *dhs = get_dhs(ctx);
    size_t size;

    /* one pass: a separate measuring pass can differ from the write (%aJ, a
       toJSON or a getter).  Output only counts once formatting succeeds. */
    size = rp_printf(rp_out_aux, (char*)dhs, (size_t)-1, ctx, 0, NULL);
    dhs->bufpos += size;

    duk_push_int(ctx, (int) size);
    return 1;
}

duk_ret_t duk_server_put(duk_context *ctx)
{
    DHS *dhs = get_dhs(ctx);
    size_t size;
    duk_size_t dsz;
    const char *s;

    s = REQUIRE_STR_OR_BUF(ctx, 0, &dsz, "req.put requires a string or buffer");
    size = (size_t)dsz; // probably the same type, but IDK

    checkauxsize(dhs, size);
    memcpy(dhs->auxbuf + dhs->bufpos, s, size);
    dhs->bufpos += size;
    duk_push_int(ctx, (int) size);

    return 1;
}

duk_ret_t duk_server_getbuffer(duk_context *ctx)
{
    DHS *dhs = get_dhs(ctx);
    void *buf;

    buf = duk_push_fixed_buffer(ctx, dhs->bufpos);
    memcpy(buf, dhs->auxbuf, dhs->bufpos);

    return 1;
}

duk_ret_t duk_server_rewind(duk_context *ctx)
{
    DHS *dhs = get_dhs(ctx);
    int position = REQUIRE_INT(ctx, 0, "req.rewind requires a number greater than 0 as its argument");

    if(position<0)
        position = dhs->bufpos + position;

    if( position <= dhs->bufpos)
            dhs->bufpos=position;
    else
        RP_THROW(
            ctx,
            "req.rewind - cannot set a position past the end of buffer (requested position:%d > current position:%d)\n",
            position, (int) dhs->bufpos
        );
    return 0;
}

duk_ret_t duk_server_getpos(duk_context *ctx)
{
    DHS *dhs = get_dhs(ctx);

    duk_push_number(ctx, (double)dhs->bufpos);

    return 1;
}

duk_ret_t duk_server_getmime(duk_context *ctx)
{
    const char *ext = REQUIRE_STRING(ctx, 0, "req.getMime - parameter must be a string (filename extension)");
    RP_MTYPES m;
    RP_MTYPES *mres, *m_p = &m;

    m.ext = ext;
    /* look for proper mime type listed in mime.h */
    mres = bsearch(m_p, allmimes, n_allmimes, sizeof(RP_MTYPES), compare_mtypes);
    if (mres)
        duk_push_string(ctx, mres->mime);
    else
        return 0;
    return 1;
}


/* update request vars for ws connection */
static int update_req_vars(DHS *dhs, int gotbuf)
{
    int ret=0;
    double d=0;
    duk_context *ctx = dhs->ctx;

    if(!gotbuf)
    {
        duk_size_t bsz;
        void *buf=NULL;

        bsz = (duk_size_t)evbuffer_get_length(dhs->req->buffer_in);
        if(bsz)
        {
            buf=evbuffer_pullup(dhs->req->buffer_in,-1); /* make contiguous and return pointer */
            duk_push_external_buffer(ctx);
            duk_config_buffer(ctx,-1,buf,bsz); /* add reference to buf for js buffer */
        }
        else
        {
            (void) duk_push_fixed_buffer(ctx, 0);
            ret=-1;//signal no post data at all.
        }
        duk_put_prop_string(ctx, -2, "body");

        if( dhs->req->ws_opcode == OP_BIN)
            duk_push_true(ctx);
        else
            duk_push_false(ctx);
    }
    else
    {
        /* this is our first connection, set the callback */
        evhtp_connection_t *conn;
        DISCB *info=NULL;
        conn = evhtp_request_get_connection(dhs->req);

        REMALLOC(info, sizeof(DISCB));
        info->ctx = ctx;
        info->ws_id = dhs->req->ws_id;

        evhtp_connection_set_hook(conn, evhtp_hook_on_event, (evhtp_hook)ws_dis_cb, (void*)info);
        duk_push_false(ctx);
    }
    // from true/false push above
    duk_put_prop_string(ctx, -2, "wsIsBin");

    duk_get_prop_string(ctx, -1, "count");
    if(duk_is_number(ctx, -1))
        d = duk_get_number(ctx, -1) + 1;
    duk_pop(ctx);
    duk_push_number(ctx, d);
    duk_put_prop_string(ctx, -2, "count");

    duk_push_number(ctx, (double) dhs->req->ws_id);
    duk_put_prop_string(ctx, -2, "websocketId");


    return ret;
}

/* copy request vars from evhtp to duktape */

static int push_req_vars(DHS *dhs)
{
    duk_context *ctx = dhs->ctx;
    evhtp_path_t *path = dhs->req->uri->path;
    evhtp_authority_t *auth = dhs->req->uri->authority;
    int method = evhtp_request_get_method(dhs->req);
    const char * method_raw = evhtp_request_get_method_raw(dhs->req);
    evhtp_connection_t *conn = evhtp_request_get_connection(dhs->req);
    void *sa = (void *)conn->saddr;
    evhtp_uri_t *uri=dhs->req->uri;
    char address[INET6_ADDRSTRLEN], *q;
    const char *host;
    const char *ct;
    duk_size_t bsz;
    void *buf=NULL;
    int ret=0;

    duk_push_c_function(ctx, duk_server_printf, DUK_VARARGS);
    duk_put_prop_string(ctx, -2, "printf");
    duk_push_c_function(ctx, duk_server_put, 1);
    duk_put_prop_string(ctx, -2, "put");
    duk_push_c_function(ctx, duk_server_getpos, 0);
    duk_put_prop_string(ctx, -2, "getpos");
    duk_push_c_function(ctx, duk_server_rewind, 1);
    duk_put_prop_string(ctx, -2, "rewind");
    duk_push_c_function(ctx, duk_server_getbuffer, 0);
    duk_put_prop_string(ctx, -2, "getBuffer");
    duk_push_c_function(ctx, duk_server_getmime, 1);
    duk_put_prop_string(ctx, -2, "getMime");

    if(dhs->req->cb_has_websock)
    {
        //duk_push_pointer(ctx, (void*) (dhs->req));
        //duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("req"));
        duk_push_c_function(ctx, duk_server_ws_send,1);
        duk_put_prop_string(ctx, -2, "wsSend");
        duk_push_c_function(ctx, duk_server_ws_end,1);
        duk_put_prop_string(ctx, -2, "wsEnd");
        duk_push_c_function(ctx, duk_server_ws_set_disconnect,1);
        duk_put_prop_string(ctx, -2, "wsOnDisconnect");
    }

    if(!duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("evreq")))
    {
        duk_pop(ctx);
        duk_push_pointer(ctx, (void*) dhs->req);
        duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("evreq"));
    }
    /*
    duk_push_c_function(ctx, duk_server_add_header, 2);
    duk_put_prop_string(ctx, -2, "addHeader");
    duk_push_c_function(ctx, duk_server_add_cookie, 1);
    duk_put_prop_string(ctx, -2, "addCookie");
    */

    /* aux is the local filesystem path for directory listing */
    /* or the error message set to 404 if developer_mode == 0 */
    if(dhs->aux)
    {
        if( strlen(dhs->aux) > 2 && !strncmp(dhs->aux,"500",3))
        {
            putval("errMsg", (const char *) (dhs->aux)+3);
        }
        else
            putval("fsPath",(const char *) dhs->aux);
    }

    /* get ip address */
    sa_to_string(sa, address, sizeof(address));
    putval("ip", address);

    /* and port */
    duk_push_int(ctx, (int)ntohs(((struct sockaddr_in *)sa)->sin_port));
    duk_put_prop_string(ctx, -2, "port");

    /*method */
    if (method >= 16)
        method = 16;
    putval("method", method_strmap[method]);

    putval("methodRaw", method_raw);

    /* path info */
    duk_push_object(ctx);

    if( !(host=evhtp_kv_find(dhs->req->headers_in,"Host")) )
        host="localhost";

    putval("file", path->file);

    putval("path", path->full);
    putval("base", path->path);
    /* Getting scheme from request:
       this is likely for proxy server stuff (but might be for
       the request part of the library???)
       which probably is not currently possible here.
       TODO: find out if so, and how to handle proxy requests.
     printf("scheme=%s\n",scheme_strmap[dhs->req->uri->scheme]);
    */
    putval("scheme",scheme);
    putval("host", host);
    if(uri->query_raw && strlen((char*)uri->query_raw))
        duk_push_sprintf(ctx,"%s%s%s?%s",scheme,host,path->full,uri->query_raw);
    else
        duk_push_sprintf(ctx,"%s%s%s",scheme,host,path->full);
    duk_put_prop_string(ctx,-2,"url");

    duk_put_prop_string(ctx, -2, "path");

    /*  Auth */
    if( auth->username || auth->password || auth->hostname)
    {
        duk_push_object(ctx);
        putval("user", auth->username);
        putval("pass", auth->password);
        putval("hostname", auth->hostname);
        duk_push_int(ctx, (duk_int_t)auth->port);
        duk_put_prop_string(ctx, -2, "port");
        duk_put_prop_string(ctx, -2, "authority");
    }

    /* fragment -- portion after # */
    putval("fragment", (char *)uri->fragment);

    /* query string *
     ****** now handled with duk_rp_querystring2object() ********
    duk_push_object(ctx);
    evhtp_kvs_for_each(uri->query, putkvs, ctx);
    duk_put_prop_string(ctx, -2, "query");
    */
    duk_rp_querystring2object(ctx, (char *)uri->query_raw);
    duk_put_prop_string(ctx, -2, "query");

    bsz = (duk_size_t)evbuffer_get_length(dhs->req->buffer_in);
    if(bsz)
    {
        buf=evbuffer_pullup(dhs->req->buffer_in,-1); /* make contiguous and return pointer */
    }

    q = (char *)uri->query_raw;
    if (!q) q="";
    putval("query_raw", q);

    /*  headers */
    duk_push_object(ctx);
    evhtp_headers_for_each(dhs->req->headers_in, putheaders, ctx);
    /* leave headers here to examine below */

    /* examine headers for cookies */
    if(duk_get_prop_string(ctx, -1, "Cookie"))
    {
        /* default "" : a non-string here would otherwise be a NULL deref */
        const char *c=duk_get_string_default(ctx,-1,""), *cend=c,*k=NULL,*v=NULL;
        int klen=0,vlen=0,inval=0;

        duk_pop(ctx);

        duk_push_object(ctx);
        while(*cend)
        {
            cend++;
            switch(*cend)
            {
                case '=':
                    if(inval)
                        continue;
                    k=c;
                    klen=cend-c;
                    c=cend+1;
                    inval=1;
                    break;
                case ';':
                case '\0':
                    v=c;
                    vlen=cend-c;
                    if(*cend)
                        c=cend+1;
                    while(isspace(*c)) c++;
                    inval=0;
                    break;
            }
            if(v && k)
            {
                char *vdec=duk_rp_url_decode((char*)v, &vlen);
                duk_push_lstring(ctx,vdec,vlen);
                duk_put_prop_lstring(ctx,-2,k,klen);
                free(vdec);
                v=k=NULL;
            }

        }
        duk_put_prop_string(ctx,-3,"cookies");
    }
    else
    {
        duk_pop(ctx);
        duk_push_object(ctx);
        duk_put_prop_string(ctx,-3,"cookies");
    }
    /* examine headers for content-type */
    if(duk_get_prop_string(ctx, -1, "Content-Type"))
    {
        ct=duk_get_string_default(ctx,-1,"");
        duk_pop(ctx);
        /* done with headers, move off stack into req. */
        duk_put_prop_string(ctx, -2, "headers");
        if(bsz && strncmp("multipart/form-data;",ct,20)==0)
        {
            char *bound=(char*)ct+20;

            if (isspace(*bound)) bound++;
            if (strncmp("boundary=",bound,9)==0)
            {
                bound+=9;
                duk_push_object(ctx);
                duk_push_string(ctx,"multipart/form-data");
                duk_put_prop_string(ctx, -2, "Content-Type");
                duk_push_array(ctx);
                push_multipart(ctx,bound,buf,bsz);
                duk_put_prop_string(ctx,-2,"content");
                duk_put_prop_string(ctx,-2,"postData");
                ret=1; // we have an external buffer
            }
        } else
        if(strncmp("application/json",ct,16)==0)
        {
            //duk_push_array(ctx);
            duk_push_object(ctx);
            duk_push_string(ctx, "application/json");
            duk_put_prop_string(ctx, -2, "Content-Type");
            duk_get_global_string(ctx, "JSON");
            duk_get_prop_string(ctx, -1, "parse");
            duk_remove(ctx,-2);
            //duk_get_prop_string(ctx, -3, "body");
            duk_push_external_buffer(ctx);
            duk_config_buffer(ctx,-1,buf,bsz); /* add reference to buf for js buffer */
            //if (!duk_is_undefined(ctx,-1))//why would this be undefined.  Think about why you did this and remove if no good reason.
            //{
                duk_buffer_to_string(ctx, -1);
                if(duk_pcall(ctx,1) != 0)
                {
                    duk_push_object(ctx);
                    duk_safe_to_string(ctx,-2);
                    duk_pull(ctx,-2);
                    duk_put_prop_string(ctx,-2,"error parsing JSON content");
                }
                duk_put_prop_string(ctx,-2,"content");
                //duk_put_prop_index(ctx,-2,0);
                //duk_put_prop_string(ctx,-2,"postData");
            //}
            //else
            //    duk_pop_2(ctx); /*parse() and undefined */

            duk_put_prop_string(ctx,-2,"postData");

        } else
        if(strncmp("application/x-www-form-urlencoded",ct,33)==0)
        {
            char *s;
            duk_push_object(ctx);
            duk_push_string(ctx, "application/x-www-form-urlencoded");
            duk_put_prop_string(ctx, -2, "Content-Type");
            //duk_get_prop_string(ctx, -2, "body");
            duk_push_external_buffer(ctx);
            duk_config_buffer(ctx,-1,buf,bsz); /* add reference to buf for js buffer */
            duk_buffer_to_string(ctx,-1);
            s=(char *)duk_get_string(ctx,-1);
            duk_rp_querystring2object(ctx, s);
            duk_put_prop_string(ctx, -3, "content");
            duk_pop(ctx);
            duk_put_prop_string(ctx, -2, "postData");
        }
        else
        /* unknown type -- report type and reference body as content */
        {
            duk_push_object(ctx);
            duk_push_string(ctx, ct);
            duk_put_prop_string(ctx, -2, "Content-Type");
            //duk_get_prop_string(ctx, -2, "body");
            duk_push_external_buffer(ctx);
            duk_config_buffer(ctx,-1,buf,bsz); /* add reference to buf for js buffer */
            duk_put_prop_string(ctx, -2, "content");
            duk_put_prop_string(ctx, -2, "postData");
            ret=1;
        }
    }
    else
    {
        duk_pop(ctx);
        duk_push_object(ctx);
        duk_push_string(ctx, "");
        duk_put_prop_string(ctx, -2, "Content-Type");
        duk_put_prop_string(ctx, -3, "postData");
        // This is still on the stack in the 'else' case.
        // In if(getpropstring("content-type")) above. 'headers' is alredy put in object higher.
        duk_put_prop_string(ctx, -2, "headers");
    }

    flatten_vars(ctx);
    duk_put_prop_string(ctx, -2, "params");

    /* we want body at the end for easy viewing if converted to json*/
    if(bsz)
    {
        duk_push_external_buffer(ctx);
        duk_config_buffer(ctx,-1,buf,bsz); /* add reference to buf for js buffer */
    }
    else
    {
        (void) duk_push_fixed_buffer(ctx, 0);
        ret=-1;//signal no post data at all.
    }
    duk_put_prop_string(ctx, -2, "body");

    return ret;
}
char msg500[] = "<html><head><title>500 Internal Server Error</title></head><body><h1>Internal Server Error</h1><p><pre>%s</pre></p></body></html>";

static void http_callback(evhtp_request_t *req, void *arg);

#define WS_NF_URL_LIMIT 200
static void send404(evhtp_request_t *req)
{
    if(req->websock)
    {
        char msg[256], *p=req->uri->path->full;
        if(strlen(p) > WS_NF_URL_LIMIT)
            snprintf(msg, WS_NF_URL_LIMIT + 55, "websocket end point '%.*s...' not found", WS_NF_URL_LIMIT, p);
        else
            snprintf(msg, WS_NF_URL_LIMIT + 55, "websocket end point '%s' not found", p);
        evbuffer_add(req->buffer_out, msg, strlen(msg));
        evhtp_ws_add_header(req->buffer_out, OP_TEXT);
        evhtp_send_reply_body(req, req->buffer_out);
        evhtp_ws_disconnect(req, EVHTP_DISCONNECT_DEFER);    
        writelog(req, 404);
        return;
    }
    if (dhs404 && !thread_local_in_err_handler)
    {
        dhs404->skip_wrap=1;
        thread_local_in_err_handler++;
        http_callback(req, (void *) dhs404);
        thread_local_in_err_handler--;
        return;
    }
    evhtp_headers_add_header(req->headers_out, evhtp_header_new("Content-Type", "text/html", 0, 0));
    char msg[] = "<html><head><title>404 Not Found</title></head><body><h1>Not Found</h1><p>The requested URL was not found on this server.</p></body></html>";
    evbuffer_add(req->buffer_out, msg, strlen(msg));
    sendresp(req, EVHTP_RES_NOTFOUND, 0);
}

static void send400(evhtp_request_t *req)
{
    evhtp_headers_add_header(req->headers_out, evhtp_header_new("Content-Type", "text/html", 0, 0));
    char msg[] = "<html><head><title>400 Bad Request</title></head><body><h1>Bad Request</h1><p>The Requested URL is invalid.</p></body></html>";
    evbuffer_add(req->buffer_out, msg, strlen(msg));
    sendresp(req, 400, 0);
}

static void send500(evhtp_request_t *req, char *msg)
{
    if(developer_mode)
    {
        evhtp_headers_add_header(req->headers_out, evhtp_header_new("Content-Type", "text/html", 0, 0));
        evbuffer_add_printf(req->buffer_out, msg500, msg);
        sendresp(req, 500, 0);
    }
    else if(thread_local_in_err_handler)
    {
        /* the error handler itself failed: answer plainly rather than
           calling it again */
        evhtp_headers_add_header(req->headers_out, evhtp_header_new("Content-Type", "text/html", 0, 0));
        evbuffer_add_printf(req->buffer_out, "%s",
            "<html><head><title>500 Internal Server Error</title></head>"
            "<body><h1>Internal Server Error</h1></body></html>");
        sendresp(req, 500, 0);
    }
    else if(dhs404)
    {
        char *s=NULL;
        DHS newdhs;

        newdhs.func_idx = dhs404->func_idx;
        newdhs.timeout  = dhs404->timeout;
        newdhs.pathlen  = dhs404->pathlen;
        newdhs.module   = dhs404->module;

        REMALLOC(s, strlen(msg)+4);
        strcpy(s, "500");
        strcat(s, msg);
        newdhs.aux=s;
        newdhs.skip_wrap=1;
        thread_local_in_err_handler++;
        http_callback(req, &newdhs);
        thread_local_in_err_handler--;
        free(s);
        dhs404->aux=NULL;
    }
    else
        send404(req);
}
static void send403(evhtp_request_t *req)
{
    evhtp_headers_add_header(req->headers_out, evhtp_header_new("Content-Type", "text/html", 0, 0));
    char msg[] = "<html><head><title>403 Forbidden</title></head><body><h1>Forbidden</h1><p>The requested URL is Forbidden.</p></body></html>";
    evbuffer_add(req->buffer_out, msg, strlen(msg));
    sendresp(req, 403, 0);
}

static void dirlist(evhtp_request_t *req, char *fn)
{
    if (!dhs_dirlist)
    {
        send403(req);
        return;
    }

    DHS newdhs;

    newdhs.func_idx = dhs_dirlist->func_idx;
    newdhs.timeout  = dhs_dirlist->timeout;
    newdhs.pathlen  = dhs_dirlist->pathlen;
    newdhs.module   = dhs_dirlist->module;
    newdhs.aux = (void *)fn;
    http_callback(req, (void *) &newdhs);
}

/* free the data after evbuffer is done with it, but check that it hasn't
   been freed already */
static void refcb(const void *data, size_t datalen, void *val)
{
    duk_context *ctx = (duk_context *)val;

    // check if the entire stack was already freed and replaced in redo_ctx
    if (ctx == server_thread[thread_local_server_thread_num]->ctx)
        duk_free(ctx, (void *)data);
}

/* sendfile threshold (bytes). Initialised once in duk_open_module from
   RAMPART_SENDFILE_THRESHOLD env var if present, otherwise 32 KB. */
static int sendfile_threshold = 32 * 1024;

static int rp_evbuffer_add_file(evhtp_request_t *req, int fd, ev_off_t offset, ev_off_t length)
{
    struct evbuffer *outbuf = req->buffer_out;

    /* Non-SSL + body >= sendfile_threshold: mark outbuf as fd-bound so
       libevent installs the chain with EVBUFFER_SENDFILE → zero-copy
       sendfile(2) at write time. Works on Linux/FreeBSD/macOS via
       libevent's per-OS sendfile dispatch; on no-sendfile platforms
       libevent gracefully falls back to mmap-materialise.
       TCP_NODELAY (set via EVHTP_FLAG_ENABLE_NODELAY at htp create
       time) defeats the Nagle/delayed-ACK interaction that would
       otherwise make small-body sendfile pay a 40 ms stall — evhtp
       emits [headers chain][file chain] and libevent's writev stops
       at the sendfile chain (buffer.c:2449), so headers go out in one
       syscall and the body in a second after the next epoll cycle.
       Below sendfile_threshold the two-syscall cost still loses to
       read+memcpy's single writev. Crossover is hardware-dependent —
       N ≈ c_sys / c_mem (extra-syscall fixed cost / memcpy per-byte
       cost) — and grows on newer CPUs because memcpy throughput has
       improved faster than syscall throughput. 32 KB shipped as a
       defensible compromise across hardware generations. Override
       with RAMPART_SENDFILE_THRESHOLD env var (bytes) for per-host
       tuning; read once at module load. See benchmarks.md §1.1. */
    /* length is a byte count (not an end offset) */
    if (length < 0)
    {
        close(fd);
        return -1;
    }

    if (req->conn->ssl == NULL && length >= sendfile_threshold) {
        evbuffer_set_flags(outbuf, EVBUFFER_FLAG_DRAINS_TO_FD);
        return evbuffer_add_file(outbuf, fd, offset, length);
    }

    /* Small body or SSL: read+memcpy. Above 5 MB hand to libevent
       regardless (avoids putting gigabytes in memory). The 5 MB cutoff
       is unreachable on the non-SSL path since SENDFILE_THRESHOLD is
       smaller; it applies only to the SSL path. */
    if (length > 5242880)
        return evbuffer_add_file(outbuf, fd, offset, length);

    {
        size_t off = 0;
        ssize_t nbytes = 0;
        char *buf = NULL;
        if (offset)
        {
            if (lseek(fd, offset, SEEK_SET) == -1)
            {
                close(fd);
                return -1;
            }
        }

        REMALLOC(buf, length ? length : 1);

        while (off < (size_t)length)
        {
            nbytes = read(fd, buf + off, (size_t)length - off);
            if (nbytes == -1 && errno == EINTR)
                continue;
            if (nbytes <= 0)
                break;
            off += (size_t)nbytes;
        }
        close(fd);
        if (nbytes == -1) {
            free(buf);
            return -1;
        }
        /* file shrank under us: pad rather than send stale heap bytes */
        if (off < (size_t)length)
            memset(buf + off, 0, (size_t)length - off);
        /* Hand buf to libevent as a referenced chain instead of
           evbuffer_add (which would memcpy length bytes into a fresh
           evbuffer chain). frefcb frees buf when the chain drains.
           This saves one length-sized memcpy on every SSL response
           (the encrypt-and-send path can read directly from buf).
           A historical comment claimed "no difference in speed"
           between add and add_reference here; that observation
           predated the libevhtp pullup workaround being understood —
           when pullup was unconditional, the body was always copied
           anyway and upstream copies were free. With pullup now
           conditional (libevhtp_ws/evhtp.c htp__create_reply_), large
           SSL bodies are never copied during reply build, so saving
           this one matters. */
        evbuffer_add_reference(outbuf, buf, (size_t)length, frefcb, NULL);
    }
    return 0;
}

/* wrap function */
static void clean_reqobj(duk_context *ctx, int has_content, int keepreq);
static evhtp_res obj_to_buffer(DHS *dhs);
static int getmod(DHS *dhs);

#define WRAP_TYPE_BEGIN 0
#define WRAP_TYPE_END   1

static const char *wrap_type_str[] = {
    "begin",
    "end"
};

#define WRAP_RET_CONTINUE 0
#define WRAP_RET_SENTCONT 1
#define WRAP_RET_HAVECONT 2
// run wrap func, return one of above.
static int run_begin_end_func(DHS *dhs_func, duk_idx_t req_idx, int has_content, int wrap_type)
{
    duk_context *ctx = dhs_func->ctx;
    evhtp_request_t *req = dhs_func->req;
    int eno, ret = WRAP_RET_CONTINUE;

    req_idx = duk_normalize_index(ctx, req_idx);
    if(!getfunction(dhs_func))
        fprintf(stderr, "internal error finding %sFunc at %s %d\n",wrap_type_str[wrap_type],  __FILE__,__LINE__);
    else
    {
        duk_dup(ctx, req_idx); //duplicate req
        /* execute function "myfunc(req);" */
        if ((eno = duk_pcall(ctx, 1)))
        {   //error in myfunc()
            evhtp_headers_add_header(req->headers_out, evhtp_header_new("Content-Type", "text/html", 0, 0));

            char msg[32];
            sprintf(msg, "error in %sFunc:\n", wrap_type_str[wrap_type]);
            const char *errmsg = rp_push_error(ctx, -1, msg, 0);
            printerr("%s\n", errmsg);

            send500(req, (char*)duk_safe_to_string(ctx, -1));
            clean_reqobj(ctx, has_content, req->cb_has_websock);
        }
        else
        {
            //return value on top of stack
            if (duk_is_boolean(ctx,-1) && !duk_get_boolean(ctx,-1))
            {
                //if false, send 404;
                duk_pop(ctx);
                send404(req);
                return WRAP_RET_SENTCONT;
            }
            else if (duk_is_object(ctx,-1))
            {
                ret = WRAP_RET_HAVECONT;
                // this version adds new obj to top of stack
            }
            else
                duk_pop(ctx);
            // else return WRAP_RET_CONTINUE for true, undefined or whatever else
        }
    }
    return ret;
}


static int compress_level = 1;
static char *_compressibles[] =
{
    "html",
    "css",
    "js",
    "json",
    "xml",
    "txt",
    "text",
    "htm",
    NULL
};

static char **compressibles = _compressibles;
static char *cachedir = ".gzipcache/";

/* Charset appended to "text/" Content-Type for static file serving.
   NULL disables. Set via server.start({defaultCharset: ...}). */
static const char *default_charset = "utf-8";

/* Set the Content-Type header, appending "; charset=<default_charset>"
   when mime is a "text/" type and a charset is configured.  Used for
   both static file serving and dynamic handler responses that return
   {html: ...}, {txt: ...}, {css: ...}, etc. */
static void add_content_type_with_charset(evhtp_request_t *req, const char *mime)
{
    if (default_charset && strncmp(mime, "text/", 5) == 0)
    {
        char buf[256];
        snprintf(buf, sizeof(buf), "%s; charset=%s", mime, default_charset);
        evhtp_headers_add_header(req->headers_out,
            evhtp_header_new("Content-Type", buf, 0, 1));
    }
    else
    {
        evhtp_headers_add_header(req->headers_out,
            evhtp_header_new("Content-Type", mime, 0, 0));
    }
}

/*
    Send a file, whole or partial with range if requested
      haveCT - non-zero if content-type is already set
      filestat - if already called stat, include here, otherwise set to NULL
      sendfile_flags - bitmask: SENDFILE_NO_RANGE_CAP, SENDFILE_NO_ACCEPT_RANGES
*/
#define SENDFILE_NO_RANGE_CAP      0x01
#define SENDFILE_NO_ACCEPT_RANGES  0x02
/* Serve a static file from the SFX-appended zip when fn starts with ":zip:/".
   Returns 1 if the request was handled (status 200/206/404/416/500 sent),
   0 if fn isn't a zip path so the caller should fall through to the disk
   path.  Decompresses to a heap buffer, sets Content-Type via the same
   mime lookup as rp_sendfile, supports HEAD and Range requests on the
   in-memory buffer. */
static int rp_sendfile_zip(evhtp_request_t *req, char *fn, int haveCT, uint16_t sendfile_flags)
{
    if (strncmp(fn, ":zip:/", 6) != 0) return 0;

    const char *zname = fn + 6;
    const rp_zip_entry *e = NULL;
    char idxbuf[PATH_MAX];
    size_t zl = strlen(zname);

    /* Directory-style request (trailing /): bare lookup would only hit a
       0-byte directory marker (created by `zip -r`).  Skip directly to
       index.html / index.htm. */
    if (zl > 0 && zname[zl-1] == '/')
    {
        snprintf(idxbuf, sizeof(idxbuf), "%sindex.html", zname);
        e = rp_zip_resolve(idxbuf);
        if (!e)
        {
            snprintf(idxbuf, sizeof(idxbuf), "%sindex.htm", zname);
            e = rp_zip_resolve(idxbuf);
        }
        if (e) zname = idxbuf;
    }
    else
    {
        e = rp_zip_resolve(zname);
    }

    if (!e) { send404(req); return 1; }

    setdate_header(req, 1);

    /* Same URL may be served compressed or plain depending on the client;
       Vary on Accept-Encoding so caches and CDNs differentiate. */
    evhtp_headers_add_header(req->headers_out, evhtp_header_new("Vary", "Accept-Encoding", 0, 0));

    if (!haveCT)
    {
        const char *mime = "application/octet-stream";
        const char *ext = strrchr(zname, '.');
        if (ext)
        {
            RP_MTYPES m, *mres;
            m.ext = (char *)(ext + 1);
            mres = bsearch(&m, allmimes, n_allmimes, sizeof(RP_MTYPES), compare_mtypes);
            if (mres) mime = mres->mime;
        }
        add_content_type_with_charset(req, mime);
    }

    /* v2 gzip-passthrough: method-8 entry + Accept-Encoding includes gzip
       + no Range request -> ship the zip's raw deflate bytes wrapped in
       18 bytes of gzip framing.  CRC32 and uncompressed size come straight
       from the central directory entry; no decompression required. */
    {
        const char *accept_enc = evhtp_kv_find(req->headers_in, "Accept-Encoding");
        const char *range_hdr  = evhtp_kv_find(req->headers_in, "Range");
        int accepts_gzip = accept_enc && strcasestr(accept_enc, "gzip") != NULL;
        if (e->method == 8 && accepts_gzip && !range_hdr)
        {
            const unsigned char *raw = NULL;
            size_t raw_len = 0;
            if (rp_zip_raw_ptr(e, &raw, &raw_len) == 0)
            {
                evhtp_headers_add_header(req->headers_out,
                    evhtp_header_new("Content-Encoding", "gzip", 0, 0));
                /* Deliberately no Accept-Ranges: byte-range over compressed
                   bytes is opaque to clients. */
                uint64_t total = (uint64_t)raw_len + 18; /* 10 hdr + 8 trailer */
                char slen[64];
                snprintf(slen, sizeof(slen), "%" PRIu64, total);
                evhtp_headers_add_header(req->headers_out,
                    evhtp_header_new("Content-Length", slen, 0, 1));

                if (evhtp_request_get_method(req) == htp_method_HEAD)
                {
                    sendresp(req, 200, 0);
                    return 1;
                }

                /* gzip header: magic, deflate, no flags, mtime=0, xfl=0, OS=Unix */
                static const unsigned char gzhdr[10] = {
                    0x1f, 0x8b, 0x08, 0x00, 0,0,0,0, 0x00, 0x03
                };
                evbuffer_add(req->buffer_out, gzhdr, 10);
                evbuffer_add(req->buffer_out, raw, raw_len);
                unsigned char trailer[8];
                trailer[0] = (unsigned char)(e->crc32        & 0xff);
                trailer[1] = (unsigned char)((e->crc32 >>  8) & 0xff);
                trailer[2] = (unsigned char)((e->crc32 >> 16) & 0xff);
                trailer[3] = (unsigned char)((e->crc32 >> 24) & 0xff);
                trailer[4] = (unsigned char)(e->uncomp_size        & 0xff);
                trailer[5] = (unsigned char)((e->uncomp_size >>  8) & 0xff);
                trailer[6] = (unsigned char)((e->uncomp_size >> 16) & 0xff);
                trailer[7] = (unsigned char)((e->uncomp_size >> 24) & 0xff);
                evbuffer_add(req->buffer_out, trailer, 8);
                sendresp(req, 200, 0);
                return 1;
            }
            /* on raw-ptr failure, fall through to decompress path */
        }
    }

    unsigned char *zbuf = NULL;
    size_t zlen = 0;
    if (rp_zip_read(e, &zbuf, &zlen) != 0)
    {
        sendresp(req, 500, 0);
        return 1;
    }

    /* HEAD: headers + Content-Length, no body. */
    if (evhtp_request_get_method(req) == htp_method_HEAD)
    {
        char slen[64];
        snprintf(slen, sizeof(slen), "%" PRIu64, (uint64_t)zlen);
        evhtp_headers_add_header(req->headers_out, evhtp_header_new("Content-Length", slen, 0, 1));
        free(zbuf);
        sendresp(req, 200, 0);
        return 1;
    }

    /* Range. */
    ev_off_t beg = 0, len = (ev_off_t)zlen;
    int rescode = 200;
    if (!(sendfile_flags & SENDFILE_NO_ACCEPT_RANGES))
        evhtp_headers_add_header(req->headers_out, evhtp_header_new("Accept-Ranges", "bytes", 0, 0));

    const char *range = evhtp_kv_find(req->headers_in, "Range");
    if (range && !strncasecmp("bytes=", range, 6))
    {
        char *eptr;
        ev_off_t bv = (ev_off_t)strtoll(range + 6, &eptr, 10);
        if (eptr != range + 6 && *eptr == '-')
        {
            ev_off_t endval = (ev_off_t)zlen - 1;
            if (bv < 0 || bv >= (ev_off_t)zlen)
            {
                char crng[128];
                snprintf(crng, sizeof(crng), "bytes */%" PRIu64, (uint64_t)zlen);
                evhtp_headers_add_header(req->headers_out, evhtp_header_new("Content-Range", crng, 0, 1));
                evhtp_headers_add_header(req->headers_out, evhtp_header_new("Content-Type", "text/plain", 0, 0));
                free(zbuf);
                sendresp(req, 416, 0);
                return 1;
            }
            eptr++; /* skip '-' */
            if (*eptr != '\0')
            {
                ev_off_t ev = (ev_off_t)strtoll(eptr, NULL, 10);
                if (ev > bv) endval = ev;
            }
            else if (!(sendfile_flags & SENDFILE_NO_RANGE_CAP)
                     && (ev_off_t)zlen - bv > (ev_off_t)default_range_bytes)
            {
                endval = bv + (ev_off_t)default_range_bytes - 1;
            }
            if (endval > (ev_off_t)zlen - 1) endval = (ev_off_t)zlen - 1;
            beg = bv;
            len = endval - beg + 1;
            rescode = 206;

            char reprange[128];
            snprintf(reprange, sizeof(reprange), "bytes %" PRIu64 "-%" PRIu64 "/%" PRIu64,
                     (uint64_t)beg, (uint64_t)endval, (uint64_t)zlen);
            evhtp_headers_add_header(req->headers_out, evhtp_header_new("Content-Range", reprange, 0, 1));
        }
    }

    {
        char slen[64];
        snprintf(slen, sizeof(slen), "%" PRIu64, (uint64_t)len);
        evhtp_headers_add_header(req->headers_out, evhtp_header_new("Content-Length", slen, 0, 1));
    }

    /* evbuffer_add copies, so freeing zbuf below is safe. */
    evbuffer_add(req->buffer_out, zbuf + beg, (size_t)len);
    free(zbuf);

    sendresp(req, rescode, 0);
    return 1;
}

static void rp_sendfile(evhtp_request_t *req, char *fn, int haveCT, struct stat *filestat, int is_fileserver, uint16_t sendfile_flags)
{
    if (rp_has_zip_payload == 1)
    {
        if (rp_sendfile_zip(req, fn, haveCT, sendfile_flags))
            return;
    }

    int fd = -1;
    ev_off_t beg = 0, len = -1;
    ev_off_t filesize;
    evhtp_res rescode = EVHTP_RES_OK;
    struct stat newstat, *sb=&newstat;
    const char *range = NULL, *accept=NULL;
    mode_t mode;
    char *ext=NULL;
    /* beginFunc may replace fn with a longer req.fsPath below, so gzipfile
       must be big enough for either the incoming fn or a full-length
       fsPath -- it used to be sized from the incoming fn alone. */
    char fsbuf[PATH_MAX];
    char gzipfile[ (strlen(fn) > (size_t)PATH_MAX ? strlen(fn) : (size_t)PATH_MAX)
                   + strlen(cachedir) + 4 ];
    char *p, slen[64];
    DHS *dhs_beginfunc=NULL;

    if(is_fileserver && begin_run_on_file && dhs_beginfuncs)
    {
        duk_context *ctx = get_current_thread()->ctx;
        dhs_beginfunc = dhs_beginfuncs[thread_local_server_thread_num];
        dhs_beginfunc->ctx = ctx;
        dhs_beginfunc->req = req;
        dhs_beginfunc->aux = fn;

        RP_EMPTY_STACK(ctx);
        duk_get_global_string(ctx, DUK_HIDDEN_SYMBOL("thread_funcstash")); //this should be at index 0;

        if(dhs_beginfunc->module==MODULE_FILE)
        {
            int gmres=0;
            gmres=getmod(dhs_beginfunc);

            if(gmres==-1) //script error
            {
                RP_EMPTY_STACK(ctx);
                return;
            }
            else if (gmres == 0)
            {
                RP_EMPTY_STACK(ctx);
                goto cont_file;
            }
        }

        // make a new request object
        duk_push_object(ctx);
        int has_content = push_req_vars(dhs_beginfunc);
        duk_idx_t req_idx = duk_get_top_index(ctx);
        duk_dup(ctx, -1);
        int wrapret = run_begin_end_func(dhs_beginfunc, -1, has_content, WRAP_TYPE_BEGIN);

        if( wrapret == WRAP_RET_HAVECONT )
        {
            //we have alternate content to send on top of stack; do so below skipping normal callback
            evhtp_res res = obj_to_buffer(dhs_beginfunc);
            sendresp(req, res, 0);
            RP_EMPTY_STACK(ctx);
            return;
        }
        else if (wrapret == WRAP_RET_SENTCONT )
        {
            //we already sent a 500, 404 or whatever, skip everything else
            RP_EMPTY_STACK(ctx);
            return;
        }
        // use req.fsPath, which might have been reset in beginFunc.
        duk_get_prop_string(ctx, req_idx, "fsPath");
        {
            /* Copy it: RP_EMPTY_STACK below drops the last reference to
               the duktape string, so using the pointer afterwards was a
               use-after-free (and a NULL deref if fsPath wasn't a string). */
            const char *newfn = duk_get_string_default(ctx, -1, "");
            size_t nl = strlen(newfn);

            if(!nl || nl >= sizeof(fsbuf))
            {
                RP_EMPTY_STACK(ctx);
                send500(req, "invalid req.fsPath set in beginFunc");
                return;
            }
            memcpy(fsbuf, newfn, nl + 1);
        }
        filestat=NULL;
        RP_EMPTY_STACK(ctx);
        fn = fsbuf;
    }

    cont_file:
    if (compressibles)
    {
        /* turn /my/path/to/file.html into /my/path/to/.gzipcache/file.html.gz */
        strcpy(gzipfile, fn);
        p=strrchr(gzipfile, '/');
        if(!p)
            p=gzipfile;
        else
            p++;
        strcpy(p,cachedir);
        p=strrchr(fn,'/');
        if(!p)
            p=fn;
        else
            p++;
        strcat(gzipfile,p);
        strcat(gzipfile,".gz");
    }

    if (filestat)
    {
        sb=filestat;
    }
    else if (stat(fn, sb) == -1)
    {
        if(compressibles && stat(gzipfile, sb) != -1)
        {
            if(unlink(gzipfile)==-1)
                printerr("error removing cache file %s: %s\n", gzipfile, strerror(errno));
        }
        send404(req);
        return;
    }

    // the path name cannot have /.gzipcache/ in it.
    if(strstr(fn, "/.gzipcache/"))
    {
        send404(req);
        return;
    }

    mode = sb->st_mode & S_IFMT;
    if (mode == S_IFREG)
    {
        if ((fd = open(fn, O_RDONLY)) == -1)
        {
            send404(req);
            return;
        }
    }
    else
    {
        send404(req);
        return;
    }

    filesize=(ev_off_t) sb->st_size;

    /* File responses get a Last-Modified header from the file's mtime,
       not a Date (which is set elsewhere from the current time).  This
       was a long-standing bug: the prior call was setdate_header(req,
       sb->st_mtime) — it labeled the mtime as "Date", producing two
       Date headers and breaking strict HTTP parsers. */
    setlastmodified_header(req, sb->st_mtime);

    /* The extension is needed twice: for the Content-Type lookup just below,
       and for the compressible-type check further down.  It must be computed
       regardless of haveCT.  A script returning {txt:"@/path/file.txt"} calls
       in with haveCT=1, which used to skip this entirely and leave ext NULL —
       then strcmp(*comps, ext) against `compressibles` segfaulted whenever the
       client sent an Accept-Encoding of gzip. */
    ext = strrchr(fn, '.');
    if (ext)
        ext++; /* skip the '.'; `compressibles` entries carry no leading dot */

    if (!haveCT)
    {
        RP_MTYPES m;
        RP_MTYPES *mres, *m_p = &m;

        if (!ext) /* || strchr(ext, '/')) shouldn't happen */
            evhtp_headers_add_header(req->headers_out, evhtp_header_new("Content-Type", "application/octet-stream", 0, 0));
        else
        {
            m.ext = ext;
            /* look for proper mime type listed in mime.h */
            mres = bsearch(m_p, allmimes, n_allmimes, sizeof(RP_MTYPES), compare_mtypes);
            if (mres)
                add_content_type_with_charset(req, mres->mime);
            else
                evhtp_headers_add_header(req->headers_out, evhtp_header_new("Content-Type", "application/octet-stream", 0, 0));
        }
    }


    /* http range - give back partial file, set 206 */
    if (!(sendfile_flags & SENDFILE_NO_ACCEPT_RANGES))
        evhtp_headers_add_header(req->headers_out, evhtp_header_new("Accept-Ranges", "bytes", 0, 0));
    range=evhtp_kv_find(req->headers_in,"Range");
    if (range && !strncasecmp("bytes=", range, 6))
    {
        char *eptr;
        char reprange[128];

        beg = (ev_off_t)strtoll(range + 6, &eptr, 10);
        /* "bytes=N-" or "bytes=N-M"; anything else is ignored (RFC 9110 14.2) */
        if (eptr != range + 6 && *eptr == '-')
        {
            ev_off_t endval = filesize - 1;

            /* reject start position at or past end of file */
            if (beg < 0 || beg >= filesize)
            {
                char crng[128];
                snprintf(crng, 128, "bytes */%" PRIu64, (uint64_t)filesize);
                evhtp_headers_add_header(req->headers_out, evhtp_header_new("Content-Range", crng, 0, 1));
                evhtp_headers_add_header(req->headers_out, evhtp_header_new("Content-Type", "text/plain", 0, 0));
                sendresp(req, 416, 0);
                close(fd);
                return;
            }

            eptr++; // skip '-'
            if (*eptr != '\0')
            {
                endval = (ev_off_t)strtoll(eptr, NULL, 10);
                if (endval && endval > beg)
                    len = (endval - beg) +1;
            }
            else if (!(sendfile_flags & SENDFILE_NO_RANGE_CAP) && filesize - beg > (ev_off_t)default_range_bytes)
            {   // don't send whole file, just a small chunk.
                len = default_range_bytes;
                endval = -1 + beg + len;
            }

            rescode = 206;

            if(len==-1)
            {
                endval=filesize-1;
                len = filesize - beg;
            }

            /* clamp endval to file boundary */
            if(endval > filesize-1)
            {
                endval = filesize-1;
                len = endval - beg + 1;
            }

            /* Content-Range: bytes 12812288-70692914/70692915 */
            snprintf(reprange, 128, "bytes %" PRIu64 "-%" PRIu64 "/%" PRIu64,
                     (uint64_t)beg,
                     (uint64_t)endval,
                     (uint64_t)filesize );
            evhtp_headers_add_header(req->headers_out, evhtp_header_new("Content-Range", reprange, 0, 1));
            //don't compress, just return
            snprintf(slen, 64, "%" PRIu64, (uint64_t)len);
            evhtp_headers_add_header(req->headers_out, evhtp_header_new("Content-Length", slen, 0, 1));
            rp_evbuffer_add_file(req, fd, beg, len);
            sendresp(req, rescode, 0);
            return;
        }
    }
    /* no Range, or one we ignore: the whole file */
    beg = 0;
    len = filesize;

    /* HEAD: skip body entirely — just send headers with Content-Length */
    if (evhtp_request_get_method(req) == htp_method_HEAD)
    {
        snprintf(slen, 64, "%" PRIu64, (uint64_t)len);
        evhtp_headers_add_header(req->headers_out, evhtp_header_new("Content-Length", slen, 0, 1));
        close(fd);
        sendresp(req, rescode, 0);
        return;
    }

    accept = evhtp_kv_find(req->headers_in,"Accept-Encoding");
    if (compressibles && accept && ext && strcasestr(accept, "gzip"))
    {
        char **comps = compressibles;
        while( *comps && strcmp(*comps, ext) )
            comps++;

        if( *comps )
        {
            // check cache
            struct stat cstat;
            int makecache=0, cfd=-1;
            char *p = strrchr(gzipfile,'/');

            if (stat(gzipfile, &cstat) == -1)
            {
                //file doesn't exist.  Check for directory.
                *p='\0';
                if (stat(gzipfile, &cstat) == -1)
                {
                    // make it
                    mode_t old_umask=umask(0);

                    if (mkdir(gzipfile, 0775) != 0)
                        makecache=0;
                    else
                        makecache=1;
                    (void)umask(old_umask);
                }
                else
                {
                    //check that it is a dir and is writable
                    makecache=1;
                    //if( cstat.st_mode & S_IFMT != S_IFDIR)
                    // bug fix: changed S_IRWXU | cstat.st_mode to S_IRWXU & cstat.st_mode - 2026-02-27
                    if(!S_ISDIR(cstat.st_mode) || (!( S_IRWXU & cstat.st_mode)) )
                        makecache=0;
                }
                *p='/';
            }
            else
            {
                // exists, check the date.
                if(sb->st_mtime > cstat.st_mtime)
                    makecache=1;
                else
                {
                    mode = sb->st_mode & S_IFMT;
                    if (mode != S_IFREG)
                        makecache=0;
                    else if ((cfd = open(gzipfile, O_RDONLY)) == -1)
                        makecache=0;
                    else
                    {
                        //its a normal file and we can read it.
                        len = (ev_off_t) cstat.st_size;
                        if(len)
                        {
                            evhtp_headers_add_header(req->headers_out, evhtp_header_new("Content-Encoding", "gzip", 0, 0));
                            snprintf(slen, 64, "%" PRIu64, (uint64_t)len);
                            evhtp_headers_add_header(req->headers_out, evhtp_header_new("Content-Length", slen, 0, 1));
                            rp_evbuffer_add_file(req, cfd, 0, len);
                            sendresp(req, rescode, 0);
                            close(fd);
                            return;
                        }
                        // bug fix: added else close(cfd) for zero-length cached gzip - 2026-02-27
                        else
                            close(cfd);
                    }

                }
            }
            /* the actual compression */
            {
                void *buf=NULL;
                rp_evbuffer_add_file(req, fd, beg, len);
                int tlen = compress_resp(req, compress_level, &buf);
                if(tlen)
                {
                    len = (ev_off_t) tlen;
                    evhtp_headers_add_header(req->headers_out, evhtp_header_new("Content-Encoding", "gzip", 0, 0));
                    /* save the gz file */
                    if(makecache)
                    {
                        FILE *f = fopen(gzipfile,"w");
                        if(f)
                        {
                            size_t wrote=fwrite(buf,1,(size_t)len,f);
                            if (wrote != (size_t)len)
                            {
                                printerr("error writing to %s: %s\n", gzipfile, strerror(errno));
                                unlink(gzipfile);
                            }
                            fclose(f);
                        }
                        else
                            printerr("error opening %s: %s\n", gzipfile, strerror(errno));
                    }
                }
            }
        }
        else
            rp_evbuffer_add_file(req, fd, beg, len);
    }
    else
        rp_evbuffer_add_file(req, fd, beg, len);

    snprintf(slen, 64, "%" PRIu64, (uint64_t)len);
    evhtp_headers_add_header(req->headers_out, evhtp_header_new("Content-Length", slen, 0, 1));

    sendresp(req, rescode, 0);
}

static void sendredir(evhtp_request_t *req, char *fn)
{
    evhtp_headers_add_header(req->headers_out, evhtp_header_new("Content-Type", "text/html", 0, 0));
    evhtp_headers_add_header(req->headers_out, evhtp_header_new("location", fn, 0, 1));
    evbuffer_add_printf(req->buffer_out, "<!DOCTYPE html>\n\
<html xmlns=\"http://www.w3.org/1999/xhtml\" xml:lang=\"en\" lang=\"en\">\n\
<head>\n\
<meta http-equiv=\"Content-Type\" content=\"text/html; charset=UTF-8\"/>\n\
<title>302 Moved Temporarily</title>\n\
<style type=\"text/css\"><!--\n\
body, td, th, span { font-family: Geneva,Arial,Helvetica; }\n\
--></style>\n\
</head>\n\
<body>\n\
<h2>302 Moved Temporarily</h2>\n\
<p>The actual URL is:</p>\n\
<p><b><a href=\"%s\">%s</a></b></p>\n\
</body>\n\
</html>",
                        fn, fn);
    sendresp(req, EVHTP_RES_FOUND, 0);
}

/* ---- authMod: per-request auth check ----
 * Called from fileserver() and http_callback() for app modules.
 * Uses rampart-lmdb via duktape C API for session lookup (no JS interpretation).
 *
 * ctx:     the thread's duktape context (for lmdb access)
 * req:     the evhtp request (for Cookie header and path)
 * req_idx: duktape stack index of the req object, or -1 for file serving.
 *          When >= 0 and auth succeeds, req.userAuth is populated.
 *
 * Returns:
 *   1  = request is allowed (proceed normally)
 *   0  = request was denied (403 or redirect already sent)
 *  -1  = path is not protected (proceed, no auth needed)
 */
/* ---- authMod: pure-C path checking helpers ---- */

/* find the most specific protected path match (longest prefix) */
static rp_auth_ppath *auth_find_protected_path(const char *request_path)
{
    rp_auth_ppath *best = NULL;
    int best_len = 0, i;
    for (i = 0; i < auth_num_ppaths; i++)
    {
        rp_auth_ppath *pp = &auth_ppaths[i];
        if (strncmp(request_path, pp->path, pp->pathlen) == 0 && pp->pathlen > best_len)
        {
            best = pp;
            best_len = pp->pathlen;
        }
    }
    return best;
}

static int safepath(char *path_in);

/* The request path in the form that is protected, if any is: as written,
   with its "." and ".." segments and doubled slashes resolved, or decoded
   as well.  What finally serves the request may resolve the path in any of
   these ways, so a rule must not be passed by spelling its path another
   way.  -> a malloc'd string, or NULL if no form is protected. */
static char *auth_protected_form(const char *raw)
{
    char *s;
    int len;

    if (auth_find_protected_path(raw))
        return strdup(raw);
    s = strdup(raw);
    if (safepath(s) == 0 && auth_find_protected_path(s))
        return s;
    free(s);
    len = (int)strlen(raw);
    s = duk_rp_url_decode((char *)raw, &len);
    if (s)
    {
        if (safepath(s) == 0 && auth_find_protected_path(s))
            return s;
        free(s);
    }
    return NULL;
}

/* check if a file extension should trigger redirect (vs 403) */
static int auth_ext_should_redirect(const char *request_path)
{
    const char *dot = NULL, *slash = NULL, *p = request_path;
    const char *ext;
    int i;

    while (*p) { if (*p == '.') dot = p; else if (*p == '/') slash = p; p++; }
    ext = (!dot || (slash && dot < slash)) ? "" : dot;

    for (i = 0; i < auth_num_redir_exts; i++)
        if (strcmp(ext, auth_redir_exts[i]) == 0) return 1;
    return 0;
}

/* build redirect URL with $origin substitution */
static int auth_build_redirect(const char *tmpl, const char *origin, char *buf, int buf_size)
{
    const char *p = tmpl;
    int pos = 0;
    while (*p && pos < buf_size - 1)
    {
        if (strncmp(p, "$origin", 7) == 0)
        {
            const char *s = origin;
            while (*s && pos < buf_size - 4)
            {
                unsigned char c = (unsigned char)*s;
                if ((c < 0x80 && isalnum(c)) || c == '/' || c == '-' || c == '_' || c == '.' || c == '~')
                    buf[pos++] = c;
                else {
                    if (pos + 3 >= buf_size) return -1;
                    snprintf(&buf[pos], 4, "%%%02X", c);
                    pos += 3;
                }
                s++;
            }
            p += 7;
        }
        else
            buf[pos++] = *p++;
    }
    if (pos >= buf_size) return -1;
    buf[pos] = '\0';
    return pos;
}

/*
 * Call the auth module's exported function with a req-like object.
 * The function is stored in the funcstash at dhs_authfuncs[thrno]->func_idx.
 *
 * For file serving (req_idx < 0): constructs a minimal {cookies:{...}} object,
 *   calls the auth function, reads req.userAuth.authLevel from the result.
 *   Returns the authLevel or -1 if not authenticated.
 *   Stack is left clean (same top as entry).
 *
 * For app modules (req_idx >= 0): calls the auth function with the real req object.
 *   req.userAuth is set by the function if valid session exists.
 *   Returns 1 if userAuth was set, 0 if not.
 *   Stack is left clean (req still at req_idx).
 */
/* name of the auth module for duk_rp_resolve, set during config parsing */
static const char *auth_mod_name_cached = NULL;

#define AUTH_FUNC_SYM "auth_check_func"

/*
 * Get the auth check function, loading the module on first call per thread.
 * Pushes the function onto the stack and returns 1, or returns 0 on failure.
 *
 * Stack on success: [ ... auth_fn ]  (+1)
 * Stack on failure: [ ... ]          (+0)
 */
static int auth_get_func(duk_context *ctx)
{
    /* check if already cached on this context */
    if (duk_get_global_string(ctx, DUK_HIDDEN_SYMBOL(AUTH_FUNC_SYM)))
    {                                           /* stack: [ ... func ] */
        if (duk_is_function(ctx, -1))
            return 1;
    }
    duk_pop(ctx);                               /* stack: [ ... ] */

    /* first call on this thread — load the module */
    if (!auth_mod_name_cached)
        return 0;

    if (duk_rp_resolve(ctx, auth_mod_name_cached) != 1)
    {
        fprintf(stderr, "authMod: failed to load '%s' on thread\n", auth_mod_name_cached);
        duk_pop(ctx);
        return 0;
    }
    /* stack: [ ... module_obj ] */
    duk_get_prop_string(ctx, -1, "exports");    /* stack: [ ... module_obj exports ] */
    duk_remove(ctx, -2);                        /* stack: [ ... exports ] */

    if (!duk_is_function(ctx, -1))
    {
        fprintf(stderr, "authMod: module '%s' did not export a function\n", auth_mod_name_cached);
        duk_pop(ctx);
        return 0;
    }

    /* cache for subsequent calls on this thread */
    duk_dup(ctx, -1);                           /* stack: [ ... func func ] */
    duk_put_global_string(ctx, DUK_HIDDEN_SYMBOL(AUTH_FUNC_SYM)); /* stack: [ ... func ] */

    return 1;
}

/*
 * Build a minimal req-like object for file serving auth checks.
 * Pushes {cookies:{...}, path:{path:"..."}} onto the stack.
 *
 * Stack: [ ... ] → [ ... mini_req ]  (+1)
 */
static void auth_push_file_req(duk_context *ctx, evhtp_request_t *req, const char *path)
{
    const char *cookie_hdr = evhtp_kv_find(req->headers_in, "Cookie");
    evhtp_connection_t *conn = evhtp_request_get_connection(req);

    duk_push_object(ctx);                       /* stack: [ ... mini_req ] */

    /* mini_req.ip */
    {
        char address[INET6_ADDRSTRLEN];
        sa_to_string((void *)conn->saddr, address, sizeof(address));
        duk_push_string(ctx, address);          /* stack: [ ... mini_req ipstr ] */
        duk_put_prop_string(ctx, -2, "ip");     /* stack: [ ... mini_req ] */
    }

    /* mini_req.path = {path: "/the/path"} */
    duk_push_object(ctx);                       /* stack: [ ... mini_req path_obj ] */
    /* the path the caller found to be protected (decoded, normalized), so
       that the auth function finds the same rule */
    duk_push_string(ctx, path ? path : req->uri->path->full); /* stack: [ ... mini_req path_obj pathstr ] */
    duk_put_prop_string(ctx, -2, "path");       /* stack: [ ... mini_req path_obj ] */
    duk_put_prop_string(ctx, -2, "path");       /* stack: [ ... mini_req ] */

    /* mini_req.query = {...} */
    duk_rp_querystring2object(ctx, (char *)req->uri->query_raw);
                                                /* stack: [ ... mini_req query_obj ] */
    duk_put_prop_string(ctx, -2, "query");      /* stack: [ ... mini_req ] */

    /* mini_req.headers = {...} */
    duk_push_object(ctx);                       /* stack: [ ... mini_req headers_obj ] */
    evhtp_headers_for_each(req->headers_in, putheaders, ctx);
    duk_put_prop_string(ctx, -2, "headers");    /* stack: [ ... mini_req ] */

    /* mini_req.cookies = {...} */
    duk_push_object(ctx);                       /* stack: [ ... mini_req cookies_obj ] */
    if (cookie_hdr)
    {
        const char *p = cookie_hdr;
        while (*p)
        {
            const char *name_start, *name_end, *val_start, *val_end;

            while (*p == ' ' || *p == ';' || *p == '\t') p++;
            if (!*p) break;

            name_start = p;
            while (*p && *p != '=' && *p != ';') p++;
            name_end = p;
            if (*p == '=') p++;

            val_start = p;
            while (*p && *p != ';') p++;
            val_end = p;

            while (val_end > val_start && (val_end[-1] == ' ' || val_end[-1] == '\t'))
                val_end--;

            if (name_end > name_start)
            {
                duk_push_lstring(ctx, val_start, (duk_size_t)(val_end - val_start));
                duk_put_prop_lstring(ctx, -2, name_start, (duk_size_t)(name_end - name_start));
            }
        }
    }
    duk_put_prop_string(ctx, -2, "cookies");    /* stack: [ ... mini_req ] */
}

/*
 * Auth check for file serving.
 * Calls the auth function with a mini-req.
 *
 * Returns:
 *   1  = allowed (auth function returned true)
 *   0  = denied (auth function returned false/anything else)
 *
 * Stack is left clean (same top as entry).
 */
static int auth_check_file(duk_context *ctx, evhtp_request_t *req, const char *path)
{
    duk_idx_t top_save = duk_get_top(ctx);
    int allowed = 0;

    if (!auth_get_func(ctx))
    {                                           /* stack: [ ... ] */
        return 0; /* can't load auth module — deny */
    }
    /* stack: [ ... auth_fn ] */

    auth_push_file_req(ctx, req, path);         /* stack: [ ... auth_fn mini_req ] */

    if (duk_pcall(ctx, 1) != 0)
    {                                           /* stack: [ ... error ] */
        duk_set_top(ctx, top_save);
        return 0; /* error — deny */
    }
    /* stack: [ ... retval ] */

    /* true → serve, anything else → deny */
    if (duk_is_boolean(ctx, -1) && duk_get_boolean(ctx, -1))
        allowed = 1;

    duk_set_top(ctx, top_save);                 /* stack: [ ... ] */
    return allowed;
}

/*
 * Auth check for app modules.
 * Calls the auth function with the real req object.
 *
 * Returns:
 *   1  = allowed (req passed through, possibly with userAuth set)
 *   0  = denied, 403 already sent
 *  -2  = denied, redirect (redirect URL in redir_buf)
 *
 * On return 1: req at req_idx may have been modified (userAuth set).
 * On return -2: redir_buf contains the redirect URL.
 * Stack is left clean (req still at req_idx).
 */
/* `quiet' suppresses the 403/302: a websocket caller sends a close frame
   instead, since an HTTP response written into a framed stream is garbage
   to the peer. */
static int auth_check_app_q(duk_context *ctx, evhtp_request_t *req,
                            duk_idx_t req_idx, char *redir_buf,
                            int redir_buf_size, int quiet)
{
    duk_idx_t top_save = duk_get_top(ctx);
    char *pform;
    int swapped = 0, failed;

    if (!auth_get_func(ctx))
    {
        if (!quiet) send403(req);
        return 0;
    }
    /* stack: [ ... auth_fn ] */

    /* The auth function finds its rule from req.path.path.  When the path
       is protected only in another form ("/apps/x/../admin/"), show it
       that form for the call. */
    req_idx = duk_normalize_index(ctx, req_idx);
    pform = auth_protected_form(req->uri->path->full);
    if (pform && strcmp(pform, req->uri->path->full) != 0)
    {
        if (duk_get_prop_string(ctx, req_idx, "path") && duk_is_object(ctx, -1))
        {
            duk_get_prop_string(ctx, -1, "path");       /* [ ... auth_fn pathobj written ] */
            duk_push_string(ctx, pform);
            duk_put_prop_string(ctx, -3, "path");
            duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("pathwritten"));
            swapped = 1;
        }
        duk_pop(ctx);                           /* stack: [ ... auth_fn ] */
    }
    free(pform);

    duk_dup(ctx, req_idx);                      /* stack: [ ... auth_fn req ] */

    failed = duk_pcall(ctx, 1);                 /* stack: [ ... retval|error ] */

    if (swapped)
    {
        if (duk_get_prop_string(ctx, req_idx, "path") && duk_is_object(ctx, -1))
        {
            duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("pathwritten"));
            duk_put_prop_string(ctx, -2, "path");
            duk_del_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("pathwritten"));
        }
        duk_pop(ctx);
    }

    if (failed)
    {                                           /* stack: [ ... error ] */
        duk_set_top(ctx, top_save);
        if (!quiet) send403(req);
        return 0;
    }
    /* stack: [ ... retval ] */

    /* false → 403 */
    if (duk_is_boolean(ctx, -1) && !duk_get_boolean(ctx, -1))
    {
        duk_set_top(ctx, top_save);
        if (!quiet) send403(req);
        return 0;
    }

    /* {redirect: "/path"} → 302 */
    if (duk_is_object(ctx, -1) && !duk_is_function(ctx, -1))
    {
        if (duk_get_prop_string(ctx, -1, "redirect"))
        {                                       /* stack: [ ... retval redirect_str ] */
            if (duk_is_string(ctx, -1))
            {
                const char *redir = duk_get_string(ctx, -1);
                strncpy(redir_buf, redir, redir_buf_size - 1);
                redir_buf[redir_buf_size - 1] = '\0';
                duk_set_top(ctx, top_save);
                if (quiet) return 0;   /* a redirect means nothing to a socket */
                sendredir(req, redir_buf);
                return -2;
            }
        }
        duk_pop(ctx);                           /* pop redirect or undefined */
    }

    /* anything else (including the returned req object) → pass through.
       The auth function already modified req in-place (same JS reference). */
    duk_set_top(ctx, top_save);                 /* stack: [ ... ] */
    return 1;
}

static int auth_check_app(duk_context *ctx, evhtp_request_t *req,
                          duk_idx_t req_idx, char *redir_buf, int redir_buf_size)
{
    return auth_check_app_q(ctx, req, req_idx, redir_buf, redir_buf_size, 0);
}

/*
 * Main auth check, called from fileserver() and http_dothread().
 *
 * For files (req_idx < 0):
 *   Checks if path is protected, calls auth function.
 *   Returns 1 (serve), 0 (denied — 403/redirect sent).
 *   -1 = not protected (serve, no auth needed).
 *
 * For app modules (req_idx >= 0):
 *   Always calls auth function (to populate req.userAuth).
 *   Returns 1 (pass to endpoint), 0 (denied — 403/redirect sent).
 *   -1 = auth module not active (pass through).
 */
/* Deny an authenticated websocket mid-stream.  A peer in websocket
 * framing cannot parse an HTTP 403 -- writing one corrupts the stream --
 * so send a close frame with 1008 (policy violation) instead. */
static void auth_ws_deny(evhtp_request_t *req)
{
    uint16_t code = htons(1008);

    evbuffer_drain(req->buffer_out, evbuffer_get_length(req->buffer_out));
    evbuffer_add(req->buffer_out, &code, sizeof code);
    if (evhtp_ws_add_header(req->buffer_out, OP_CLOSE))
        evhtp_send_reply_body(req, req->buffer_out);
    else
        evbuffer_drain(req->buffer_out, evbuffer_get_length(req->buffer_out));
}

/* dpath: the decoded, normalized request path when the caller has one
   (file serving); NULL to use the raw path from the request. */
static int auth_check_request(duk_context *ctx, evhtp_request_t *req,
                              duk_idx_t req_idx, int thrno, const char *dpath)
{
    if (!auth_mod_active)
        return -1;

    if (req_idx < 0)
    {
        /* file serving */
        rp_auth_ppath *pp;
        const char *request_path = dpath ? dpath : req->uri->path->full;

        pp = auth_find_protected_path(request_path);
        if (!pp)
            return -1; /* not protected — serve */

        if (auth_check_file(ctx, req, request_path))
            return 1; /* auth function said true — serve */

        /* denied: send 403 or redirect based on config */
        if (pp->redirect && auth_ext_should_redirect(request_path))
        {
            char redir_buf[2048];
            if (auth_build_redirect(pp->redirect, request_path, redir_buf, sizeof(redir_buf)) > 0)
            {
                sendredir(req, redir_buf);
                return 0;
            }
        }
        send403(req);
        return 0;
    }
    else
    {
        /* app module — always call auth function.  On a websocket this
           runs per inbound frame, so a revoked or expired session is
           caught on the client's next message rather than at reconnect. */
        char redir_buf[2048];
        int result;

        if (req->cb_has_websock)
        {
            double now = (double)time(NULL), last = 0;

            /* Rate-limit the check when asked to.  The stamp lives on the
               req object, which the server recycles per ws_id, so it is
               per socket and costs one property read. */
            if (auth_ws_recheck > 0)
            {
                duk_get_prop_string(ctx, req_idx, DUK_HIDDEN_SYMBOL("wsauthat"));
                if (duk_is_number(ctx, -1))
                    last = duk_get_number(ctx, -1);
                duk_pop(ctx);
                if (last > 0.0 && (now - last) < (double)auth_ws_recheck)
                    return 1;           /* checked recently enough */
            }

            result = auth_check_app_q(ctx, req, req_idx, redir_buf,
                                      sizeof(redir_buf), 1);
            if (result != 1)
            {
                auth_ws_deny(req);
                return 0;
            }
            if (auth_ws_recheck > 0)
            {
                duk_push_number(ctx, now);
                duk_put_prop_string(ctx, req_idx, DUK_HIDDEN_SYMBOL("wsauthat"));
            }
            return 1;
        }

        result = auth_check_app(ctx, req, req_idx, redir_buf, sizeof(redir_buf));
        if (result == 1)
            return 1; /* pass to endpoint */
        return 0; /* denied — 403 or redirect already sent */
    }
}
/* Websocket upgrades are decided during header parsing, before any of the
 * above runs, so evhtp asks us there.  Same check the file path uses:
 * cookie -> session -> level, via the configured auth module. */
static int rp_ws_auth_cb(evhtp_request_t *req)
{
    RPTHR *thr;
    if (!auth_mod_active)
        return 1;                       /* auth disabled: allow */
    char *pform = auth_protected_form(req->uri->path->full);
    int ok;

    if (!pform)
        return 1;                       /* path not protected: allow */
    thr = get_current_thread();
    if (!thr || !thr->ctx)
    {
        free(pform);
        return 0;                       /* cannot check: refuse */
    }
    ok = auth_check_file(thr->ctx, req, pform) ? 1 : 0;
    free(pform);
    return ok;
}

/* ---- end authMod per-request check ---- */

#ifdef __APPLE__
#include <sys/attr.h>
/* macOS file systems normally match names without regard to case, so one file
   answers to many URLs.  These do for macOS what the functions of the same
   name in compat.c do for Windows: a name must be spelled as it is stored. */

/* 1: `path` exists and its last component is stored as `want`.  0: stored
   under another spelling.  -1: not there (or the name cannot be read). */
static int rp_mac_stored_as(const char *path, const char *want)
{
    struct attrlist al;
    struct { u_int32_t len; attrreference_t ref; char name[NAME_MAX * 4 + 4]; } __attribute__((aligned(4), packed)) buf;

    memset(&al, 0, sizeof(al));
    al.bitmapcount = ATTR_BIT_MAP_COUNT;
    al.commonattr = ATTR_CMN_NAME;
    if (getattrlist(path, &al, &buf, sizeof(buf), FSOPT_NOFOLLOW) != 0)
        return -1;
    if (buf.ref.attr_dataoffset < 0 || (size_t)buf.ref.attr_dataoffset + buf.ref.attr_length > sizeof(buf) - sizeof(u_int32_t))
        return -1;
    return strcmp((char *)&buf.ref + buf.ref.attr_dataoffset, want) == 0;
}

/* 1 if every component of `path` from byte offset `from` on is spelled as
   stored.  A component that does not exist ends the check with 1. */
static int rpc_path_spelled_exactly(const char *path, size_t from)
{
    size_t len, i, start;
    char *copy;
    int ok = 1;

    if (!path) return 0;
    len = strlen(path);
    if (from > len) return 0;
    if (!(copy = strdup(path))) return 0;

    i = from;
    while (ok && i < len)
    {
        char save;
        int r;

        while (i < len && copy[i] == '/') i++;
        if (i >= len) break;
        start = i;
        while (i < len && copy[i] != '/') i++;
        save = copy[i];
        copy[i] = 0;
        if (strcmp(copy + start, ".") && strcmp(copy + start, ".."))
        {
            r = rp_mac_stored_as(copy, copy + start);
            if (r < 0) break;                   /* not there: nothing to alias */
            if (r == 0) ok = 0;
        }
        copy[i] = save;
    }
    free(copy);
    return ok;
}

/* The same for a module named without its extension ("dir/hello" for
   dir/hello.js, dir/hello.so or the directory dir/hello). */
static int rpc_module_spelled_exactly(const char *path, size_t from)
{
    static const char *const ext[] = { "", ".js", ".so", NULL };
    size_t len, stem;
    char *cand;
    int i, ok = 1;

    if (!path) return 0;
    len = strlen(path);
    if (from > len) return 0;
    while (len > from && path[len - 1] == '/') len--;
    for (stem = len; stem > from && path[stem - 1] != '/'; stem--) ;
    if (stem >= len) return 1;                  /* nothing named */

    if (!(cand = malloc(len + 4))) return 0;
    if (stem > from)                            /* the directories leading to it */
    {
        memcpy(cand, path, stem);
        cand[stem] = 0;
        ok = rpc_path_spelled_exactly(cand, from);
    }
    for (i = 0; ok && ext[i]; i++)
    {
        memcpy(cand, path, len);
        strcpy(cand + len, ext[i]);
        if (rp_mac_stored_as(cand, cand + stem) == 0) ok = 0;
    }
    free(cand);
    return ok;
}
#endif /* __APPLE__ */

#ifdef _WIN32
/* Windows reads more into a file name than POSIX does, and a URL path must
   not be able to use any of it to reach a file by another name or outside
   the mapped directory.  A path component is refused when it has:
     - a backslash (a second path separator: "..\x" walks up) or a colon (a
       drive, "C:", or an NTFS stream, "file.txt::$DATA");
     - a wildcard as the file system takes them: * ? < > " |;
     - a control character;
     - a trailing dot or space (dropped when the name is opened, so
       "file.txt." and "file.txt " are "file.txt");
     - the name of a device, with or without an extension (NUL, CON, AUX,
       PRN, COM1-9, LPT1-9, CONIN$, CONOUT$).
   Letter case and 8.3 short names are checked against the directory where
   the file is looked up (rpc_path_spelled_exactly()). */
static int rp_win_unsafe_component(const char *tok)
{
    static const char *const dev[] = { "con", "prn", "aux", "nul", "conin$", "conout$", NULL };
    size_t len = strlen(tok), base, i;
    const unsigned char *p;

    if (!len) return 0;
    for (p = (const unsigned char *)tok; *p; p++)
        if (*p < 0x20 || *p == '\\' || *p == ':' || *p == '*' || *p == '?' ||
            *p == '<' || *p == '>' || *p == '"' || *p == '|')
            return 1;
    if (tok[len - 1] == '.' || tok[len - 1] == ' ')
        return 1;
    /* device names: the part before the first dot, trailing spaces ignored */
    for (base = 0; base < len && tok[base] != '.'; base++) ;
    while (base > 0 && tok[base - 1] == ' ') base--;
    for (i = 0; dev[i]; i++)
        if (strlen(dev[i]) == base && !strncasecmp(tok, dev[i], base))
            return 1;
    if (base == 4 && (!strncasecmp(tok, "com", 3) || !strncasecmp(tok, "lpt", 3)) &&
        tok[3] >= '0' && tok[3] <= '9')
        return 1;
    return 0;
}
#endif

#define TOKSTACK_SIZE 1024
//0 on success, -1 on error (the path climbs out: a bad request),
//-2 on Windows for a component no file can be named (not found)
static int safepath(char *path_in) {
    size_t plen=strlen(path_in);

    // 0 shouln't happen, blocked in evhtp.c
    if(plen==0 || plen>PATH_MAX)
        return -1;
    else
    {
        char path_out[plen+1],
             lastchar=path_in[plen-1],
             *token, *saveptr;
        char *stack[TOKSTACK_SIZE];
        int top = -1, reqtop=0;

        path_out[0]='\0';

        token = strtok_r(path_in, "/", &saveptr);
        while (token != NULL) {
            if (strcmp(token, "..") == 0) {
                if (top >= 0) {
                    top--;
                }
                reqtop--;
                //if at any point we end up at ../, that's a no-no
                if(reqtop < 0)
                    return -1;

            } else if (strcmp(token, ".") != 0) {
#ifdef _WIN32
                /* -2: not a name a file here can have; the caller answers
                   "not found", as for any other missing file */
                if (rp_win_unsafe_component(token))
                    return -2;
#endif
                if (top < TOKSTACK_SIZE - 1) {
                    stack[++top] = token;
                    reqtop++;
                } else {
                    return -1;
                }
            }
            token = strtok_r(NULL, "/", &saveptr);
        }

        for (int i = 0; i <= top; i++) {
            strcat(path_out, "/");
            strcat(path_out, stack[i]);
        }

        // Handle the case where the path is empty
        if (strlen(path_out) == 0) {
            strcpy(path_out, "/");
        }

        if( lastchar=='/' && strlen(path_out)>1)
            strcat(path_out, "/");

        strcpy(path_in, path_out);
        return 0;
    }
} 

static evthr_t *get_request_thr(evhtp_request_t *request)
{
    evhtp_connection_t *htpconn;

    htpconn = evhtp_request_get_connection(request);

    return htpconn->thread;
}

/* forward declarations for proxy re-dispatch (defined after proxy functions) */
static void proxy_send_error(evhtp_request_t *req, int code, const char *reason);
static evthr_t *pick_js_thread(void);
static void redispatch_to_js_thread(evthr_t *thr, void *arg, void *shared);
static void proxy_ws_upgrade(evhtp_request_t *req, PROXY_CONF *conf,
    struct event_base *base, struct evdns_base *dnsbase);
static void proxy_callback(evhtp_request_t *req, void *arg);

struct proxy_redispatch_s {
    evhtp_request_t *req;
    void            *cbarg;     /* original DHS* or DHMAP* */
    evthr_t         *from_thr;  /* thread we're departing */
    int              is_fileserver; /* 1 if this was a fileserver route, 2 a proxy route */
};

/* Hand a completed request to another thread.  The connection's openconn
   moves to the target now, so pickers and accept() see queued work before
   the target thread gets around to running it.  The bev is detached here,
   so on failure the connection is unusable and is freed. */
static void redispatch_request(evhtp_request_t *req, void *cbarg,
                               evthr_t *from_thr, evthr_t *to_thr, int is_fileserver)
{
    struct proxy_redispatch_s *rd = NULL;

    REMALLOC(rd, sizeof(struct proxy_redispatch_s));
    rd->req = req;
    rd->cbarg = cbarg;
    rd->from_thr = from_thr;
    rd->is_fileserver = is_fileserver;

    __sync_fetch_and_add(&to_thr->openconn, 1);
    __sync_fetch_and_sub(&from_thr->openconn, 1);

    /* Detach the connection from this thread's event loop so that client
       disconnect events do not trigger evhtp cleanup while the request sits
       in the target thread's defer queue.  evhtp_connection_migrate() will
       create a fresh bufferevent on the target thread's event_base. */
    bufferevent_setcb(req->conn->bev, NULL, NULL, NULL, NULL);
    bufferevent_disable(req->conn->bev, EV_READ | EV_WRITE);

    if (evthr_defer(to_thr, redispatch_to_js_thread, rd) != EVTHR_RES_OK)
    {
        __sync_fetch_and_sub(&to_thr->openconn, 1);
        __sync_fetch_and_add(&from_thr->openconn, 1);
        free(rd);
        evhtp_connection_free(req->conn);
    }
}

static void fileserver(evhtp_request_t *req, void *arg)
{
    DHMAP *map = (DHMAP *)arg;
    evhtp_path_t *path = req->uri->path;
    evthr_t *thread = get_request_thr(req);
    int thrno = *((int *)evthr_get_aux(thread));

    thread_local_server_thread_num = thrno;

    /* if this is a proxy-only thread (no Duktape), re-dispatch to a JS thread.
       fileserver needs Duktape for beginFunc/directoryFunc. */
    if (server_thread[thrno]->ctx == NULL)
    {
        evthr_t *js_thr = pick_js_thread();
        if (js_thr)
            redispatch_request(req, arg, thread, js_thr, 1);
        else
        {
            proxy_send_error(req, 503, "Service Unavailable");
        }
        return;
    }

    /* rate limiter — before any processing */
    if (!rl_check(req))
    {
        send429(req);
        return;
    }

    int rp_sp_ = safepath(path->full);
    if (rp_sp_ == -2)
    {
        send404(req);
        return;
    }
    if(rp_sp_ == -1)
    {
        send400(req);
        return;
    }

    /* only serve files on GET and HEAD */
    {
        int method = evhtp_request_get_method(req);
        if (method != htp_method_GET && method != htp_method_HEAD)
        {
            evhtp_headers_add_header(req->headers_out, evhtp_header_new("Allow", "GET, HEAD", 0, 0));
            evhtp_headers_add_header(req->headers_out, evhtp_header_new("Content-Type", "text/html", 0, 0));
            evbuffer_add_printf(req->buffer_out,
                "<html><head><title>405 Method Not Allowed</title></head>"
                "<body><h1>Method Not Allowed</h1></body></html>");
            sendresp(req, 405, 0);
            return;
        }
    }

    {
        struct stat sb;
        /* fn holds map->val plus the part of the request path after
           map->key (which is never longer than the path itself), plus
           room for a '/' and the '\0'.  Sizing it with "- strlen(key)"
           underflowed whenever the normalized path was shorter than the
           key (e.g. a path that resolves to "/"), making strcpy(fn,
           map->val) below overflow the stack. */
        char *s, fn[strlen(map->val) + strlen(path->full) + 4];
        size_t keylen = strlen(map->key);
        mode_t mode;
        int i = 0, len = (int) strlen(path->full);

#ifdef __linux__
        if(allow_user_switch && unprivu)
        {
            syscall(SYS_setresgid,0,0,-1);
            syscall(SYS_setresuid,0,0,-1);

            if (syscall(SYS_setresgid, unprivg, unprivg, -1) == -1)
            {
                send404(req);
                fprintf(stderr, "fileserver: error setting group, setgid() failed\n");
                return;
            }

            if (syscall(SYS_setresuid, unprivu, unprivu, -1) == -1)
            {
                send404(req);
                fprintf(stderr, "fileserver: error setting user, setuid() failed\n");
                return;
            }
        }
#endif

        s=duk_rp_url_decode( path->full, &len );

        /* SECURITY (F1): safepath() above ran on the *un-decoded* path, so a
           percent-encoded "%2e%2e" survived the traversal check and would
           escape the docroot once decoded here.  Re-normalize the decoded
           path and reject any escape before it is joined to map->val. */
        rp_sp_ = safepath(s);
        if( rp_sp_ == -2 )
        {
            free(s);
            send404(req);
            return;
        }
        if( rp_sp_ == -1 )
        {
            free(s);
            send400(req);
            return;
        }

        /* SECURITY: the request was routed here by prefix-matching the
           *raw* path, but the file served comes from the decoded and
           normalized path.  Those can differ ("/x/../y" arrives at the
           "/x" map but resolves to "/y"), which both skips the authMod
           check made on the decoded path below and reads s out of bounds
           when it is shorter than map->key.  Require the real prefix. */
        if( strncmp(s, map->key, keylen) )
        {
            free(s);
            send404(req);
            return;
        }

        /* authMod: check auth before serving any file.  It must see the
           same decoded path that is served, or an encoded spelling of a
           protected path would not be recognized as protected. */
        if(auth_mod_active)
        {
            duk_context *actx = server_thread[thrno]->ctx;
            int auth_result = auth_check_request(actx, req, -1, thrno, s);
            if(auth_result == 0)
            {
                free(s);
                return; /* denied — 403 or redirect already sent */
            }
            /* auth_result == 1 (allowed) or -1 (not protected): proceed */
        }

        strcpy(fn, map->val);

        /* redirect /mappeddir to /mappeddir/ */
        if ( !strcmp (s, map->key))
        {
            free(s);
            strcpy(fn, path->full);
            strcat(fn, "/");
            sendredir(req, fn);
            return;
        }
        /* don't look for /mappeddirEXTRAJUNK
           the next char after /reqdir must be a '/'
         */
        if( *(s + keylen) != '/')
        {
            free(s);
            send404(req);
            return;
        }
        strcpy(&fn[strlen(map->val)], s + keylen +1);

        free(s);

        /* zip-served roots: skip disk stat, dispatch to rp_sendfile (which
           routes to rp_sendfile_zip for :zip:/ paths). */
        if (rp_has_zip_payload == 1 && strncmp(fn, ":zip:/", 6) == 0)
        {
            rp_sendfile(req, fn, 0, NULL, 1, 0);
            return;
        }

#if defined(_WIN32) || defined(__APPLE__)
        /* The file system matches names without regard to case and (Windows) by 8.3
           short name ("INDEX~1.HTM").  A URL must name the file as it is
           spelled, as on the other platforms: otherwise one file answers
           to many paths, and a rule keyed on the path (authMod, a map
           entry) can be stepped around with another spelling. */
        if (!rpc_path_spelled_exactly(fn, strlen(map->val)))
        {
            send404(req);
            return;
        }
#endif
        if (stat(fn, &sb) == -1)
        {
            //need to send to rp_sendfile to remove any cached gz files
            if (compressibles)
                rp_sendfile(req, fn, 0, NULL, 1, 0);
            else
                send404(req);

            return;
        }
        mode = sb.st_mode & S_IFMT;

        if (mode == S_IFREG)
        {
            int i=0;

            for (;i<map->nheaders; i++)
            {
                evhtp_headers_add_header(req->headers_out, evhtp_header_new(map->hkeys[i], map->hvals[i], 0, 0));
            }

            rp_sendfile(req, fn, 0, &sb, 1, 0);
        }
        else if (mode == S_IFDIR)
        {
            /* add 11 for 'index.html\0' */
            char fnindex[strlen(fn) + 11];
            /* redirect if directory doesn't end in '/' */
            i = strlen(fn) - 1;

            if (fn[i] != '/')
            {
                /* Location is the request path plus '/'.  Stripping
                   map->val off the filesystem path instead dropped
                   map->key, so "/static/sub" redirected to "/sub/". */
                strcpy(fn, path->full);
                strcat(fn, "/");
                sendredir(req, fn);
                return;
            }
            strcpy(fnindex, fn);
            strcat(fnindex, "index.html");
            if (stat(fnindex, &sb) == -1)
            {
                /* try index.htm */
                fnindex[strlen(fnindex) - 1] = '\0';
                if (stat(fnindex, &sb) == -1)
                    dirlist(req, fn);
                else
                    rp_sendfile(req, fnindex, 0, &sb, 1, 0);
            }
            else
                rp_sendfile(req, fnindex, 0, &sb, 1, 0);
        }
        else
            send404(req);
    }
}

/* attach a file to the end of req->buffer_out */
static int attachfile(evhtp_request_t *req, char *fn)
{
    int fd = -1;
    ev_off_t filesize;
    struct stat newstat, *sb=&newstat;
    mode_t mode;

    if (stat(fn, sb) == -1)
    {
        return 0;
    }

    mode = sb->st_mode & S_IFMT;
    if (mode == S_IFREG)
    {
        if ((fd = open(fn, O_RDONLY)) == -1)
        {
            return 0;
        }
    }
    else
    {
        return 0;
    }

    filesize=(ev_off_t) sb->st_size;

    rp_evbuffer_add_file(req, fd, 0, filesize);
    return 1;
}

/* no check done, idx must be a duktape buffer*/
static void attachbuf(DHS *dhs, duk_idx_t idx)
{
    duk_size_t sz;
    const char *s;
    duk_context *ctx = dhs->ctx;
    int variant;

    //is it an external buffer?
    duk_inspect_value(ctx, idx);
    duk_get_prop_string(ctx, -1, "variant");
    variant = duk_get_int_default(ctx, -1, 0);
    duk_pop_2(ctx);

    if(variant == 2)
    {
        s = duk_get_buffer_data(ctx, idx, &sz);
        if (dhs->req->websock)
            /* req.body is an external duktape buffer aliased into
               req->buffer_in (update_req_vars, rampart-server.c:1814-1816).
               _ws_msg_fini drains buffer_in right after the JS callback
               returns (extern/libevhtp_ws/evhtp.c:2512); adding by reference
               would leave buffer_out pointing at freed bytes that the I/O
               thread later writev's. Copy. */
            evbuffer_add(dhs->req->buffer_out, s, (size_t)sz);
        else
            evbuffer_add_reference(dhs->req->buffer_out, s, (size_t)sz, NULL, NULL);
    }
    else if (duk_is_object(ctx, idx))
    /* Buffer object (Uint8Array, Node Buffer, ArrayBuffer, DataView). We
       can't zero-copy because the backing storage may be GC'd before
       libevent drains. duk_to_dynamic_buffer would go through a ToString
       coercion here (see duk_to_buffer_raw in duktape.c) which mangles
       binary bytes via UTF-8. Grab the raw bytes with duk_get_buffer_data
       and evbuffer_add (which copies immediately). */
    {
        s = duk_get_buffer_data(ctx, idx, &sz);
        evbuffer_add(dhs->req->buffer_out, s, (size_t)sz);
    }
    else
    /* Plain fixed/dynamic buffer — steal and free later */
    {
        duk_to_dynamic_buffer(ctx, idx, &sz);
        s = duk_steal_buffer(ctx, idx, &sz);
        evbuffer_add_reference(dhs->req->buffer_out, s, (size_t)sz, refcb, ctx);
    }
}

/*
    send auxbuf if exists
*/
static int sendmem(DHS *dhs)
{
    if(!dhs->bufpos)
        return 0;
    evbuffer_add_reference(dhs->req->buffer_out, dhs->auxbuf, dhs->bufpos, frefcb, NULL);
    dhs->auxbuf=NULL;
    dhs->bufpos=0;
    dhs->bufsz=0;
    return 1;
}

/* send a buffer or a string
   will send content of req.printf first
   if there is nothing to be sent, returns 0
*/
static int sendbuf(DHS *dhs)
{
    const char *s;
    duk_context *ctx = dhs->ctx;
    duk_size_t sz;
    int ret = 0;

    ret = sendmem(dhs);

    /* null, undefined or empty string */
    if( duk_is_null(ctx, -1) || duk_is_undefined(ctx, -1) ||
        ( duk_is_string(ctx, -1) && !duk_get_length(ctx, -1) )
      )
    {
        return ret;
    }

    if ( duk_is_buffer_data(ctx, -1) )
    {
        attachbuf(dhs, -1);
    }
    else
    /* duk_to_buffer does a copy of the string, so we'll just skip adding by reference and copy directly */
    {
        if(duk_is_string(ctx, -1) )
            s = duk_rp_utf8_lstring(ctx, -1, &sz);
        else if (duk_is_object(ctx, -1))
        {
            //duk_json_encode(ctx, -1);
            duk_rp_json_safe_encode(ctx, -1);
            s = duk_rp_utf8_lstring(ctx, -1, &sz);
        }
        else
            s= duk_rp_safe_to_utf8_lstring(ctx, -1, &sz);
        if(s)
        {
            /* allow string to start with '@' if escaped */
            if (*s == '\\' && *(s + 1) == '@')
            {
                s++;
                evbuffer_add(dhs->req->buffer_out,s,(size_t)sz-1);
            }
            else
                evbuffer_add(dhs->req->buffer_out,s,(size_t)sz);
        }
    }
    return 1;
}

static void sendws(DHS *dhs)
{
//    unsigned char      * outbuf;
    evhtp_request_t *req = dhs->req;
    uint8_t opcode = OP_TEXT;

    if(!req)
        return;

    if (duk_is_buffer_data(dhs->ctx, -1))
        opcode = OP_BIN;

    /* put everything into buffer_out */
    sendbuf(dhs);

    if(!evhtp_ws_add_header(req->buffer_out, opcode))
    {
        fprintf(stderr, "Error prepending header to websocket message\n");
        evbuffer_drain(req->buffer_out, evbuffer_get_length(req->buffer_out));
        return;
    }
    
    //unsigned char *    outbuf = evbuffer_pullup(req->buffer_out, -1);
    //size_t 	outlen = evbuffer_get_length(req->buffer_out); 
    //printf("%x %x %x %x outbuf = %*.s\n", outbuf[0], outbuf[1], outbuf[2], outbuf[3], (int)outlen-16, outbuf+16);
    //printf("buf='%.*s'\n", outlen, outbuf);

    evhtp_send_reply_body(req, req->buffer_out);
}

/* send the object by mime type
   fill evbuffers with appropriate data
   for websockets, just send using object/data on top of the stack
   This function does not remove the object/data from the top of
   the stack
*/
static evhtp_res obj_to_buffer(DHS *dhs)
{
    RP_MTYPES m;
    RP_MTYPES *mres;
    int gotdata = 0, gotct = 0, gotdate=0;
    duk_context *ctx = dhs->ctx;
    evhtp_res res = 200;
    const char *setkey=NULL, *accept=NULL;
    int docompress = compress_scripts;
    int complev=1;
    duk_double_t delay=0.0;

    if(!dhs->req)
        return 0;
    /* for websockets */
    if( dhs->req->cb_has_websock)
    {
            if(duk_is_null(ctx, -1) || duk_is_undefined(ctx, -1) )
                return 0; //0 means don't send reply via evhtp

            sendws(dhs);
            return 0;
    }


    if (duk_get_prop_string(ctx, -1, "headers"))
    {
        if (duk_is_object(ctx, -1) && !duk_is_array(ctx, -1) && !duk_is_function(ctx, -1))
        {
            duk_enum(ctx, -1, 0);
            while (duk_next(ctx, -1, 1))
            {
                const char *key, *val;

                if( duk_is_string(ctx, -2) )
                    key=duk_rp_utf8_string(ctx, -2);
                else
                    key=duk_rp_json_encode_utf8(ctx, -2);


                if (!strcasecmp(key, "content-type"))
                    gotct = 1;
                else if (!strcasecmp(key, "date"))
                    gotdate=1;

                if( duk_is_string(ctx, -1) )
                    val=duk_rp_utf8_string(ctx, -1);
                else if (duk_is_array(ctx, -1))
                {
                    duk_uarridx_t i=0,
                        len = (duk_uarridx_t) duk_get_length(ctx, -1);

                    for (;i<len;i++)
                    {
                        duk_get_prop_index(ctx, -1, i);
                        if (duk_is_string(ctx, -1))
                            val=duk_rp_utf8_string(ctx, -1);
                        else
                            val=duk_rp_json_encode_utf8(ctx, -1);
                        evhtp_headers_add_header(dhs->req->headers_out, evhtp_header_new(key, val, 1, 1));
                        duk_pop(ctx);
                    }
                    duk_pop_2(ctx);
                    continue;
                }
                else
                    val=duk_rp_json_encode_utf8(ctx, -1);

                evhtp_headers_add_header(dhs->req->headers_out, evhtp_header_new(key, val, 1, 1));

                duk_pop_2(ctx);
            }

            duk_pop(ctx); /* pop enum and headers obj */
        }
        else
        {
            printerr("server.start: callback -- \"headers\" parameter in return value must be set to an object (headers:{...})\n");
        }
    }
    duk_pop(ctx);

    if (duk_get_prop_string(ctx, -1, "status"))
    {
        res = (evhtp_res)duk_rp_get_int_default(ctx, -1,200);
        if (res < 100)
            res = 200;
    }
    duk_pop(ctx);

    if (duk_get_prop_string(ctx, -1, "compress"))
    {
        if (duk_is_boolean(ctx, -1))
        {
            if(duk_get_boolean(ctx, -1))
                docompress=1;
            else
                docompress=0;
        }
        else if (duk_is_number(ctx, -1))
        {
            complev = duk_get_int(ctx, -1);
            docompress=1;
            if (complev == 0)
                docompress=0;
            if (complev>10)
            {
                printerr("server.start: callback -- \"compress\" must be a Boolean or an Integer 1-10 (compression level)\n");
                complev=10;
            }
            else if (complev<0)
            {
                printerr("server.start: callback -- \"compress\" must be a Boolean or an Integer 1-10 (compression level)\n");
                docompress=0;
            }
        }
    }
    duk_pop(ctx);

    if (duk_get_prop_string(ctx, -1, "chunk"))
    {
        if (duk_is_boolean(ctx, -1))
        {
            // this is going to be set anyway in evhtp_send_reply_chunk_start and it is a suitable flag
            dhs->req->flags |= EVHTP_REQ_FLAG_CHUNKED;
        }
        else
        {
            printerr("server.start: callback -- \"chunk\" must be a Boolean\n");
        }
        docompress=0; //todo: support compression and chunking together.
    }
    duk_pop(ctx);

    if (duk_get_prop_string(ctx, -1, "chunkDelay"))
    {
        if(duk_is_number(ctx, -1))
            delay=duk_get_number(ctx, -1);
        else
            printerr("server.start: callback -- \"chunkDelay\" must be a positive Number\n");

        if(delay < 0)
        {
             printerr("server.start: callback -- \"chunkDelay\" must be a positive Number\n");
             delay=0.0;
        }
    }
    duk_pop(ctx);

    uint16_t sendfile_flags = 0;
    if (duk_get_prop_string(ctx, -1, "noRangeCap"))
    {
        if (duk_is_boolean(ctx, -1) && duk_get_boolean(ctx, -1))
            sendfile_flags |= SENDFILE_NO_RANGE_CAP;
    }
    duk_pop(ctx);
    if (duk_get_prop_string(ctx, -1, "noAcceptRanges"))
    {
        if (duk_is_boolean(ctx, -1) && duk_get_boolean(ctx, -1))
            sendfile_flags |= SENDFILE_NO_ACCEPT_RANGES;
    }
    duk_pop(ctx);

    duk_enum(ctx, -1, 0);
    while (duk_next(ctx, -1, 1))
    {
        const char *key = duk_to_string(ctx, -2);

        if( !strcmp(
            key, "headers") || !strcmp(key, "chunk") ||
            !strcmp(key, "chunkDelay") ||!strcmp(key, "status") ||
            !strcmp(key, "compress") || !strcmp(key, "noRangeCap") ||
            !strcmp(key, "noAcceptRanges")
        ){
            duk_pop_2(ctx);
            continue;
        }

        m.ext = (char *) key;

        if (gotdata)
            goto opterr;

        mres = bsearch(&m, allmimes, n_allmimes, sizeof(RP_MTYPES), compare_mtypes);
        if (mres)
        {
            const char *d;

            gotdata = 1;
            setkey=m.ext;
            if (!gotct)
                add_content_type_with_charset(dhs->req, mres->mime);

            if(!gotdate)
                setdate_header(dhs->req,0);
            /* if data is a string and starts with '@', its a filename */
            if (duk_is_string(ctx, -1) && ((d = duk_get_string(ctx, -1)) || 1) && *d == '@')
            {
                if(dhs->bufpos)
                {
                    sendmem(dhs);
                    attachfile(dhs->req, (char *)d+1);
                }
                else
                {
                    rp_sendfile(dhs->req, (char *)d+1, 1, NULL, 0, sendfile_flags);
                    return (0);
                }
            }
            else if (dhs->req->flags & EVHTP_REQ_FLAG_CHUNKED && duk_is_function(ctx, -1) )
            {
                duk_remove(ctx, -3);//enum
                duk_push_number(ctx, delay);
                duk_replace(ctx, -3);//key
                //leave function (val) on top
                return res;
            }
            else
                sendbuf(dhs); /* send buffer or string contents at idx=-1 */

            duk_pop_2(ctx);
            continue;
        }
        else
        {
            const char *bad_option = duk_to_string(ctx, -2);
            //char estr[20 + strlen(bad_option)];
            printerr( "WARNING: Invalid key in return object '%s'\n", bad_option);
            //sprintf(estr, "unknown option '%s'", bad_option);
            //send500(dhs->req, estr);
            duk_pop_2(ctx);
            continue;
            //return (0);
        }

        opterr:
            printerr( "WARNING: Data already set from '%s', '%s=\"%s\"' is redundant.\n", setkey, m.ext, duk_to_string(ctx, -1));
            //RP_THROW(ctx, "Data already set from '%s', \"%s\" is redundant.\n", m.ext, duk_get_string(ctx, -2));
            duk_pop_2(ctx);
            return (res);
    }
    duk_pop(ctx);

    // allow script to return just status:404 without content
    if(!gotdata && res==404)
    {
        send404(dhs->req);
        return 0;
    }

    if(docompress)
    {
        accept = evhtp_kv_find(dhs->req->headers_in,"Accept-Encoding");
        if(accept && strcasestr(accept, "gzip"))
        {
            int len = compress_resp(dhs->req, complev, NULL);
            if(len)
                evhtp_headers_add_header(dhs->req->headers_out, evhtp_header_new("Content-Encoding", "gzip", 0, 0));
        }
    }
    return (res);
}

/* ***************  copy between stacks - functions for server ********* */
// other copy-between-stack functions are in rampart-threads.c

/* copy a single function given as callback to all stacks
   To be called multiple times for each function on the
   stack, and must be called in order of functions appearance
   on main_ctx stack
*/
static void copy_cb_func(DHS *dhs, int nt)
{
    void *bc_ptr;
    duk_size_t bc_len;
    int i = 0;
    duk_context *ctx = dhs->ctx;
    duk_idx_t fidx;
    duk_get_prop_index(ctx, 0, (duk_uarridx_t) dhs->func_idx);
    fidx=duk_get_top_index(ctx);
    duk_get_prop_string(ctx, fidx, "name");

    if (!strncmp(duk_get_string(ctx, -1), "bound ", 6))
    {
        printerr("Fatal Error: server cannot copy a bound function to threaded stacks\n");
        exit (1);
    }
    duk_pop(ctx);

    if (duk_get_prop_string(ctx, fidx, DUK_HIDDEN_SYMBOL("is_global")) && duk_get_boolean(ctx, -1))
    {
        const char *name;
        duk_pop(ctx); //true

        duk_get_prop_string(ctx, fidx, "name"); //returns empty string if property not there (unlike every other usage of get_prop_string)
        name = duk_get_string(ctx, -1);
        duk_pop(ctx);

        if(!name || !strlen(name))
        {
            duk_get_prop_string(ctx, fidx, "fname"); //it has already been copied and wrapped in c function
            name = duk_get_string(ctx, -1);
            duk_pop(ctx);
        }

        /* use the global name only if it refers to this function
           (var f = function g(){} is global "f", not "g") */
        if (name && strlen(name))
        {
            duk_get_global_string(ctx, name);
            if(!duk_strict_equals(ctx, -1, fidx))
                name = NULL;
            duk_pop(ctx);
        }

        if (name && strlen(name))
        {
            for (i = 0; i < nt; i++)
            {
                duk_context *tctx = server_thread[i]->htctx;

                duk_get_global_string(tctx, name); //put already copied function on stack
                if(duk_is_undefined(tctx, -1))
                {
                    printerr("Fatal Error, function '%s' not found in current JavaScript environment\n", name);
                    exit (1);
                }
                duk_push_string(tctx, name);       //add fname property to function
                duk_put_prop_string(tctx, -2, "fname");
                duk_put_prop_index(tctx, 0, (duk_uarridx_t) dhs->func_idx);
            }
            //and again for websockets ctx
            for (i = 0; i < nt; i++)
            {
                duk_context *tctx = server_thread[i]->wsctx;

                duk_get_global_string(tctx, name); //put already copied function on stack
                duk_push_string(tctx, name);       //add fname property to function
                duk_put_prop_string(tctx, -2, "fname");
                duk_put_prop_index(tctx, 0, (duk_uarridx_t) dhs->func_idx);
            }

            duk_push_string(ctx, name); //add fname property to function in ctx as well
            duk_put_prop_string(ctx, fidx, "fname");
            duk_remove(ctx,fidx);
            return; /* STOP HERE */
        }
        /* anonymous (var f = function(){}): no global name, copy as bytecode below */
    }
    else
        duk_pop(ctx); //is_global value
    /* TODO: consolidate all the various bcfunc code here and in rampart-thread.c */
    // in case we have an already copied function and are copying grandchild-thread's stack
    if( duk_has_prop_string(ctx, fidx, DUK_HIDDEN_SYMBOL("bcfunc")) )
    {
        const char *name;
        void *buf, *bc_ptr;
        duk_size_t bc_len;

        duk_get_prop_string(ctx, fidx, "fname");
        name=duk_get_string(ctx, -1);
        duk_pop(ctx);

        duk_get_prop_string(ctx, fidx, DUK_HIDDEN_SYMBOL("bcfunc"));
        bc_ptr = duk_get_buffer_data(ctx, -1, &bc_len);     //get pointer to bytecode

        for (i = 0; i < nt; i++)
        {
            duk_context *tctx = server_thread[i]->htctx;
            buf = duk_push_fixed_buffer(tctx, bc_len);          //make a buffer in thread ctx
            memcpy(buf, (const void *)bc_ptr, bc_len);          //copy bytecode to new buffer

            /* convert bytecode to a function in tctx */
            duk_load_function(tctx);

            /* use wrapper c_func, store name and converted function in its properties */
            duk_push_c_function(tctx, duk_rp_bytefunc, DUK_VARARGS); //put our wrapper function on stack
            duk_push_string(tctx, name);                             // add desired function name (as set in global stash above)
            duk_put_prop_string(tctx, -2, "fname");
            duk_pull(tctx, -2);                                      // add actual function.
            duk_put_prop_string(tctx, -2, "func");
            duk_put_prop_index(tctx, 0, (duk_uarridx_t) dhs->func_idx);
        }

        for (i = 0; i < nt; i++)
        {
            duk_context *tctx = server_thread[i]->wsctx;

            buf = duk_push_fixed_buffer(tctx, bc_len);          //make a buffer in thread ctx
            memcpy(buf, (const void *)bc_ptr, bc_len);          //copy bytecode to new buffer

            /* convert bytecode to a function in tctx */
            duk_load_function(tctx);
            /* use wrapper c_func, store name and converted function in its properties */
            duk_push_c_function(tctx, duk_rp_bytefunc, DUK_VARARGS); //put our wrapper function on stack
            duk_push_string(tctx, name);                             // add desired function name (as set in global stash above)
            duk_put_prop_string(tctx, -2, "fname");
            duk_pull(tctx, -2);                                      // add actual function.
            duk_put_prop_string(tctx, -2, "func");
            duk_put_prop_index(tctx, 0, (duk_uarridx_t) dhs->func_idx);
        }
        duk_pop_2(ctx); //bytecode and fidx

        /* Stop here */
        return;
    }

    /* CONTINUE HERE */
    /* if function is not global (i.e. map:{"/":function(req){...} } */
    duk_dup(ctx, fidx);
    duk_dump_function(ctx);
    bc_ptr = duk_get_buffer_data(ctx, -1, &bc_len);
    duk_dup(ctx, fidx); /* on top of stack for rpthr_copy_obj */
    /* load function into each of the thread contexts at same position */
    for (i = 0; i < nt; i++)
    {
        duk_context *tctx = server_thread[i]->htctx;
        void *buf = duk_push_fixed_buffer(tctx, bc_len);
        memcpy(buf, (const void *)bc_ptr, bc_len);
        duk_load_function(tctx);
        rpthr_copy_obj(ctx, tctx, 0, 0);
        rpthr_clean_obj(ctx, tctx);
        duk_put_prop_index(tctx, 0, (duk_uarridx_t)dhs->func_idx); //put it in same position in array as main_ctx
    }
    //and again for websockets ctx
    for (i = 0; i < nt; i++)
    {
        duk_context *tctx = server_thread[i]->wsctx;
        void *buf = duk_push_fixed_buffer(tctx, bc_len);
        memcpy(buf, (const void *)bc_ptr, bc_len);
        duk_load_function(tctx);
        rpthr_copy_obj(ctx, tctx, 0, 0);
        rpthr_clean_obj(ctx, tctx);
        duk_put_prop_index(tctx, 0, (duk_uarridx_t)dhs->func_idx); //put it in same position in array as main_ctx
    }

    duk_pop_2(ctx);
    duk_remove(ctx,fidx);
}

static void copy_mod_func(duk_context *ctx, duk_context *tctx, duk_idx_t idx)
{
    const char *modname;

    duk_get_prop_index(ctx, 0, (duk_uarridx_t)idx);

    if( duk_get_prop_string(ctx,-1,"module") )
    {
        modname=duk_get_string(ctx,-1);
        duk_pop_2(ctx);

        duk_push_object(tctx);
        duk_push_string(tctx,modname);
        duk_put_prop_string(tctx,-2,"module");
        duk_put_prop_index(tctx, 0, (duk_uarridx_t)idx);
        return;
    }
    duk_pop(ctx);

    if( duk_get_prop_string(ctx,-1,"modulePath") )
    {
        modname=duk_get_string(ctx,-1);
        duk_pop_2(ctx);

        duk_push_object(tctx);
        duk_push_string(tctx,modname);
        duk_put_prop_string(tctx,-2,"modulePath");
        duk_put_prop_index(tctx, 0, (duk_uarridx_t)idx);
        return;
    }
    duk_pop(ctx);//should never get here
}


/* struct to pass to http_dothread
   containing all relevant vars */
#define DHR struct duk_rp_http_thread_req_s
DHR
{
//    volatile evhtp_request_t  *req;               // current libevhtp_ws request
    volatile DHS      *dhs;               // current rampart http request
    int               reader;
    int               writer;
    int               subreader;
    int               subwriter;
    int               thread_num;        // to transfer thread_local_thread_num to sub_pthread (which is still the same rpthread)
    int               server_thread_num; // same for thread_local_server_thread_num
    pthread_t         script_runner;     // our script running subthread
    uint8_t           have_timeout;      // whether scriptTimeout was set
    uint8_t           have_subthread;    // whether subthread is running.

#ifdef RP_TIMEO_DEBUG
    pthread_t par;
#endif
};

duk_ret_t glob_finalizer(duk_context *ctx)
{
    if(duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("globs") ) )
    {
        char **globs = (char **)duk_get_pointer(ctx, -1);
        duk_pop(ctx);
        duk_del_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("globs") );
        if(globs)
        {
            int i=0;
            char *g;
            while( (g=globs[i]) )
            {
                free(g);
                i++;
            }
            free(globs);
        }
    }
    return 0;
}


/*  CALLBACK LOGIC:

      http_callback
      |-> http_thread_callback
      |   |-> http_dothread -> Call js func. If there is a timeout set, this function will be in its own thread
*/

/* get the function, whether its a function or a (module) object containing the function */

static int getfunction(DHS *dhs){
    int ret=1;
    duk_context *ctx=dhs->ctx;
    duk_get_prop_index(ctx, 0, (duk_uarridx_t)(dhs->func_idx) );
    //printf("in getfunction() duk_get_prop_index(ctx, 0, %d)\n", (int) dhs->func_idx);
    //safeprettyprintstack(ctx);
    if( !duk_is_function(ctx, -1) ) {
        //printf("duk_get_prop_string(ctx, -1, '%s') -- at stack:\n", dhs->module_name);
        //prettyprintstack(ctx);
        duk_get_prop_string(ctx, -1, dhs->module_name);
        duk_remove(ctx, -2); /* the module object */
        if(!duk_is_function(ctx, -1)) {
            if(duk_is_object(ctx, -1)){
                //printf("path = %s, pathlen = %d, subpath = '%s'\n", dhs->reqpath, dhs->pathlen, dhs->reqpath + dhs->pathlen);
                char *s, **globs=NULL;
                /* if pathlen == 0, then the length is variable.  All we
                   can do is go backwards to the last '/'.  This means
                   for glob and regex, only '/file.html' can be matched.
                   Otherwise '/path/file.html' can also be matched.
                */
                if(dhs->pathlen)
                    s = dhs->reqpath + dhs->pathlen -1;
                else
                    s = strrchr(dhs->reqpath, '/');

                /* check for and/or set up any pseudo-globs (only match 'path*' where '*' is last char) */
                if(duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("globs") ) )
                {
                    globs = (char **)duk_get_pointer(ctx, -1);
                    duk_pop(ctx);
                }
                else
                {
                    const char *key;
                    duk_size_t keyl;
                    int nglobs=0;

                    duk_pop(ctx); //undefined from duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("globs") )
                    duk_enum(ctx, -1, 0);
                    while (duk_next(ctx,-1,1))
                    {
                        key=duk_get_lstring(ctx, -2, &keyl);
                        if( key[keyl-1] == '*' ) {
                            REMALLOC(globs, (2 + nglobs) * sizeof(char *) );
                            globs[nglobs]=strdup(key);
                            globs[nglobs+1]=NULL; //terminate list
                            nglobs++;
                        }
                        duk_pop_2(ctx);
                    }
                    duk_pop(ctx);//enum
                    duk_push_pointer(ctx, globs);
                    duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("globs") );
                    // finalizer is not running on reload of module.  Perhaps there's another ref?
                    // it is being run inside getmod() below instead.
                    duk_push_c_function(ctx, glob_finalizer, 1);
                    duk_set_finalizer(ctx, -2);
                }

                //printf("checking for key '%s'\n", s);
                if (!s)
                /* this will never happen */
                {
                    s = dhs->reqpath;
                    if(!duk_get_prop_string(ctx, -1, s))
                    {
                        duk_pop(ctx);
                        ret=0;
                    }
                }
                else if(duk_has_prop_string(ctx, -1, s))
                {
                    duk_get_prop_string(ctx, -1, s);
                    duk_remove(ctx, -2);
                    //printf("1 got key '%s'\n", s);
                }
                else if(duk_has_prop_string(ctx, -1, s+1))
                {
                    duk_get_prop_string(ctx, -1, s+1);
                    duk_remove(ctx, -2);
                    //printf("2 got key '%s'\n", s+1);
                }
                else if(globs)
                {
                    int i=0, matched=0;;
                    char *key;
                    while( (key=globs[i]) )
                    {
                        size_t keyl = strlen(key)-1;
                        if( ! strncmp( s+1, key, keyl) || ! strncmp( s, key, keyl) )
                        {
                            duk_get_prop_string(ctx, -1, key);
                            matched=1;
                            break;
                        }
                        i++;
                    }
                    if(!matched)
                    {
                        duk_pop(ctx);
                        ret=0;
                    }
                }
                else
                {
                    duk_pop(ctx);
                    ret=0;
                    //printf("FAILED TO GET KEY %s\n", s);
                }
            }
            else
            {
                //printf("duk_is_object == false\n");
                duk_pop(ctx);
                ret=0;
            }
        }
        //else printf("getfunction: inner isfunction\n");
    }
    //else printf("getfunction: outer isfunction\n");
    return ret;
}

static void clean_reqobj(duk_context *ctx, int has_content, int keepreq)
{
    if(has_content == -1)
        return;

    duk_get_global_string(ctx, DUK_HIDDEN_SYMBOL("reqobj"));

    if(!keepreq)
    {
        if(duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("evreq")))
        {
            duk_pop(ctx);
            duk_push_pointer(ctx, (void*) NULL);
            duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("evreq"));
        }
        else
            duk_pop(ctx);
    }

    if(duk_get_prop_string(ctx, -1, "body"))
    {
        if(duk_is_buffer_data(ctx, -1))
        {
            int variant;

            //is it an external buffer?
            duk_inspect_value(ctx, -1);
            duk_get_prop_string(ctx, -1, "variant");
            variant = duk_get_int_default(ctx, -1, 0);
            duk_pop_2(ctx);

            if(variant == 2)
                duk_config_buffer(ctx, -1, NULL, 0);
        }
    }
    duk_pop(ctx);//body

    if(has_content)
    {
        if(duk_get_prop_string(ctx, -1, "postData"))
        {
            if(duk_get_prop_string(ctx, -1, "content"))
            {
                if(duk_is_array(ctx,-1))
                {
                    int i=0, len= duk_get_length(ctx, -1);
                    while (i<len)
                    {
                        duk_get_prop_index(ctx, -1, (duk_uarridx_t)i);
                        if(duk_is_object(ctx, -1) && duk_has_prop_string(ctx, -1, "content") )
                        {
                            duk_get_prop_string(ctx, -1, "content");
                            if(duk_is_buffer_data(ctx, -1))
                            {
                                int variant;

                                //is it an external buffer?
                                duk_inspect_value(ctx, -1);
                                duk_get_prop_string(ctx, -1, "variant");
                                variant = duk_get_int_default(ctx, -1, 0);
                                duk_pop_2(ctx);

                                if(variant == 2) //yes, so null out buffer
                                    duk_config_buffer(ctx, -1, NULL, 0);
                            }
                            duk_pop(ctx);//content
                        }
                        duk_pop(ctx);//array member
                        i++;
                    }
                }
                else if (duk_is_buffer_data(ctx, -1))
                {
                    int variant;

                    //is it an external buffer?
                    duk_inspect_value(ctx, -1);
                    duk_get_prop_string(ctx, -1, "variant");
                    variant = duk_get_int_default(ctx, -1, 0);
                    duk_pop_2(ctx);

                    if(variant == 2)
                        duk_config_buffer(ctx, -1, NULL, 0);
                }
            }
            duk_pop(ctx);//content or undefined
        }
        duk_pop(ctx);//postData
    }

    duk_pop(ctx);//reqobj
}

#define CHUNKPTR struct chunk_pointer_s

CHUNKPTR {
    duk_context *ctx;
    void *this_heap_ptr; //the JS request (this from req.chunkSend)
    DHS *dhs;
    unsigned int count;
    duk_double_t delay;
    struct timespec start_time;
};

#define DEFERPTR struct defer_pointer_s

DEFERPTR {
    duk_context *ctx;
//    void *this_heap_ptr; //the JS request (this from req.chunkSend)
    DHS *dhs;
    evhtp_request_t *req;
};


static duk_ret_t send_chunk_chunkend(duk_context *ctx, int end) {
    struct evbuffer * buffer = evbuffer_new();
    evhtp_request_t *req=NULL;
    DHS *dhs;

    duk_push_this(ctx); //idx == 1

//printstack(ctx);

    if(!duk_get_global_string(ctx, DUK_HIDDEN_SYMBOL("dhs")))
    {
        printerr("server.start - req.chunkSend - internal error line %d\n",__LINE__);
        duk_push_false(ctx);
        return 1;
    }
    dhs=duk_get_pointer(ctx, -1);
    duk_pop(ctx);

    if(duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("evreq")) )
        req = duk_get_pointer(ctx, -1);

    duk_pop(ctx);

//printf("in send_chunk, req=%p\n", req);

    if(req)
    {
        if(!end || ( !duk_is_undefined(ctx,0) && !duk_is_null(ctx, 0)) )
        {
            const char *d;

            duk_pull(ctx, 0);

            if (duk_is_string(ctx, -1) && ((d = duk_get_string(ctx, -1)) || 1) && *d == '@')
            {
                if(dhs->bufpos)
                {
                    sendmem(dhs);
                    attachfile(dhs->req, (char *)d+1);
                }
                else
                    rp_sendfile(dhs->req, (char *)d+1, 1, NULL, 0, 0);

                evhtp_send_reply_chunk(req, dhs->req->buffer_out);
                dhs->freeme=1;
            }
            else
            {

                if(sendbuf(dhs))
                {
                    evhtp_send_reply_chunk(req, dhs->req->buffer_out);
                    dhs->freeme=1;
                }
                //else dhs->freeme=0;//this flags setTimeout to repeat.

            }
        }

        if(end)
        {
            evhtp_connection_unset_hook(req->conn, evhtp_hook_on_write);
            evhtp_send_reply_chunk_end(req);
            duk_del_prop_string(ctx, 1, DUK_HIDDEN_SYMBOL("evreq"));
            dhs->freeme=1;
        }

        duk_push_true(ctx);
    }
    else
        duk_push_false(ctx);

    evhtp_safe_free(buffer, evbuffer_free);
    return 1;
}

static duk_ret_t send_chunk(duk_context *ctx)
{
    return send_chunk_chunkend(ctx, 0);
}

static duk_ret_t send_chunk_end(duk_context *ctx)
{
    return send_chunk_chunkend(ctx, 1);
}

// invalidate this dhs in duktape, but possibly keep the struct around for the next chunk.
#define invalidatedhs do {\
    /* invalidate dhs so no other libevhtp event can use it */\
    duk_push_pointer(ctx, (void*)NULL);\
    duk_put_global_string(ctx, DUK_HIDDEN_SYMBOL("dhs"));\
    /* free server buffer for next chunk */\
    if(dhs && dhs->auxbuf){\
        free(dhs->auxbuf);\
        dhs->bufsz = dhs->bufpos = 0;\
        dhs->auxbuf=NULL;\
    }\
} while (0)


/* this is called from within duk_rp_set_to.
   It is possible, if client disconnect, it will be
   called after chunkp, req & dhs have all been freed   */
int setdhs(void *arg, int is_post)
{
    CHUNKPTR *chunkp = (CHUNKPTR *)arg;
    DHS *dhs = NULL;
    duk_context *ctx = NULL;
    char reqobj_tempname[24];

    /* chunkp with dhs->ctx and dhs->req  may be invalid, if freed
       in chunk_finalize so we need to get our ctx from the source   */
    ctx = server_thread[thread_local_server_thread_num]->ctx;
    //printf("got ctx from tno = %d\n", thread_local_server_thread_num);
    /* check that chunkp is valid.  If temp reference to
       saved js req is gone, then it was freed in chunk_finalize   */
    duk_push_global_object(ctx);
    sprintf(reqobj_tempname,"\xFFreq_%p", chunkp);
    if(duk_has_prop_string(ctx, -1, reqobj_tempname))
    {
        dhs = chunkp->dhs;
        if(dhs)            /* NULL until the first write callback */
            ctx = dhs->ctx;
    }
    duk_pop(ctx);

    if(!dhs || !ctx)
        return 0;

    if(is_post)//called after the JS callback
    {
        if(!dhs->freeme)
            return 1; // nothing was sent, do it again after another timeout.
                      // the libevhtp write callback will not be fired since nothing was sent.
        invalidatedhs;
        return 0;//don't repeat.
    }
    else //called before the JS callback
    {
        if(dhs->req)
        {
            dhs->freeme=0;// this will be changed to 1 if data is sent;
            evbuffer_drain(dhs->req->buffer_out, -1);
        }
        else
        {
            invalidatedhs;
            return 0; //don't do JS callback
        }
        /* for req.printf, chunkSend, etc called from the JS chunk callback */
        duk_push_pointer(ctx, (void*)dhs);
        duk_put_global_string(ctx, DUK_HIDDEN_SYMBOL("dhs"));
    }
    return 1;
}

// insert chunk callback function into loop using setTimeout
static evhtp_res rp_chunk_callback(evhtp_connection_t * conn, void * arg)
{
    CHUNKPTR *chunkp = (CHUNKPTR *) arg;
    evhtp_request_t *req=NULL;
    duk_context *ctx = chunkp->ctx;
    DHS *dhs=NULL;
    struct timespec now;
    duk_double_t timediff_ms = 0.0;

    /* this is the JS req object */
    duk_push_heapptr(ctx, chunkp->this_heap_ptr);

    /* first chunk, set up a dhs struct */
    if(!chunkp->dhs)
    {
        /* minimum dhs required for req.printf et al */
        REMALLOC(dhs, sizeof(DHS));
        dhs->ctx = ctx;
        dhs->auxbuf = NULL;
        dhs->bufsz = 0;
        dhs->bufpos = 0;

        chunkp->dhs=dhs;

        if(duk_get_prop_string(chunkp->ctx, -1, DUK_HIDDEN_SYMBOL("evreq")) )
            dhs->req = req = duk_get_pointer(chunkp->ctx, -1);
        duk_pop(ctx);

    }
    else
    {
        dhs=chunkp->dhs;
        req=dhs->req;
    }

    if(!req)
    {
        duk_pop(ctx); // JS req object from heapptr
        return EVHTP_RES_OK;
    }

    chunkp->count++;
    duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("chunk_cb"));
    duk_insert(ctx, 0);

    if(chunkp->delay > 0.0)
    {
        if( chunkp->start_time.tv_sec)
        {
            clock_gettime(CLOCK_MONOTONIC, &now);

            //add next time to our clock.  That is the time we were aiming for.
            timespec_add_ms(&chunkp->start_time, chunkp->delay);

            //get the actual amount of time
            timediff_ms = chunkp->delay + timespec_diff_ms(&now, &chunkp->start_time);

            /* we may need to skip "frames", but will attempt to keep the timing */
            while( timediff_ms > chunkp->delay)
            {
                timespec_add_ms(&chunkp->start_time, chunkp->delay);
                timediff_ms -= chunkp->delay;
            }

        }
        else //set target time from clock once, then keep schedule by adding the delay.
            clock_gettime(CLOCK_MONOTONIC, &chunkp->start_time);

        duk_push_number(ctx, (chunkp->delay -( (timediff_ms>0.0)? timediff_ms : 0.0) ) );
    }
    else
        duk_push_number(ctx, chunkp->delay);

    duk_insert(ctx, 1);

    // keep JS req object at position 2
    // duk_pop(ctx); // JS req object from heapptr

    // put count into the req object
    duk_push_number(ctx, (double) chunkp->count);
    duk_put_prop_string(ctx, -2, "chunkIndex");
    duk_rp_set_to(ctx, 0, "server callback return value - chunking function", setdhs, chunkp);
    duk_set_top(ctx, 0);
    return EVHTP_RES_OK;
}


// libevhtp finisher callback for chunking
static evhtp_res chunk_finalize(struct evhtp_connection *conn, void * arg)
{
    CHUNKPTR *chunkp = (CHUNKPTR *) arg;
    DHS *dhs=NULL;
    evhtp_request_t *req=NULL;
    duk_context *ctx=NULL;
    char reqobj_tempname[24];

    if(!chunkp || !chunkp->ctx)
        return EVHTP_RES_OK;

    if(!chunkp->dhs)
    {
        /* The client left before the first write, so no dhs was ever
           attached.  Returning here leaked chunkp and the saved JS req
           object (whose evreq pointed at this freed request), and left
           our hooks in place.  Clean up instead. */
        if(conn)
        {
            evhtp_connection_unset_hook(conn, evhtp_hook_on_write);
            evhtp_connection_unset_hook(conn, evhtp_hook_on_connection_fini);
            evhtp_connection_unset_hook(conn, evhtp_hook_on_request_fini);
        }
        duk_push_global_object(chunkp->ctx);
        sprintf(reqobj_tempname,"\xFFreq_%p", chunkp);
        duk_del_prop_string(chunkp->ctx, -1, reqobj_tempname);
        duk_pop(chunkp->ctx);
        free(chunkp);
        return EVHTP_RES_OK;
    }

    dhs = chunkp->dhs;
    ctx = chunkp->ctx;

    if(chunkp->dhs)
        req=chunkp->dhs->req;

    if(req)
    {
        evhtp_connection_unset_hook(req->conn, evhtp_hook_on_write);
        // make sure we do this only once
        evhtp_connection_unset_hook(req->conn, evhtp_hook_on_connection_fini);
        evhtp_connection_unset_hook(req->conn, evhtp_hook_on_request_fini);
    }

    duk_push_heapptr(ctx, chunkp->this_heap_ptr);
    duk_push_pointer(ctx, NULL);
    duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("evreq"));
    duk_pop(ctx);

    invalidatedhs;
    free(dhs);
    // mark the request null in case of a delayed callback in rp_chunk_callback/setdhs
    chunkp->dhs=NULL;

    /* remove saved reference to JS req object */
    duk_push_global_object(ctx);
    sprintf(reqobj_tempname,"\xFFreq_%p", chunkp);
    duk_del_prop_string(ctx, -1, reqobj_tempname);
    duk_pop(ctx);

    free(chunkp);
    return EVHTP_RES_OK;
}

static duk_ret_t rp_post_req(duk_context *ctx)
{
    evhtp_request_t *req=NULL;

    if(duk_get_prop_string(ctx, 0, DUK_HIDDEN_SYMBOL("evreq")) )
        req = duk_get_pointer(ctx, -1);
    duk_pop(ctx);

    if(req)
    {
        evhtp_send_reply_chunk_end(req);
    }
    return 0;
}

static duk_ret_t rp_post_defer(duk_context *ctx)
{
    DHS *dhs;
    evhtp_res res = 200;

    duk_get_prop_string(ctx, 0, DUK_HIDDEN_SYMBOL("defer_dhs") );
    dhs=duk_get_pointer(ctx, -1);
    duk_pop(ctx);

    if(!dhs)
        return 0;

    /* Refresh dhs->ctx — the worker thread that registered this dhs
       may have had its ctx replaced via redo_ctx (script timeout),
       leaving dhs->ctx dangling.  The finalizer ctx is current. */
    dhs->ctx = ctx;

    /* Null the hidden symbol BEFORE freeing dhs (same UAF guard as
       defer_reply — obj_to_buffer can trigger GC which can re-enter
       this finalizer for an unrelated object that happened to alias
       this dhs in glibc's tcache). */
    duk_push_pointer(ctx, NULL);
    duk_put_prop_string(ctx, 0, DUK_HIDDEN_SYMBOL("defer_dhs"));

    /* Tell defer_finalize this dhs is gone, as defer_reply does.  Without
       it, a req object finalized without a reply (GC, or heap destruction
       after a script timeout) freed dhs while deferp->dhs still pointed
       at it, and the later connection-fini hook wrote into freed memory. */
    {
        DEFERPTR *deferp = (DEFERPTR*)dhs->aux;
        if(deferp)
            deferp->dhs = NULL;
    }

    //we never replied and var req is out of scope
    duk_push_object(ctx);
    duk_push_null(ctx);
    duk_put_prop_string(ctx, -2, "text");//send empty text

    res = obj_to_buffer(dhs);
    if (res)
        sendresp(dhs->req, res, 0);

    if(dhs->auxbuf)
        free(dhs->auxbuf);
    free(dhs);

    return 0;

}

/*
    invalidate req after disconnect
    This might happen before or after rp_post_defer,
    but BOTH will happen.
*/
static evhtp_res defer_finalize(struct evhtp_connection *conn, void * arg)
{
    DEFERPTR *deferp = (DEFERPTR*)arg;
    DHS *dhs=deferp->dhs;

    evhtp_request_t *req=deferp->req;

    if(dhs)
    {
        dhs->req=NULL;
        dhs->aux=NULL;
    }

    if(req)
    {
        evhtp_connection_unset_hook(req->conn, evhtp_hook_on_connection_fini);
        evhtp_connection_unset_hook(req->conn, evhtp_hook_on_request_fini);
    }

    free(deferp);

    return EVHTP_RES_OK;
}

static duk_ret_t defer_reply(duk_context *ctx)
{
    DHS *dhs;
    evhtp_res res = 200;
    DEFERPTR *deferp;

    duk_push_this(ctx);
    duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("defer_dhs") );
    dhs=duk_get_pointer(ctx, -1);
    duk_pop(ctx);

    if(!dhs)
        RP_THROW(ctx, "request is no longer valid (was reply already sent?)");

    /* Null the hidden symbol on the JS req object BEFORE freeing dhs.
       obj_to_buffer below does many duktape API calls (duk_enum,
       duk_get_prop_string, etc.) that can trigger mark-and-sweep.
       If GC processes the finalize list mid-way and a finalizer
       (rp_post_defer) reads this hidden symbol after the free has
       happened, it would dereference a freed pointer.  Nulling first
       eliminates the UAF window.  Stack at this point: [reply_obj, this]
       — `this` is at -1. */
    duk_push_pointer(ctx, NULL);
    duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("defer_dhs"));
    duk_pop(ctx);  /* pop `this` so the stack matches the original layout */

    deferp = (DEFERPTR*)dhs->aux;

    if(deferp)
    {
        // mark dhs as destroyed for finalizer above
        deferp->dhs=NULL;
    }

    duk_pull(ctx, 0);
    res = obj_to_buffer(dhs);
    duk_pop(ctx);

    if (res)
        sendresp(dhs->req, res, 0);

    if(dhs->auxbuf)
        free(dhs->auxbuf);
    free(dhs);

    return 0;
}

__thread DHR *local_dhr=NULL; 

#ifdef _WIN32
/* set when this thread's handler was unwound at its scriptTimeout deadline
   (rp_server_timeout_cb) */
static __thread int rp_script_timed_out = 0;
#endif

static void *http_dothread(void *arg)
{
    DHR *dhr = (DHR *)arg;
    DHS *dhs = (DHS*)dhr->dhs;
    evhtp_request_t *req = dhs->req;
    duk_context *ctx=dhs->ctx;
    evhtp_res res = 200;
    int eno, has_content=-1;
    duk_idx_t req_idx, func_idx, reply_idx=-1;
    DHS *dhs_beginfunc=NULL, *dhs_endfunc=NULL;

//need to do this again as this is a separate thread and it is reused
#ifdef __linux__
    if(allow_user_switch && unprivu)
    {
        syscall(SYS_setresgid,0,0,-1);
        syscall(SYS_setresuid,0,0,-1);
        if (syscall(SYS_setresgid, unprivg, unprivg, -1) == -1)
        {
            RP_THROW(ctx, "http_callback: error setting group, setgid() failed");
        }

        if (syscall(SYS_setresuid, unprivu, unprivu, -1) == -1)
        {
            RP_THROW(ctx, "http_callback: error setting user, setuid() failed");
        }
    }
#endif


#ifdef RP_TIMEO_DEBUG
    pthread_t x = dhr->par;
#endif

    if(!dhs->skip_wrap && !req->cb_has_websock)
    {
        /* get the beginfunc for this thread, if exists */
        if(dhs_beginfuncs)
        {
            dhs_beginfunc = dhs_beginfuncs[dhr->server_thread_num];
            dhs_beginfunc->ctx = ctx;
            dhs_beginfunc->req=req;
        }

        /* get the endfunc for this thread, if exists */
        if(dhs_endfuncs)
        {
            dhs_endfunc = dhs_endfuncs[dhr->server_thread_num];
            dhs_endfunc->ctx = ctx;
            dhs_endfunc->req=req;
        }
    }

    /* copy function ref to top of stack */
    if(!getfunction(dhs))
    {
        send404(req);
        goto end_func;
    };

    func_idx=duk_get_top_index(ctx);

    /* populate object with details from client */
    if(req->cb_has_websock)
    {
        int saveobj=0;
        if(!duk_get_global_string(ctx, DUK_HIDDEN_SYMBOL("wsreq")))
        {   /* we've never done a ws request in this thread before */
            saveobj=1;
            duk_pop(ctx);
            duk_push_object(ctx);
        }
        //[ ..., function, {wsobj} ]
        duk_push_number(ctx, (double)req->ws_id);
        if(!duk_get_prop(ctx, -2))
        {
            /* first time this connection */
            duk_pop(ctx);
            duk_push_object(ctx); //[ ..., function, {wsobj}, {req} ]
            has_content = push_req_vars(dhs);
            (void)update_req_vars(dhs, 1);
            duk_push_number(ctx, (double)req->ws_id); //[ ..., function, {wsobj}, {req}, key ]
            duk_dup(ctx, -2); //[ ..., function, {wsobj}, {req}, key, val(reqcopy) ]
            duk_put_prop(ctx, -4); //[ ..., function, {wsobj}, {req} ]
        }
        else //[ ..., function, {wsobj}, {req} ]
        {
            has_content=update_req_vars(dhs, 0);
        }
        duk_pull(ctx, -2); //[ ..., function, {req}, {wsobj}]

        if(saveobj)
            duk_put_global_string(ctx, DUK_HIDDEN_SYMBOL("wsreq"));
        else
            duk_pop(ctx);

        if(duk_get_prop_string(ctx, -1, "count"))
        {
            int count = duk_get_int_default(ctx, -1, -1);
            if(!count)
            {
                /* do beginfunc on first ws connect (i.e. count==0) */
                if(dhs_beginfuncs)
                {
                    dhs_beginfunc = dhs_beginfuncs[dhr->server_thread_num];
                    dhs_beginfunc->ctx = ctx;
                    dhs_beginfunc->req=req;
                }
            }
        }
        duk_pop(ctx);
        //[ ..., function, {req} ]
    }
    else
    {	/* a normal http request */
        /* push an empty object for js callback "req" parameter*/
        duk_push_object(ctx);
        has_content = push_req_vars(dhs);
    }

    //put a copy out of the way for a moment
    req_idx=duk_get_top_index(ctx);
    duk_dup(ctx,req_idx);
    duk_put_global_string(ctx, DUK_HIDDEN_SYMBOL("reqobj"));

    /* authMod: check auth and populate req.userAuth for app modules.
       For protected paths, deny here before any JS runs.
       For unprotected paths, still call to populate req.userAuth. */
    if(auth_mod_active && !dhs->skip_wrap)
    {
        int auth_result = auth_check_request(ctx, req, req_idx, dhr->server_thread_num, NULL);
        if (auth_result == 0)
            goto end_func; /* denied — 403 or redirect already sent */
    }

    // run beginfunc if exists and we are not in the middle of a 404
    if(dhs_beginfunc)
    {
        int wrapret = run_begin_end_func(dhs_beginfunc, req_idx, has_content, WRAP_TYPE_BEGIN);
        if( wrapret == WRAP_RET_HAVECONT )
        {
            //we have alternate content to send on top of stack; do so below skipping normal callback
            goto wrap_end;
        }
        else if (wrapret == WRAP_RET_SENTCONT )
        {
            //we already sent a 500, 404 or whatever, skip everything else
            goto end_func;
        }
    }

    /* execute function "myfunc({object});" */
    duk_dup(ctx,func_idx);
    duk_dup(ctx, req_idx);
    eno = duk_pcall(ctx, 1);
#ifdef _WIN32
    /* the scriptTimeout deadline (http_dothread_in_thread) is for the
       handler: the error page and the reply below must run */
    duk_cancel(NULL, -1, NULL);
    if (rp_script_timed_out)
    {
        /* the handler was unwound at its deadline (rp_server_timeout_cb):
           whatever it left is not a reply.  Answer as the other platforms
           do for a script they cancelled. */
        rp_script_timed_out = 0;
        evhtp_headers_add_header(req->headers_out, evhtp_header_new("Content-Type", "text/html", 0, 0));
        printerr("timeout in callback\n");
        if (!req->cb_has_websock)
            send500(req, "Timeout in Script");
        clean_reqobj(ctx, has_content, req->cb_has_websock);
        goto end_func;
    }
#endif
    if (eno)
    {
        evhtp_headers_add_header(req->headers_out, evhtp_header_new("Content-Type", "text/html", 0, 0));

        const char *errmsg = rp_push_error(ctx, -1, "error in callback:", 0);
        printerr("%s\n", errmsg);
        if (!req->cb_has_websock)
            send500(req, (char*)duk_safe_to_string(ctx, -1));
        //send500 calls http_callback, which now empties the stack
        //duk_pop(ctx);

        clean_reqobj(ctx, has_content, req->cb_has_websock);
        goto end_func;
    }

    reply_idx = duk_get_top_index(ctx);

    /* stack now has return value from duk function call */

    if(!dhs->req) // wsEnd may have killed the connection
    {
        return NULL;
    }

    wrap_end:

    if(!req->cb_has_websock)
    {
        /* don't accept functions or arrays */
        if (duk_is_function(ctx, -1) || duk_is_array(ctx, -1))
        {
            RP_THROW(ctx, "Return value cannot be an array or a function");
        }

        /* object has reply data and options in it */
        if (!duk_is_object(ctx, -1))
        {
            duk_push_object(ctx);
            duk_pull(ctx, -2);
            duk_put_prop_string(ctx, -2, "text");
        }
    }

    if(dhs_endfunc)
    {
        int wrapret;

        duk_dup(ctx, -1);
        // put it on req as "reply"
        duk_put_prop_string(ctx, req_idx, "reply");

        wrapret = run_begin_end_func(dhs_endfunc, req_idx, -1, WRAP_TYPE_END);

        if ( wrapret == WRAP_RET_SENTCONT )
        {
            //duk_del_prop_string(ctx, req_idx, "reply");
            //we already sent a 500, 404 or whatever, skip everything else
            goto end_func;
        }
        duk_del_prop_string(ctx, req_idx, "reply");
        if ( wrapret == WRAP_RET_HAVECONT)
            goto send_top;
    }

    duk_dup(ctx, reply_idx);

    send_top:

    if(duk_is_object(ctx, -1))
    {
        if(duk_get_prop_string(ctx, -1, "defer"))
        {
            int got_func=0;

            if(duk_is_function(ctx, -1))
            {
                duk_dup(ctx,req_idx);
                duk_rp_insert_timeout(ctx, 0, "server_defer", NULL, NULL, -2, -1, 0);
                duk_pop_2(ctx);
                got_func=1;
            }

            if(got_func || duk_get_boolean_default(ctx, -1, 0))
            {
                DEFERPTR *deferp = NULL;
                DHS *newdhs = NULL;
                REMALLOC(deferp, sizeof(DEFERPTR));

                deferp->ctx=ctx;
                deferp->req=req;

                newdhs = clone_dhs(dhs);
                newdhs->aux=deferp;

                deferp->dhs=newdhs;

                duk_pop_2(ctx); //boolean 'defer':true & return val from js callback

                duk_dup(ctx,req_idx);
                //deferp->this_heap_ptr = duk_get_heapptr(ctx, -1);
                duk_push_c_function(ctx, defer_reply, 1);
                duk_put_prop_string(ctx, -2, "reply");

                duk_push_pointer(ctx, newdhs);
                duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("defer_dhs") );
                duk_push_c_function(ctx, rp_post_defer, 1);
                duk_set_finalizer(ctx, -2);

                duk_pop(ctx); //reqobj

                /* when client disconnects */
                evhtp_connection_set_hook(newdhs->req->conn, evhtp_hook_on_connection_fini, defer_finalize, deferp);
                /* when we disconnect */
                evhtp_connection_set_hook(newdhs->req->conn, evhtp_hook_on_request_fini, defer_finalize, deferp);

                goto end_func;
            }
            duk_del_prop_string(ctx, -2, "defer");
        }
        duk_pop(ctx);
    }

    res = obj_to_buffer(dhs);

    CHUNKPTR *chunkp = NULL;

    if(req->flags & EVHTP_REQ_FLAG_CHUNKED)
    {

        REMALLOC(chunkp, sizeof(CHUNKPTR));
        chunkp->ctx=ctx;
        chunkp->dhs=NULL;
        chunkp->count=-1;
        // the JS request object, save location to use as 'this' later
        duk_get_global_string(ctx, DUK_HIDDEN_SYMBOL("reqobj"));
        chunkp->this_heap_ptr = duk_get_heapptr(ctx, -1);
        /* check if return object included a callback */
        if(duk_is_function(ctx, -2))
        {
            //save it in JS request object
            duk_pull(ctx, -2);
            duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("chunk_cb"));

            //we also have the timeout delay one below on the stack
            chunkp->delay = duk_get_number(ctx, -2);
            duk_remove(ctx, 2);
        }
        duk_push_c_function(ctx, rp_post_req, 1);
        duk_set_finalizer(ctx, -2);
        duk_push_c_function(ctx, send_chunk, 1);
        duk_put_prop_string(ctx, -2, "chunkSend");
        duk_push_c_function(ctx, send_chunk_end, 1);
        duk_put_prop_string(ctx, -2, "chunkEnd");
        duk_pop(ctx); //reqobj
        //printf("finalizer should use req %p\n", dhs->req);

        /* when ready to send more data */
        evhtp_connection_set_hook(req->conn, evhtp_hook_on_write, rp_chunk_callback, chunkp);
        /* when client disconnects */
        evhtp_connection_set_hook(req->conn, evhtp_hook_on_connection_fini, chunk_finalize, chunkp);
        /* when we disconnect */
        evhtp_connection_set_hook(req->conn, evhtp_hook_on_request_fini, chunk_finalize, chunkp);

        if(ctimeout.tv_sec==RP_TIME_T_FOREVER)
            evhtp_connection_set_timeouts(req->conn, NULL, NULL);
        else
            evhtp_connection_set_timeouts(req->conn, NULL, &ctimeout);

        sendresp(req, res, 1); //1 for chunked

        chunkp->start_time.tv_sec=0; //first run, no time keeping

        if(dhs->bufsz)
        {
            sendmem(dhs);
            evhtp_send_reply_chunk(req, dhs->req->buffer_out);
        }
    }
    else if (res)
        sendresp(req, res, 0);


    debugf("0x%x, UNLOCKING in thread_cb\n", (int)x);
//    fflush(stdout);


    clean_reqobj(ctx, has_content, req->cb_has_websock);

    if(req->flags & EVHTP_REQ_FLAG_CHUNKED)
    {
        char reqobj_tempname[24];
        duk_push_global_object(ctx);
        // we need the global "reqobj" gone. but we need to save the reference to it in a unique spot
        // until rp_chunk_callback, otherwise the finalizer will be called.  We can remove post transaction.
        sprintf(reqobj_tempname,"\xFFreq_%p", chunkp); //use the chunkp pointer as an index for the JS req
        //duk_dup(ctx, req_idx); -- uh, it ain't there nomo
        duk_get_global_string(ctx, DUK_HIDDEN_SYMBOL("reqobj"));
        duk_put_prop_string(ctx, -2, reqobj_tempname);
        duk_pop(ctx);
    }

    duk_set_top(ctx, 0); // reset stack

    end_func:
    return NULL;
}

#define t_write(b,c) ({\
    int r=0;\
    r=write(dhr->writer, (b), (c));\
    r;\
})

#define t_read(b,c) ({\
    int r=0;\
    r=read(dhr->reader, (b), (c));\
    r;\
})

#define subt_write(b,c) ({\
    int r=0;\
    r=write(dhr->subwriter, (b), (c));\
    r;\
})

#define subt_read(b,c) ({\
    int r=0;\
    r=read(dhr->subreader, (b), (c));\
    r;\
})

#ifdef _WIN32
/* The scriptTimeout deadline passed (see http_dothread_in_thread).  Return 0:
   the bytecode-interrupt check then unwinds the running function as if it
   had returned (rampart's "silent unwind", what process.exit() uses), and
   does so again at every check until the handler is out -- the deadline
   stays armed.  A RangeError thrown once, as this used to do, could be
   caught by the script (try/catch), which then ran on with no deadline at
   all; elsewhere the script's thread is cancelled and cannot object.  The
   flag tells http_dothread() to answer as for a cancelled script. */
static int rp_server_timeout_cb(void)
{
    rp_script_timed_out = 1;
    return 0;
}
#endif

static void *http_dothread_in_thread(void *arg)
{
    DHR *dhr = arg;
    dhr->have_subthread=1;
    char sig;

    // in a different pthread, but same rpthread and thread_local_thread_num is thread local
    set_thread_num(dhr->thread_num);

    // same for server thread number
    thread_local_server_thread_num = dhr->server_thread_num;

#ifdef _WIN32
    /* Asynchronous cancellation (see http_thread_callback) crashes in
       winpthreads.  Instead the script stops itself at its deadline: the
       bytecode-interrupt check (duk_cancel) unwinds it (see
       rp_server_timeout_cb), and it is answered with a 500.  Cancellation is only the
       fallback for a script blocked in C code past the deadline, and is
       deferred: it takes effect at a cancellation point (sleep() and the
       like). */
    pthread_setcanceltype(PTHREAD_CANCEL_DEFERRED, NULL);
#else
    pthread_setcanceltype(PTHREAD_CANCEL_ASYNCHRONOUS, NULL);
#endif

    while(1)
    {
        subt_read(&sig, sizeof(char));
        if(sig != 's')
            continue;
#ifdef _WIN32
        rp_script_timed_out = 0;
        duk_cancel(((DHS *)dhr->dhs)->ctx, ((DHS *)dhr->dhs)->timeout, rp_server_timeout_cb);
#endif
        http_dothread(arg);
#ifdef _WIN32
        duk_cancel(NULL, -1, NULL);
        rp_script_timed_out = 0;
#endif
        subt_write("e", sizeof(char));
    }
    return NULL;
}


extern struct slisthead tohead;

static duk_context *redo_ctx(int thrno)
{
    duk_context *thr_ctx = duk_create_heap(NULL, NULL, NULL, NULL, duk_rp_fatal);
    RPTHR *thr=NULL;

    duk_init_context(thr_ctx);
    duk_push_array(thr_ctx);
    /* copy all the functions previously stored at bottom of stack */
    CTXLOCK;

    /* renumber this thread in global "rampart" variable */
    if (!duk_get_global_string(thr_ctx, "rampart"))
    {
        duk_pop(thr_ctx);
        duk_push_object(thr_ctx);
    }
    duk_push_int(thr_ctx, thrno);
    duk_put_prop_string(thr_ctx, -2, "thread_id");
    duk_put_global_string(thr_ctx, "rampart");
    rpthr_copy_global(main_ctx, thr_ctx);

    /* remove pending events from old context */
    {
        EVARGS *e, *tmp;
        SLISTLOCK;
        SLIST_FOREACH_SAFE(e, &tohead, entries, tmp)
        {
            if(server_thread[thrno]->ctx == e->ctx)
            {
                SLIST_REMOVE(&tohead, e, ev_args, entries);
                event_del(e->e);
                event_free(e->e);
                free(e);
            }
        }
        SLISTUNLOCK;
    }

    CTXUNLOCK;

    thr=server_thread[thrno];

    duk_get_global_string(thr_ctx, DUK_HIDDEN_SYMBOL("funcstash"));
    duk_dup(thr_ctx, -1);
    duk_insert(thr_ctx, 0);
    duk_put_global_string(thr_ctx, DUK_HIDDEN_SYMBOL("thread_funcstash"));

    duk_destroy_heap(thr->ctx);
    thr->ctx = thr_ctx;
    thr->htctx = thr_ctx;

    return thr_ctx;
}

static void
http_thread_callback(evhtp_request_t *req, DHS *dhs, int thrno)
{
    pthread_attr_t attr;
	DHR *dhr;

	if(!local_dhr)
	{
	    int p[2], p2[2];
	    CALLOC(local_dhr, sizeof(DHR));

        // will enter different pthread, but same rpthread
        // so save rpthread id info and reapply in new pthread
        local_dhr->thread_num=get_thread_num();
        // same for server thread number
        local_dhr->server_thread_num = thread_local_server_thread_num;

        if (pipe(p) == -1)
        {
            fprintf(stderr, "thread pipe creation failed\n");
            exit(1);
        } 
        else
        {
            local_dhr->reader=p[0];
            local_dhr->subwriter=p[1];
        }

        if (pipe(p2) == -1)
        {
            fprintf(stderr, "thread pipe creation failed\n");
            exit(1);
        } 
        else
        {
            local_dhr->subreader=p2[0];
            local_dhr->writer=p2[1];
        }
    }

    dhr = local_dhr;
    dhr->dhs = dhs;


#ifdef RP_TIMEO_DEBUG
    pthread_t x = pthread_self();
    printf("%d, start\n", (int)x);
    fflush(stdout);
#endif


#ifdef RP_TIMEO_DEBUG
    dhr->par = x;
#endif

    /* if no timeout, not necessary to thread out the callback */
    if (req->websock || dhs->timeout == RP_TIME_T_FOREVER)
    {
        debugf("no timeout set");
        dhr->have_timeout = 0;
        (void)http_dothread(dhr);
        return;
    }

    // do request with timeout
    debugf("0x%x: with timeout set\n", (int)x);
    dhr->have_timeout = 1;

    if(!dhr->have_subthread)
    {
        /* is this necessary? https://computing.llnl.gov/tutorials/pthreads/#Joining */
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_JOINABLE);
#ifdef __APPLE__
        pthread_attr_set_qos_class_np(&attr, QOS_CLASS_USER_INITIATED, 0);
#endif

        pthread_create(&dhr->script_runner, &attr, http_dothread_in_thread, dhr);
        debugf("0x%x, cond wait, UNLOCKING\n", (int)x);
    }

    // send signal to resume loop in http_dothread_in_thread
    t_write("s", sizeof(char));

    int pret;
    struct pollfd ufds[1];

    ufds[0].fd = dhr->reader;
    ufds[0].events = POLLIN;

#ifdef _WIN32
    /* the script stops itself at the deadline (see http_dothread_in_thread)
       and answers the request; this only catches one blocked in C code */
#define RP_SCRIPT_TIMEOUT_GRACE_MS 1000
    if((pret = poll(ufds, 1, dhs->timeout + RP_SCRIPT_TIMEOUT_GRACE_MS)) == -1)
#else
    if((pret = poll(ufds, 1, dhs->timeout)) == -1)
#endif
    {
        fprintf(stderr, "pipe error in http_thread_callback\n");
        exit(1);
    }

    //timeout
    if (pret == 0)
    {
        debugf("%d, cancelling\n", (int)x);
        fflush(stdout);
#ifdef _WIN32
        {
            /* deferred cancellation, then wait for the thread to end: its
               context is replaced below, and must not be in use */
            int i;
            pthread_cancel(dhr->script_runner);
            for (i = 0; i < 200 && _pthread_tryjoin(dhr->script_runner, NULL) != 0; i++)
                usleep(10000);
            if (i == 200)
            {
                /* still running: leave its context to it (leaked) rather
                   than free it under the thread */
                printerr("timed out script did not stop; abandoning its context\n");
                server_thread[thrno]->ctx = NULL;
            }
        }
#else
        pthread_cancel(dhr->script_runner);
#endif
        dhr->have_subthread=0;
        debugf("%d, cancelled\n", (int)x);
        fflush(stdout);

        dhs->ctx = redo_ctx(thrno);
        debugf("0x%x, context recreated after timeout\n", (int)x);
        //fflush(stdout);
        if(dhs->module)
        {
            duk_get_prop_index(dhs->ctx, 0, (duk_uarridx_t)dhs->func_idx);
            if(duk_get_prop_string(dhs->ctx, -1, "module"))
                printerr( "timeout in module:%s()\n", duk_to_string(dhs->ctx, -1));
            else
                printerr( "timeout in callback\n");

            duk_pop_2(dhs->ctx);
        }
        else
        {
            duk_get_prop_index(dhs->ctx, 0, (duk_uarridx_t)dhs->func_idx);
            duk_get_prop_string(dhs->ctx, -1, "fname");
            if (duk_is_undefined(dhs->ctx, -1))
            {
                duk_pop(dhs->ctx);
                if(duk_get_prop_string(dhs->ctx, -1, "module"))
                {
                    printerr( "timeout in module:%s()\n", duk_to_string(dhs->ctx, -1));
                }
                else
                    printerr( "timeout in callback\n");
            }
            else
                printerr( "timeout in %s()\n", duk_to_string(dhs->ctx, -1));

            duk_pop_2(dhs->ctx);
        }
        send500(req, "Timeout in Script");
    }
    else
    {
        char sig;
        t_read(&sig, sizeof(char));
        if(sig != 'e')
            fprintf(stderr, "bad signal from subthread in http_thread_callback\n");
    }
#ifdef RP_TIMEO_DEBUG
    gettimeofday(&now, NULL);
    printf("at end: now= %d.%06d, timeout=%d.%6d\n",(int)now.tv_sec, (int)now.tv_usec, (int)ts.tv_sec, (int)(ts.tv_nsec/1000));
#endif

    debugf("exiting http_thread_callback\n");
}


/* call with 0.0 to start, use return from first call to get elapsed *
static double
stopwatch(double dtime)
{
    struct timeval time;

    gettimeofday(&time, NULL);

    return (
        ((double)time.tv_sec + ((double)time.tv_usec / 1e6)) - dtime);
}

void rp_exit(int sig)
{
    //    printf("exiting in rp_exit()\n");
    exit(0);
}
*/

/* load module if not loaded, return position on stack
    if module file is newer than loaded version, reload
*/
static int getmod(DHS *dhs)
{
    duk_idx_t idx=dhs->func_idx;
    duk_context *ctx=dhs->ctx;
    const char *modname = dhs->module_name;
    int ret=0;

#if defined(_WIN32) || defined(__APPLE__)
    /* A module under a modulePath directory is named by the URL.  Windows and macOS
       would find "hello.js" for "/HELLO" or an 8.3 short name too; require
       the spelling the directory has, as on the other platforms (and so a
       rule keyed on the path cannot be passed with another spelling). */
    if (dhs->mod_exact_from > 0 && modname && (int)strlen(modname) >= dhs->mod_exact_from &&
        !rpc_module_spelled_exactly(modname, (size_t)dhs->mod_exact_from))
        return 0;
#endif

    duk_get_prop_index(ctx, 0, (duk_uarridx_t) idx); // {module:...}
    /* is it already in the object? */
    if (duk_get_prop_string(ctx, -1, modname) )
    {
        struct stat sb;
        const char *filename;

        duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("module_id"));
        filename=duk_get_string(ctx,-1);
        duk_pop(ctx);

        /* :zip:/ modules are immutable for the process lifetime; cache hit
           always wins, no stat or dep check. */
        if (rp_has_zip_payload == 1 && filename && strncmp(filename, ":zip:/", 6) == 0)
        {
            duk_pop_2(ctx);
            return 1;
        }

        if (stat(filename, &sb) != -1)
        {
            time_t lmtime;

            duk_get_prop_string(ctx,-1,DUK_HIDDEN_SYMBOL("mtime"));
            lmtime = (time_t)duk_get_number(ctx,-1);
            duk_pop(ctx); //mtime
            //printf("%d >= %d?",(int)lmtime,(int)sb.st_mtime);
            if(lmtime>=sb.st_mtime && duk_rp_check_module_deps(ctx, filename))
            {
                duk_pop_2(ctx); //the module from duk_get_prop_string(ctx, -1, modname) and duk_get_prop_index(ctx, 0, (duk_uarridx_t) idx);
                return 1; // it is there and up to date
            }
            /* else replace it below */

            // finalizer is not running.  Do we have another reference somewhere?
            if(duk_has_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("globs")))
                (void)glob_finalizer(ctx);

        }
        /* else file is gone?  Send error */
        else
        {
            duk_pop_2(ctx);
            return 0;
        }
    }
    duk_pop(ctx); //the module from duk_get_prop_string(ctx, -1, modname) or undefined

    ret = duk_rp_resolve(ctx, modname);
    if (!ret)
    {
        duk_pop_2(ctx);
        return 0;
    }
    else if(ret == -1)
    {
        const char *errmsg = rp_push_error(ctx, -1, "error loading module:", rp_print_error_lines);
        // if we got a subdir, but no file within, return 404
        if( errno == EISDIR)
        {
            duk_pop(ctx);
            send404(dhs->req);
            return -1;
        }

        printerr("%s\n", errmsg);
        duk_pop(ctx);

        errmsg = rp_push_error(ctx, -1, "In module:", 0);
        send500(dhs->req, (char*) errmsg);

        return -1;
    }

    // on stack is module (with module.exports therein)
    duk_get_prop_string(ctx,-1,"exports");
    /* take mtime & id from "module" and put it in module.exports,
        then remove modules */
    if(duk_is_function(ctx, -1))
    {
        /* give the function a name for error reporting */
        duk_push_sprintf(ctx,"module:%s",modname);
        duk_put_prop_string(ctx,-2,"fname");
    }
    else if (duk_is_object(ctx, -1))
    {
        /* do the same, but for each function in object */
        duk_enum(ctx, -1, 0);
        while (duk_next(ctx,-1,1))
        {
            if(duk_is_function(ctx, -1))
            {
                duk_push_sprintf(ctx,"module:%s",modname);
                duk_put_prop_string(ctx,-2,"fname");
            }
            duk_pop_2(ctx);
        }
        duk_pop(ctx);
    }
    else
    {
        printerr("{module[Path]: _func}: module.exports must be set to a Function or Object with {key:function}\n");
        duk_pop_3(ctx);
        return 0;
    }
    duk_get_prop_string(ctx,-2,"mtime");
    duk_put_prop_string(ctx,-2,DUK_HIDDEN_SYMBOL("mtime"));
    duk_get_prop_string(ctx,-2,"id");
    duk_put_prop_string(ctx,-2,DUK_HIDDEN_SYMBOL("module_id"));
    duk_remove(ctx,-2); // now stack is [ func_array, ..., {module:xxx}, func_exports ]

    /* {"module":modname, modname: mod_func} */
    duk_put_prop_string(ctx,-2,modname);

    duk_pop(ctx);  //{module:xxx}
    return 1;
}

static int getmod_path(DHS *dhs)
{
    duk_idx_t idx=dhs->func_idx;
    duk_context *ctx=dhs->ctx;
    evhtp_path_t *path = dhs->req->uri->path;
    const char *modpath;
    struct stat pathstat;
    int mplen=0, ret=0;

    duk_get_prop_index(ctx, 0, (duk_uarridx_t)idx);
    duk_get_prop_string(dhs->ctx,-1,"modulePath");
    modpath=duk_get_string(dhs->ctx,-1);
    //printf("modpath=%s, path=%s\n", modpath, path->full);
    mplen=strlen(modpath);
    dhs->mod_exact_from = mplen;
    duk_pop(ctx);
    /* :zip:/ modulePaths are virtual; skip the disk stat. */
    if (rp_has_zip_payload != 1 || strncmp(modpath, ":zip:/", 6) != 0)
    {
        if(stat(modpath, &pathstat)== -1)
        {
            send404(dhs->req);
            ret=-1;  /* reply already sent; caller must not send another */
            goto getmod_path_done;
        }
    }
    {
        char *s;
        char modname[ strlen(path->full) + strlen(modpath) + 1 ];
        char tm[ strlen(path->full) + strlen(modpath) + 1 ];
        char subpath[ strlen( (path->full) + dhs->pathlen -1 ) + 1 ];

        strcpy(modname,modpath);
        //printf("1 modname=%s\n", modname);

        if( *(modname+strlen(modname)-1)=='/' )
            *(modname+strlen(modname)-1)='\0';
        //printf("pathlen=%d modpath=%s modname=%s\n",dhs->pathlen,modpath,modname);


        strcpy(subpath, (path->full) + dhs->pathlen -1);

        /* SECURITY (F3): subpath is the attacker-controlled URL tail that gets
           concatenated into a module path and handed to duk_rp_resolve(),
           which realpath-collapses "..".  This route never ran safepath(), so
           a literal "../" escaped modulePath and executed an out-of-tree
           module.  Normalize and reject traversal here. */
        int rp_msp_ = *subpath ? safepath(subpath) : 0;
        if( rp_msp_ == -2 )
        {
            send404(dhs->req);
            ret = -1; /* reply already sent; caller must not send another */
            goto getmod_path_done;
        }
        if( rp_msp_ == -1 )
        {
            send400(dhs->req);
            ret = -1; /* reply already sent; caller must not send another */
            goto getmod_path_done;
        }

        //printf("1 subpath=%s\n", (path->full) + dhs->pathlen -1);

        if(subpath[strlen(subpath)-1] == '/')
            subpath[strlen(subpath)-1] = '\0';
        else
        {
            // remove the extension:
            s=strrchr(subpath,'/');
            if (!s) s=subpath;
            s=strrchr(s,'.');
            if(s) *s='\0';
        }
        //printf("2 subpath=%s\n", (path->full) + dhs->pathlen -1);
        strcat(modname, subpath);

        //printf("3 modname=%s\n", modname);

        strcpy(tm, modname);

        /* search in object, will be found was found before in
           the mod search below                               */
        //printf("looking for %s\n",tm);
        if(!duk_get_prop_string(ctx, -1, tm))
        {
            duk_pop(ctx);
            while (1)
            {
                s=strrchr(tm,'/');
                if(s) *s='\0';
                else {
                    *tm = '\0';
                    break;
                }
                if (strlen(tm)<mplen)
                {
                    *tm = '\0';
                    break;
                }

                //printf("looking for %s\n",tm);
                if(duk_get_prop_string(ctx, -1, tm))
                {
                    duk_pop(ctx);
                    break;
                }
                duk_pop(ctx);
            }
        }
        else
        {
            duk_pop(ctx);
            //printf("found it on first try\n");
        }

        if(*tm)
        {
            //printf("short path! found %s\n", tm);
            duk_pop(ctx);
            dhs->module_name=strdup(tm);
            ret=getmod(dhs);
            dhs->pathlen += strlen(tm) - mplen + 1;
            return ret;
        }
        //search on fs

        duk_pop(ctx);

        strcpy(tm, modname);

        //search in object,
        //printf("getmod: looking for %s\n",tm);
        dhs->module_name=tm;
        ret = getmod(dhs);

        if(!ret)
        {
            while (1)
            {
                s=strrchr(tm,'/');
                if(s) *s='\0';
                else {
                    *tm = '\0';
                    break;
                }
                if (strlen(tm)<mplen)
                {
                    *tm = '\0';
                    break;
                }

                //printf("getmod: looking for %s\n",tm);
                ret = getmod(dhs);
                if(ret)
                {
                    break;
                }
            }
        }
        /*
        else
        {
            //printf("found it on first try\n");
        }
        */

        if(*tm)
        {
            //printf("long path! found %s\n", tm);
            dhs->module_name=strdup(tm);
            //ret=getmod(dhs);
            dhs->pathlen += strlen(tm) - mplen + 1;
            return ret;
        }
        dhs->module_name=NULL;
    }
    getmod_path_done:
    return ret;
}

/* ************************************************************
   REVERSE PROXY FUNCTIONS
   ************************************************************ */

/* Remove both client-request hooks that reference our state.  Any path
   that frees the state must call this with a still-valid request, or a
   later hook fires with freed state. */
static void proxy_unhook_client(evhtp_request_t *req)
{
    if (!req) return;
    evhtp_request_unset_hook(req, evhtp_hook_on_error);
    evhtp_request_unset_hook(req, evhtp_hook_on_request_fini);
    if (req->conn)
        evhtp_connection_unset_hook(req->conn, evhtp_hook_on_write);
}

static void proxy_cleanup(PROXY_STATE *ps)
{
    if (!ps) return;
    if (ps->timeout_ev)
    {
        evtimer_del(ps->timeout_ev);
        event_free(ps->timeout_ev);
        ps->timeout_ev = NULL;
    }
    if (ps->teardown_ev)
    {
        evtimer_del(ps->teardown_ev);
        event_free(ps->teardown_ev);
        ps->teardown_ev = NULL;
    }
    /* unset client error hook to prevent use-after-free of ps
       during later connection teardown */
    proxy_unhook_client(ps->client_req);
    /* The upstream connection stays open after its reply, and its request
       keeps pointing at this callback+ps.  A second response on it (a
       misbehaving upstream) would re-enter proxy_upstream_cb with freed
       state, so detach ourselves from it here. */
    if (ps->upstream_conn && ps->upstream_conn->request)
    {
        evhtp_request_t *ur = ps->upstream_conn->request;
        evhtp_request_unset_hook(ur, evhtp_hook_on_error);
        evhtp_request_unset_hook(ur, evhtp_hook_on_request_fini);
        evhtp_request_unset_hook(ur, evhtp_hook_on_headers);
        evhtp_request_unset_hook(ur, evhtp_hook_on_read);
        ur->cb    = NULL;
        ur->cbarg = NULL;
    }
    free(ps);
}

/* The client request/connection is being freed.  evhtp_connection_free()
   runs the fini hooks but not on_error, so without this the proxy kept a
   dangling client_req and wrote into it when the upstream answered. */
static void proxy_schedule_teardown(PROXY_STATE *ps);

static evhtp_res proxy_client_fini(evhtp_request_t *req, void *arg)
{
    PROXY_STATE *ps = (PROXY_STATE *)arg;

    if (ps)
    {
        ps->client_req = NULL;
        /* stop the upstream on the next loop iteration: it may be mid-parse
           or paused for backpressure, so it cannot be freed from here */
        proxy_schedule_teardown(ps);
    }
    return EVHTP_RES_OK;
}

static void proxy_send_error(evhtp_request_t *req, int code, const char *reason)
{
    evhtp_headers_add_header(req->headers_out,
        evhtp_header_new("Content-Type", "text/html", 0, 0));
    evbuffer_add_printf(req->buffer_out,
        "<html><head><title>%d %s</title></head>"
        "<body><h1>%d %s</h1></body></html>",
        code, reason, code, reason);
    evhtp_send_reply(req, (evhtp_res)code);
    if (rp_server_logging) writelog(req, code);
}

/* build the upstream URI from the client request path */
static char *proxy_rewrite_path(evhtp_request_t *client_req, PROXY_CONF *conf)
{
    const char *client_path = client_req->uri->path->full;
    /* local_path is the map key as configured, which for glob and regex
       entries is the pattern itself -- longer than the path it matched.
       Clamp so suffix stays inside client_path. */
    size_t client_path_len = strlen(client_path);
    size_t strip = (size_t)conf->local_path_len > client_path_len
                   ? client_path_len : (size_t)conf->local_path_len;
    const char *suffix = client_path + strip;
    const unsigned char *query_raw = client_req->uri->query_raw;
    int upstream_path_len = (int)strlen(conf->upstream_path);
    int suffix_len = (int)strlen(suffix);
    int query_len = query_raw ? (int)strlen((char*)query_raw) : 0;
    char *uri=NULL;

    /* +2 for possible '?' and '\0' */
    REMALLOC(uri, upstream_path_len + suffix_len + query_len + 2);
    strcpy(uri, conf->upstream_path);
    strcat(uri, suffix);

    if (query_raw && query_len > 0)
    {
        strcat(uri, "?");
        strcat(uri, (char*)query_raw);
    }

    return uri;
}

static int proxy_in_list(char **list, int n, const char *name, size_t len)
{
    int i;
    for (i = 0; i < n; i++)
        if (strlen(list[i]) == len && !strncasecmp(list[i], name, len))
            return 1;
    return 0;
}

/* A Cookie header's value without the cookies named in dropCookies.
   -> a malloc'd string, "" when none are left; NULL when nothing was
   dropped (use the value as it is). */
static char *proxy_filter_cookies(PROXY_CONF *conf, const char *val)
{
    const char *p = val, *start, *eq, *end;
    char *out = NULL;
    size_t olen = 0;
    int dropped = 0;

    REMALLOC(out, strlen(val) + 1);
    while (*p)
    {
        while (*p == ' ' || *p == '\t' || *p == ';') p++;
        if (!*p) break;
        start = p;
        while (*p && *p != ';') p++;
        end = p;
        while (end > start && (end[-1] == ' ' || end[-1] == '\t')) end--;
        eq = start;
        while (eq < end && *eq != '=')
            eq++;
        /* cookie names are case sensitive */
        {
            int i, hit = 0;
            for (i = 0; i < conf->ndropcookies && !hit; i++)
                hit = (strlen(conf->dropcookies[i]) == (size_t)(eq - start) &&
                       !strncmp(conf->dropcookies[i], start, eq - start));
            if (hit) { dropped = 1; continue; }
        }
        if (olen) { out[olen++] = ';'; out[olen++] = ' '; }
        memcpy(out + olen, start, end - start);
        olen += end - start;
    }
    out[olen] = '\0';
    if (!dropped) { free(out); return NULL; }
    return out;
}

/* Is this request header sent to the upstream, apart from the hop-by-hop
   ones?  When it is a Cookie header that loses cookies, *val is the new
   value, to be freed by the caller. */
static int proxy_forward_req_header(PROXY_CONF *conf, evhtp_kv_t *kv, char **val)
{
    *val = NULL;
    /* dropped, or replaced by a configured header of the same name */
    if (proxy_in_list(conf->drop, conf->ndrop, kv->key, strlen(kv->key)) ||
        proxy_in_list(conf->hkeys, conf->nheaders, kv->key, strlen(kv->key)))
        return 0;
    if (conf->ndropcookies && !strcasecmp(kv->key, "Cookie"))
    {
        *val = proxy_filter_cookies(conf, kv->val);
        if (*val && !**val)
        {
            free(*val);
            *val = NULL;
            return 0;               /* none left */
        }
    }
    return 1;
}

/* A Set-Cookie for a cookie named in dropCookies is not passed back: the
   upstream must not be able to replace a cookie it is not shown */
static int proxy_forward_resp_header(PROXY_CONF *conf, evhtp_kv_t *kv)
{
    const char *p, *eq;

    if (!conf->ndropcookies || strcasecmp(kv->key, "Set-Cookie"))
        return 1;
    p = kv->val;
    while (*p == ' ' || *p == '\t')
        p++;
    eq = p;
    while (*eq && *eq != '=' && *eq != ';')
        eq++;
    while (eq > p && (eq[-1] == ' ' || eq[-1] == '\t')) eq--;
    {
        int i;
        for (i = 0; i < conf->ndropcookies; i++)
            if (strlen(conf->dropcookies[i]) == (size_t)(eq - p) &&
                !strncmp(conf->dropcookies[i], p, eq - p))
                return 0;
    }
    return 1;
}

/* The Host header for the upstream */
static void proxy_host_header(PROXY_CONF *conf, char *buf, size_t bufsz)
{
    if (conf->upstream_unix || conf->upstream_port == 80 || conf->upstream_port == 443)
        snprintf(buf, bufsz, "%s", conf->upstream_host);
    else
        snprintf(buf, bufsz, "%s:%d", conf->upstream_host, conf->upstream_port);
}

#ifndef _WIN32
/* The address of a unix socket upstream.  A symbolic link is followed at each
   connect, so it can be pointed at another socket while the server runs. */
static socklen_t proxy_unix_addr(PROXY_CONF *conf, struct sockaddr_un *sun)
{
    memset(sun, 0, sizeof(*sun));
    sun->sun_family = AF_UNIX;
    strcpy(sun->sun_path, conf->upstream_unix);     /* length checked at start */
    return (socklen_t)sizeof(*sun);
}
#endif

/* for the header iterators below */
struct proxy_hdr_arg { evhtp_request_t *req; PROXY_CONF *conf; };

/* iterator: copy request headers, skip hop-by-hop */
static int proxy_copy_req_header(evhtp_kv_t *kv, void *arg)
{
    evhtp_request_t *upstream_req = ((struct proxy_hdr_arg *)arg)->req;
    char *newval;

    if (!strcasecmp(kv->key, "Host") ||
        !strcasecmp(kv->key, "Connection") ||
        !strcasecmp(kv->key, "Keep-Alive") ||
        !strcasecmp(kv->key, "Transfer-Encoding") ||
        !strcasecmp(kv->key, "TE") ||
        !strcasecmp(kv->key, "Trailer") ||
        !strcasecmp(kv->key, "Upgrade") ||
        !strcasecmp(kv->key, "Proxy-Authorization") ||
        !strcasecmp(kv->key, "Proxy-Connection") ||
        !strcasecmp(kv->key, "X-Forwarded-For") ||
        !strcasecmp(kv->key, "X-Forwarded-Proto") ||
        !strcasecmp(kv->key, "X-Forwarded-Host"))
        return 0;

    if (!proxy_forward_req_header(((struct proxy_hdr_arg *)arg)->conf, kv, &newval))
        return 0;
    evhtp_headers_add_header(upstream_req->headers_out,
        evhtp_header_new(kv->key, newval ? newval : kv->val, 1, 1));
    free(newval);
    return 0;
}

/* iterator: copy response headers, skip hop-by-hop */
static int proxy_copy_resp_header(evhtp_kv_t *kv, void *arg)
{
    evhtp_request_t *client_req = ((struct proxy_hdr_arg *)arg)->req;

    if (!strcasecmp(kv->key, "Connection") ||
        !strcasecmp(kv->key, "Transfer-Encoding") ||
        !strcasecmp(kv->key, "Keep-Alive"))
        return 0;
    if (!proxy_forward_resp_header(((struct proxy_hdr_arg *)arg)->conf, kv))
        return 0;

    evhtp_headers_add_header(client_req->headers_out,
        evhtp_header_new(kv->key, kv->val, 1, 1));
    return 0;
}

/* The upstream connection is being freed by evhtp (EOF, error, parser
   failure).  Forget it so no later path frees it twice. */
static evhtp_res proxy_upstream_fini(evhtp_request_t *req, void *arg)
{
    PROXY_STATE *ps = (PROXY_STATE *)arg;
    (void)req;

    if (ps)
        ps->upstream_conn = NULL;
    return EVHTP_RES_OK;
}

/* Once headers have arrived the timer becomes an idle timer when the
   route has a timeout, and goes away when it does not. */
static void proxy_arm_idle_timer(PROXY_STATE *ps)
{
    struct timeval tv;

    if (!ps->timeout_ev)
        return;
    if (ps->conf->timeout_secs <= 0)
    {
        evtimer_del(ps->timeout_ev);
        event_free(ps->timeout_ev);
        ps->timeout_ev = NULL;
        return;
    }
    tv.tv_sec = ps->conf->timeout_secs;
    tv.tv_usec = 0;
    evtimer_add(ps->timeout_ev, &tv);   /* re-adding a pending timer resets it */
}

/* The stream broke after the client reply started.  A 502/504 can no
   longer be sent, and writing the terminating chunk would make a cut-off
   reply look complete, so close the client connection instead: after the
   queued data drains if there is any (keep-alive is already off), or
   right away. */
static void proxy_truncate_client(PROXY_STATE *ps)
{
    evhtp_request_t *req = ps->client_req;
    evhtp_connection_t *conn;

    if (!req)
        return;
    conn = evhtp_request_get_connection(req);
    if (rp_server_logging) writelog(req, ps->status);
    proxy_unhook_client(req);
    ps->client_req = NULL;
    if (evbuffer_get_length(bufferevent_get_output(conn->bev)) > 0)
        evhtp_send_reply_end(req);
    else
        evhtp_connection_free(conn);
}

/* deferred: close the upstream connection and free the state */
static void proxy_teardown_cb(evutil_socket_t fd, short events, void *arg)
{
    PROXY_STATE *ps = (PROXY_STATE *)arg;
    (void)fd; (void)events;

    if (ps->upstream_conn)
    {
        /* the fini hook nulls ps->upstream_conn; the error hook sees
           finished and skips */
        evhtp_connection_free(ps->upstream_conn);
        ps->upstream_conn = NULL;
    }
    proxy_cleanup(ps);
}

/* Close the upstream and free ps on the next loop iteration.  Used from
   the upstream's own callbacks (completion, body pieces) where freeing
   its connection is not allowed, and from the client fini hook.  Any path
   that cleans up first cancels the event in proxy_cleanup. */
static void proxy_schedule_teardown(PROXY_STATE *ps)
{
    struct timeval zero = {0, 0};

    if (ps->teardown_ev)
        return;
    ps->finished = 1;
    if (ps->timeout_ev)
    {
        evtimer_del(ps->timeout_ev);
        event_free(ps->timeout_ev);
        ps->timeout_ev = NULL;
    }
    ps->teardown_ev = evtimer_new(ps->base, proxy_teardown_cb, ps);
    evtimer_add(ps->teardown_ev, &zero);
}

/* client output drained: let the upstream flow again.  Backpressure is a
   plain read disable/enable on the upstream bufferevent rather than
   evhtp's request pause: outbound connections have no resume event, and
   a pause on the final body piece would lose the completion callback. */
static evhtp_res proxy_client_drained(evhtp_connection_t *conn, void *arg)
{
    PROXY_STATE *ps = (PROXY_STATE *)arg;

    if (!ps || !ps->paused)
        return EVHTP_RES_OK;
    if (evbuffer_get_length(bufferevent_get_output(conn->bev)) < PROXY_HIGH_WATER)
    {
        ps->paused = 0;
        evhtp_connection_unset_hook(conn, evhtp_hook_on_write);
        if (ps->upstream_conn && ps->upstream_conn->bev)
            bufferevent_enable(ps->upstream_conn->bev, EV_READ);
    }
    return EVHTP_RES_OK;
}

/* upstream response headers parsed: start the client reply now and
   stream the body as it arrives.  HTTP/1.0 clients cannot take chunked
   encoding, so they keep the buffered reply. */
static evhtp_res proxy_upstream_headers(evhtp_request_t *upstream_req,
    evhtp_headers_t *hdrs, void *arg)
{
    PROXY_STATE *ps = (PROXY_STATE *)arg;
    evhtp_request_t *client_req;
    evhtp_connection_t *cconn;
    (void)hdrs;

    if (!ps || ps->finished || !ps->client_req)
        return EVHTP_RES_OK;

    client_req = ps->client_req;
    ps->status = (int)evhtp_request_status(upstream_req);

    if (client_req->proto != EVHTP_PROTO_11 || ps->status < 200)
        return EVHTP_RES_OK;

    {
        struct proxy_hdr_arg ha = { client_req, ps->conf };
        evhtp_headers_for_each(upstream_req->headers_in, proxy_copy_resp_header, &ha);
    }

    /* Close keep-alive after proxy responses so idle connections don't
       linger for the full connection timeout, tying up openconn slots. */
    evhtp_request_set_keepalive(client_req, 0);

    /* no read timeout on the client for the life of the response, same
       as a chunked JS reply */
    cconn = evhtp_request_get_connection(client_req);
    if (ctimeout.tv_sec == RP_TIME_T_FOREVER)
        evhtp_connection_set_timeouts(cconn, NULL, NULL);
    else
        evhtp_connection_set_timeouts(cconn, NULL, &ctimeout);

    /* A known length is passed through as-is (downloads keep their size);
       anything else goes out chunked.  evhtp_send_reply_chunk/_end do the
       right thing either way, keyed on the CHUNKED flag. */
    if (evhtp_header_find(upstream_req->headers_in, "Content-Length") &&
        evhtp_response_needs_body((evhtp_res)ps->status, client_req->method))
        evhtp_send_reply_start(client_req, (evhtp_res)ps->status);
    else
        evhtp_send_reply_chunk_start(client_req, (evhtp_res)ps->status);
    ps->streaming = 1;
    proxy_arm_idle_timer(ps);
    return EVHTP_RES_OK;
}

/* a piece of upstream body: forward it, or leave it for buffer_in when
   not streaming.  Too much queued for the client stops the upstream read
   until the client drains (see proxy_client_drained). */
static evhtp_res proxy_upstream_read(evhtp_request_t *upstream_req,
    struct evbuffer *buf, void *arg)
{
    PROXY_STATE *ps = (PROXY_STATE *)arg;
    (void)upstream_req;

    if (!ps || ps->finished)
    {
        evbuffer_drain(buf, -1);
        return EVHTP_RES_OK;
    }
    if (!ps->client_req)
    {
        /* client gone (fini-only path): nobody will read this */
        evbuffer_drain(buf, -1);
        proxy_schedule_teardown(ps);
        return EVHTP_RES_OK;
    }
    if (!ps->streaming)
        return EVHTP_RES_OK;

    evhtp_send_reply_chunk(ps->client_req, buf);   /* moves buf out */
    proxy_arm_idle_timer(ps);

    if (!ps->paused && ps->upstream_conn && ps->upstream_conn->bev &&
        evbuffer_get_length(bufferevent_get_output(ps->client_req->conn->bev)) >= PROXY_HIGH_WATER)
    {
        ps->paused = 1;
        evhtp_connection_set_hook(ps->client_req->conn, evhtp_hook_on_write,
            (evhtp_hook)proxy_client_drained, ps);
        bufferevent_disable(ps->upstream_conn->bev, EV_READ);
    }
    return EVHTP_RES_OK;
}

/* called when upstream request has an error (e.g. connection refused) */
static void proxy_upstream_error(evhtp_request_t *upstream_req,
    evhtp_error_flags errtype, void *arg)
{
    PROXY_STATE *ps = (PROXY_STATE *)arg;

    if (ps && !ps->finished && ps->client_req)
    {
        if (ps->streaming)
            proxy_truncate_client(ps);
        else
            proxy_send_error(ps->client_req, 502, "Bad Gateway");
        ps->finished = 1;
        proxy_cleanup(ps);
    }
}

/* called when upstream response timeout fires */
static void proxy_timeout_cb(evutil_socket_t fd, short events, void *arg)
{
    PROXY_STATE *ps = (PROXY_STATE *)arg;
    (void)fd; (void)events;

    if (!ps)
        return;
    if (!ps->finished && ps->client_req)
    {
        if (ps->streaming)
            proxy_truncate_client(ps);      /* idle too long mid-stream */
        else
            proxy_send_error(ps->client_req, 504, "Gateway Timeout");
    }
    ps->finished = 1;
    /* cleanup timeout event before freeing upstream_conn, which may trigger
       the error hook that also references ps */
    if (ps->timeout_ev)
    {
        evtimer_del(ps->timeout_ev);
        event_free(ps->timeout_ev);
        ps->timeout_ev = NULL;
    }
    if (ps->upstream_conn)
    {
        /* freeing the upstream connection may trigger the error hook, which
           sees ps->finished and skips. ps is still valid here. */
        evhtp_connection_free(ps->upstream_conn);
        ps->upstream_conn = NULL;
    }
    proxy_cleanup(ps);
}

/* called when client disconnects while upstream proxy request is in flight */
static void proxy_client_error(evhtp_request_t *req,
    evhtp_error_flags errtype, void *arg)
{
    PROXY_STATE *ps = (PROXY_STATE *)arg;
    (void)req; (void)errtype;

    if (!ps || ps->finished)
        return;

    ps->finished = 1;
    /* drop our hooks while req is still valid: nulling client_req first
       would leave the fini hook pointing at the state we free below */
    proxy_unhook_client(req ? req : ps->client_req);
    ps->client_req = NULL;

    /* cancel the upstream request — no point waiting for a response
       nobody will read.  freeing the connection may trigger
       proxy_upstream_error, which checks ps->finished and skips. */
    if (ps->upstream_conn)
    {
        evhtp_connection_free(ps->upstream_conn);
        ps->upstream_conn = NULL;
    }
    proxy_cleanup(ps);
}

/* called when upstream response arrives */
static void proxy_upstream_cb(evhtp_request_t *upstream_req, void *arg)
{
    PROXY_STATE *ps = (PROXY_STATE *)arg;
    evhtp_request_t *client_req;
    unsigned int status;

    if (!ps)
        return;
    client_req = ps->client_req;
    if (ps->finished || !client_req)
    {
        /* nothing left to send; close the upstream next loop iteration */
        proxy_schedule_teardown(ps);
        return;
    }

    /* cancel timeout */
    if (ps->timeout_ev)
    {
        evtimer_del(ps->timeout_ev);
        event_free(ps->timeout_ev);
        ps->timeout_ev = NULL;
    }

    status = evhtp_request_status(upstream_req);

    if (ps->streaming)
    {
        /* headers and body already went out piece by piece */
        evhtp_send_reply_chunk_end(client_req);
        if (rp_server_logging) writelog(client_req, ps->status);
    }
    else
    {
        /* copy response headers */
        {
        struct proxy_hdr_arg ha = { client_req, ps->conf };
        evhtp_headers_for_each(upstream_req->headers_in, proxy_copy_resp_header, &ha);
    }

        /* copy response body */
        if (evbuffer_get_length(upstream_req->buffer_in) > 0)
            evbuffer_add_buffer(client_req->buffer_out, upstream_req->buffer_in);

        /* Close keep-alive after proxy responses so idle connections don't
           linger for the full connection timeout, tying up openconn slots. */
        evhtp_request_set_keepalive(client_req, 0);

        evhtp_send_reply(client_req, (evhtp_res)status);
        if (rp_server_logging) writelog(client_req, (int)status);
    }

    ps->finished = 1;
    /* done with the client; the upstream connection is closed next loop
       iteration rather than left open until the upstream drops it */
    proxy_unhook_client(client_req);
    ps->client_req = NULL;
    proxy_schedule_teardown(ps);
}

/* authMod for a proxy route: a protected path is checked as a file's is,
   with the session cookie.  -> 1 to go on; 0 when the request has been
   answered (403, redirect, bad path) or handed to a thread that can run
   the check. */
static int proxy_auth(evhtp_request_t *req, void *arg, evthr_t *thread, int thrno)
{
    int len = (int)strlen(req->uri->path->full), sp, protect, ok;
    char *s = duk_rp_url_decode(req->uri->path->full, &len);

    /* the upstream may decode and normalize the path: check that form too,
       or another spelling of a protected path would pass unchecked */
    sp = safepath(s);
    if (sp != 0)
    {
        free(s);
        if (sp == -2) send404(req); else send400(req);
        return 0;
    }
    free(s);
    s = auth_protected_form(req->uri->path->full);
    protect = s != NULL;
    if (!protect)
        return 1;
    /* the check runs JavaScript: not on a proxy-only thread */
    if (server_thread[thrno]->ctx == NULL)
    {
        evthr_t *js_thr = pick_js_thread();

        free(s);
        if (js_thr)
            redispatch_request(req, arg, thread, js_thr, 2);
        else
            proxy_send_error(req, 503, "Service Unavailable");
        return 0;
    }
    ok = auth_check_request(server_thread[thrno]->ctx, req, -1, thrno, s);
    free(s);
    return ok != 0;     /* 0: denied, and answered */
}

/* main proxy callback: registered with evhtp for proxy routes */
static void proxy_callback(evhtp_request_t *req, void *arg)
{
    PROXY_CONF *conf = (PROXY_CONF *)arg;
    evthr_t *thread = get_request_thr(req);
    int thrno = *((int *)evthr_get_aux(thread));
    RPTHR *thr = server_thread[thrno];
    struct event_base *base = thr->base;
    evhtp_connection_t *upstream_conn = NULL;
    evhtp_request_t *upstream_req = NULL;
    PROXY_STATE *ps = NULL;
    char *upstream_uri = NULL;
    char host_buf[512];
    char xff_buf[1024];
    const char *existing_xff;
    struct timeval tv;

    thread_local_server_thread_num = thrno;

    if (auth_mod_active && !proxy_auth(req, arg, thread, thrno))
        return;

    /* check for WebSocket upgrade - use bidirectional relay instead of HTTP proxy */
    {
        const char *conn_val = evhtp_header_find(req->headers_in, "Connection");
        const char *ug_val = evhtp_header_find(req->headers_in, "Upgrade");

        if (conn_val && ug_val &&
            strcasestr(conn_val, "upgrade") && strcasestr(ug_val, "websocket"))
        {
            proxy_ws_upgrade(req, conf, base, thr->dnsbase);
            return;
        }
    }

    REMALLOC(ps, sizeof(PROXY_STATE));
    memset(ps, 0, sizeof(PROXY_STATE));
    ps->client_req = req;
    ps->conf = conf;
    ps->base = base;

    /* create outbound connection */
#ifndef _WIN32
    if (conf->upstream_unix)
    {
        struct sockaddr_un sun;
        socklen_t slen = proxy_unix_addr(conf, &sun);
        void *sslctx = NULL;
#ifndef EVHTP_DISABLE_SSL
        if (conf->use_ssl)
            sslctx = conf->ssl_ctx;
#endif
        upstream_conn = evhtp_connection_new_sockaddr(base,
            (struct sockaddr *)&sun, (int)slen, sslctx);
    }
    else
#endif
#ifndef EVHTP_DISABLE_SSL
    if (conf->use_ssl)
    {
        upstream_conn = evhtp_connection_ssl_new_dns(
            base, thr->dnsbase,
            conf->upstream_host, conf->upstream_port,
            conf->ssl_ctx);
    }
    else
#endif
    {
        upstream_conn = evhtp_connection_new_dns(
            base, thr->dnsbase,
            conf->upstream_host, conf->upstream_port);
    }

    if (!upstream_conn)
    {
        proxy_send_error(req, 502, "Bad Gateway");
        free(ps);
        return;
    }

    ps->upstream_conn = upstream_conn;

    /* create upstream request */
    upstream_req = evhtp_request_new(proxy_upstream_cb, ps);

    /* set request-level error hook (fires on connect failure, etc.) */
    evhtp_request_set_hook(upstream_req,
        evhtp_hook_on_error, (evhtp_hook)proxy_upstream_error, ps);
    evhtp_request_set_hook(upstream_req,
        evhtp_hook_on_request_fini, (evhtp_hook)proxy_upstream_fini, ps);
    /* stream the response: reply starts at headers, body goes out as parsed */
    evhtp_request_set_hook(upstream_req,
        evhtp_hook_on_headers, (evhtp_hook)proxy_upstream_headers, ps);
    evhtp_request_set_hook(upstream_req,
        evhtp_hook_on_read, (evhtp_hook)proxy_upstream_read, ps);

    /* set error hook on client request so we detect client disconnect
       while the upstream request is in flight */
    evhtp_request_set_hook(req,
        evhtp_hook_on_error, (evhtp_hook)proxy_client_error, ps);
    /* on_error does not fire when the connection is freed outright (e.g.
       the client pipelines or sends junk after the request and the parser
       tears the connection down), so also learn about it from fini */
    evhtp_request_set_hook(req,
        evhtp_hook_on_request_fini, (evhtp_hook)proxy_client_fini, ps);

    /* copy client headers, skipping hop-by-hop */
    {
        struct proxy_hdr_arg ha = { upstream_req, conf };
        evhtp_headers_for_each(req->headers_in, proxy_copy_req_header, &ha);
    }

    /* set Host header to upstream */
    proxy_host_header(conf, host_buf, sizeof(host_buf));
    evhtp_headers_add_header(upstream_req->headers_out,
        evhtp_header_new("Host", host_buf, 0, 1));

    /* X-Forwarded-For */
    {
        evhtp_connection_t *client_conn = evhtp_request_get_connection(req);
        char client_ip[INET6_ADDRSTRLEN] = {0};

        sa_to_string(client_conn->saddr, client_ip, sizeof(client_ip));
        existing_xff = evhtp_header_find(req->headers_in, "X-Forwarded-For");
        if (existing_xff)
            snprintf(xff_buf, sizeof(xff_buf), "%s, %s", existing_xff, client_ip);
        else
            snprintf(xff_buf, sizeof(xff_buf), "%s", client_ip);
        evhtp_headers_add_header(upstream_req->headers_out,
            evhtp_header_new("X-Forwarded-For", xff_buf, 0, 1));
    }

    /* X-Forwarded-Proto — preserve existing (e.g. from upstream reverse proxy) */
    {
        const char *existing_proto = evhtp_header_find(req->headers_in, "X-Forwarded-Proto");
        evhtp_headers_add_header(upstream_req->headers_out,
            evhtp_header_new("X-Forwarded-Proto",
                existing_proto ? existing_proto : (rp_using_ssl ? "https" : "http"), 0,
                existing_proto ? 1 : 0));
    }

    /* X-Forwarded-Host — preserve existing (e.g. from upstream reverse proxy) */
    {
        const char *existing_fhost = evhtp_header_find(req->headers_in, "X-Forwarded-Host");
        if (existing_fhost) {
            evhtp_headers_add_header(upstream_req->headers_out,
                evhtp_header_new("X-Forwarded-Host", existing_fhost, 0, 1));
        } else {
            const char *orig_host = evhtp_header_find(req->headers_in, "Host");
            if (orig_host)
                evhtp_headers_add_header(upstream_req->headers_out,
                    evhtp_header_new("X-Forwarded-Host", orig_host, 0, 1));
        }
    }

    /* add configured extra headers */
    {
        int i;
        for (i = 0; i < conf->nheaders; i++)
            evhtp_headers_add_header(upstream_req->headers_out,
                evhtp_header_new(conf->hkeys[i], conf->hvals[i], 0, 0));
    }

    /* forward request body */
    if (evbuffer_get_length(req->buffer_in) > 0)
        evbuffer_add_buffer(upstream_req->buffer_out, req->buffer_in);

    /* build upstream URI */
    upstream_uri = proxy_rewrite_path(req, conf);

    /* deadline for the response headers; becomes an idle timer (or goes
       away) once they arrive, see proxy_arm_idle_timer */
    tv.tv_sec = conf->timeout_secs ? conf->timeout_secs : 30;
    tv.tv_usec = 0;
    ps->timeout_ev = evtimer_new(base, proxy_timeout_cb, ps);
    evtimer_add(ps->timeout_ev, &tv);

    /* send request to upstream */
    evhtp_make_request(upstream_conn, upstream_req, req->method, upstream_uri);

    free(upstream_uri);
}

/* ************************************************************
   WEBSOCKET PROXY - bidirectional byte relay after 101 handshake
   ************************************************************ */

/* Client request/connection freed during the handshake phase: drop our
   references so the upstream callbacks don't touch freed memory. */
static evhtp_res ws_proxy_client_fini(evhtp_request_t *req, void *arg)
{
    WS_PROXY_STATE *ws = (WS_PROXY_STATE *)arg;

    if (ws && !ws->handshake_done)
    {
        ws->client_req  = NULL;
        ws->client_conn = NULL;
    }
    return EVHTP_RES_OK;
}

static void ws_proxy_cleanup(WS_PROXY_STATE *ws)
{
    if (!ws) return;
    if (ws->timeout_ev)
    {
        evtimer_del(ws->timeout_ev);
        event_free(ws->timeout_ev);
        ws->timeout_ev = NULL;
    }
    /* unset client error hook to prevent use-after-free of ws
       during later connection teardown */
    proxy_unhook_client(ws->client_req);
    /* disable both bevs first to deactivate any pending events (e.g.
       an SSL write event already in the active queue) before freeing.
       Without this, bufferevent_finalize_cb_ can free the SSL object
       while a pending be_openssl_writeeventcb still references it. */
    if (ws->upstream_bev)
        bufferevent_disable(ws->upstream_bev, EV_READ | EV_WRITE);
    if (ws->client_bev)
        bufferevent_disable(ws->client_bev, EV_READ | EV_WRITE);
    if (ws->upstream_bev)
    {
        bufferevent_free(ws->upstream_bev);
        ws->upstream_bev = NULL;
    }
    if (ws->client_bev)
    {
        bufferevent_free(ws->client_bev);
        ws->client_bev = NULL;
    }
    /* after the relay phase, the evhtp connection object orphaned by
       take_ownership still exists — free it to release the openconn
       count and conn_head TAILQ entry.  client_conn->ssl was NULLed
       at takeover time so evhtp_connection_free won't touch freed SSL.
       During handshake (client_bev == NULL), evhtp still owns the
       connection so we must not free it here. */
    if (ws->handshake_done && ws->client_conn)
    {
        evhtp_connection_free(ws->client_conn);
        ws->client_conn = NULL;
    }
    free(ws);
}

/* relay: data arrived on one side, push to the other */
static void ws_relay_readcb(struct bufferevent *bev, void *arg)
{
    WS_PROXY_STATE *ws = (WS_PROXY_STATE *)arg;
    struct bufferevent *other;

    if (bev == ws->client_bev)
        other = ws->upstream_bev;
    else
        other = ws->client_bev;

    if (other)
        bufferevent_read_buffer(bev, bufferevent_get_output(other));
}

/* iterator: append header as raw "Key: Value\r\n" to evbuffer */
/*
static int ws_build_header(evhtp_kv_t *kv, void *arg)
{
    struct evbuffer *buf = (struct evbuffer *)arg;

    evbuffer_add(buf, kv->key, kv->klen);
    evbuffer_add(buf, ": ", 2);
    evbuffer_add(buf, kv->val, kv->vlen);
    evbuffer_add(buf, "\r\n", 2);
    return 0;
}
*/

/* relay: error or close on either side - tear down both */
static void ws_relay_eventcb(struct bufferevent *bev, short events, void *arg)
{
    WS_PROXY_STATE *ws = (WS_PROXY_STATE *)arg;
    (void)bev;

    if (events & (BEV_EVENT_EOF | BEV_EVENT_ERROR))
        ws_proxy_cleanup(ws);
}

/* called when upstream handshake times out */
static void ws_proxy_timeout_cb(evutil_socket_t fd, short events, void *arg)
{
    WS_PROXY_STATE *ws = (WS_PROXY_STATE *)arg;
    (void)fd; (void)events;

    if (!ws->handshake_done && ws->client_req)
        proxy_send_error(ws->client_req, 504, "Gateway Timeout");

    ws_proxy_cleanup(ws);
}

/* helper: find substring in non-null-terminated buffer */
static char *strnstr_local(const char *haystack, const char *needle, size_t len)
{
    size_t nlen = strlen(needle);
    size_t i;

    if (nlen > len) return NULL;
    for (i = 0; i <= len - nlen; i++)
    {
        if (memcmp(haystack + i, needle, nlen) == 0)
            return (char *)(haystack + i);
    }
    return NULL;
}

/* called when client disconnects during WebSocket handshake phase */
static void ws_proxy_client_error(evhtp_request_t *req,
    evhtp_error_flags errtype, void *arg)
{
    WS_PROXY_STATE *ws = (WS_PROXY_STATE *)arg;
    (void)req; (void)errtype;

    if (!ws) return;

    /* drop our hooks while req is still valid (see proxy_client_error) */
    proxy_unhook_client(req ? req : ws->client_req);

    /* mark client as gone so no callbacks try to send a reply */
    ws->client_req = NULL;
    ws->client_conn = NULL;

    ws_proxy_cleanup(ws);
}

/* upstream connected and 101 data arrives here */
static void ws_upstream_handshake_readcb(struct bufferevent *bev, void *arg)
{
    WS_PROXY_STATE *ws = (WS_PROXY_STATE *)arg;
    struct evbuffer *input = bufferevent_get_input(bev);
    size_t len = evbuffer_get_length(input);
    char *data;
    char *end_of_headers;

    if (len == 0) return;

    /* check if we have complete headers (look for \r\n\r\n) */
    data = (char *)evbuffer_pullup(input, len);
    if (!data) return;

    end_of_headers = strnstr_local(data, "\r\n\r\n", len);
    if (!end_of_headers)
    {
        /* if we've read too much without finding headers, abort */
        if (len > 8192)
        {
            if (ws->client_req)
                proxy_send_error(ws->client_req, 502, "Bad Gateway");
            ws_proxy_cleanup(ws);
        }
        return;  /* wait for more data */
    }

    /* check for "101" in the status line.  data from evbuffer_pullup is
       not NUL-terminated, so the search must be bounded by the headers. */
    if (len < 12 || !strnstr_local(data, " 101 ", (size_t)(end_of_headers + 4 - data)))
    {
        /* upstream didn't upgrade - forward the error response as-is */
        if (ws->client_req)
            proxy_send_error(ws->client_req, 502, "Bad Gateway");
        ws_proxy_cleanup(ws);
        return;
    }

    /* the client may have gone away while we waited for the upstream */
    if (!ws->client_req || !ws->client_conn)
    {
        ws_proxy_cleanup(ws);
        return;
    }

    /* cancel handshake timeout */
    if (ws->timeout_ev)
    {
        evtimer_del(ws->timeout_ev);
        event_free(ws->timeout_ev);
        ws->timeout_ev = NULL;
    }

    ws->handshake_done = 1;

    /* unset client error hook before taking ownership — after takeover,
       evhtp no longer manages this connection */
    evhtp_request_unset_hook(ws->client_req, evhtp_hook_on_error);
    evhtp_request_unset_hook(ws->client_req, evhtp_hook_on_request_fini);

    /* take ownership of client bufferevent from evhtp */
    ws->client_bev = evhtp_connection_take_ownership(ws->client_conn);

    /* the SSL object is now owned by the bev (BEV_OPT_CLOSE_ON_FREE).
       NULL it in the connection so evhtp_connection_free won't try to
       SSL_shutdown on a freed SSL later. */
    ws->client_conn->ssl = NULL;

    /* send the raw 101 response to the client (headers + \r\n\r\n) */
    {
        size_t hdr_len = (end_of_headers - data) + 4;  /* include \r\n\r\n */
        bufferevent_write(ws->client_bev, data, hdr_len);
        evbuffer_drain(input, hdr_len);
    }

    /* if there's any remaining data after the 101 headers (early WS frames),
       forward it to the client */
    if (evbuffer_get_length(input) > 0)
        bufferevent_read_buffer(bev, bufferevent_get_output(ws->client_bev));

    /* switch both sides to relay mode */
    bufferevent_setcb(ws->upstream_bev,
        ws_relay_readcb, NULL, ws_relay_eventcb, ws);
    bufferevent_setcb(ws->client_bev,
        ws_relay_readcb, NULL, ws_relay_eventcb, ws);

    bufferevent_enable(ws->client_bev, EV_READ | EV_WRITE);
    bufferevent_enable(ws->upstream_bev, EV_READ | EV_WRITE);

    /* we no longer need the evhtp request reference.
       keep client_conn — ws_proxy_cleanup will call evhtp_connection_free
       on it to release the leaked connection object + openconn count. */
    ws->client_req = NULL;
}

/* upstream connection event during handshake */
static void ws_upstream_handshake_eventcb(struct bufferevent *bev, short events, void *arg)
{
    WS_PROXY_STATE *ws = (WS_PROXY_STATE *)arg;
    (void)bev;

    if (events & BEV_EVENT_CONNECTED)
        return;  /* connection established, wait for readcb */

    if (events & (BEV_EVENT_ERROR | BEV_EVENT_EOF | BEV_EVENT_TIMEOUT))
    {
        if (!ws->handshake_done && ws->client_req)
            proxy_send_error(ws->client_req, 502, "Bad Gateway");
        ws_proxy_cleanup(ws);
    }
}

/* initiate WebSocket proxy: called from proxy_callback when upgrade detected */
static void proxy_ws_upgrade(evhtp_request_t *req, PROXY_CONF *conf,
    struct event_base *base, struct evdns_base *dnsbase)
{
    WS_PROXY_STATE *ws = NULL;
    struct evbuffer *req_buf;
    char *upstream_uri;
    char host_buf[512];
    struct timeval tv;

    CALLOC(ws, sizeof(WS_PROXY_STATE));
    ws->client_req = req;
    ws->client_conn = req->conn;
    ws->conf = conf;

    /* create raw TCP connection to upstream */
#ifndef EVHTP_DISABLE_SSL
    if (conf->use_ssl)
    {
        SSL *ssl = SSL_new(conf->ssl_ctx);
        if (!ssl)
        {
            proxy_send_error(req, 502, "Bad Gateway");
            free(ws);
            return;
        }
        SSL_set_tlsext_host_name(ssl, conf->upstream_host);
        ws->upstream_bev = bufferevent_openssl_socket_new(
            base, -1, ssl, BUFFEREVENT_SSL_CONNECTING, BEV_OPT_CLOSE_ON_FREE);
    }
    else
#endif
    {
        ws->upstream_bev = bufferevent_socket_new(base, -1, BEV_OPT_CLOSE_ON_FREE);
    }

    if (!ws->upstream_bev)
    {
        proxy_send_error(req, 502, "Bad Gateway");
        free(ws);
        return;
    }

    bufferevent_setcb(ws->upstream_bev,
        ws_upstream_handshake_readcb, NULL,
        ws_upstream_handshake_eventcb, ws);
    bufferevent_enable(ws->upstream_bev, EV_READ | EV_WRITE);

    /* set error hook on client request to detect client disconnect
       during the handshake phase */
    evhtp_request_set_hook(req,
        evhtp_hook_on_error, (evhtp_hook)ws_proxy_client_error, ws);
    /* ...and a fini hook, since a connection freed outright never runs
       on_error and would leave client_req/client_conn dangling */
    evhtp_request_set_hook(req,
        evhtp_hook_on_request_fini, (evhtp_hook)ws_proxy_client_fini, ws);

    /* connect to upstream */
#ifndef _WIN32
    if (conf->upstream_unix)
    {
        struct sockaddr_un sun;
        socklen_t slen = proxy_unix_addr(conf, &sun);

        if (bufferevent_socket_connect(ws->upstream_bev,
                (struct sockaddr *)&sun, (int)slen) < 0)
        {
            proxy_send_error(req, 502, "Bad Gateway");
            ws_proxy_cleanup(ws);
            return;
        }
    }
    else
#endif
    if (dnsbase)
    {
        int ret = bufferevent_socket_connect_hostname(ws->upstream_bev,
                dnsbase, AF_UNSPEC,
                conf->upstream_host, conf->upstream_port);
        if (ret < 0)
        {
            proxy_send_error(req, 502, "Bad Gateway");
            ws_proxy_cleanup(ws);
            return;
        }
    }
    else
    {
        struct sockaddr_in sin;
        memset(&sin, 0, sizeof(sin));
        sin.sin_family = AF_INET;
        sin.sin_port = htons(conf->upstream_port);
        if (inet_pton(AF_INET, conf->upstream_host, &sin.sin_addr) <= 0)
        {
            proxy_send_error(req, 502, "Bad Gateway");
            ws_proxy_cleanup(ws);
            return;
        }
        if (bufferevent_socket_connect(ws->upstream_bev,
                (struct sockaddr *)&sin, sizeof(sin)) < 0)
        {
            proxy_send_error(req, 502, "Bad Gateway");
            ws_proxy_cleanup(ws);
            return;
        }
    }

    /* build the raw HTTP upgrade request */
    req_buf = evbuffer_new();
    upstream_uri = proxy_rewrite_path(req, conf);

    /* request line: GET /path HTTP/1.1\r\n */
    /* note: upstream_uri from proxy_rewrite_path() already includes query string */
    evbuffer_add_printf(req_buf, "GET %s", upstream_uri);
    evbuffer_add(req_buf, " HTTP/1.1\r\n", 11);
    free(upstream_uri);

    /* Host header */
    proxy_host_header(conf, host_buf, sizeof(host_buf));
    evbuffer_add_printf(req_buf, "Host: %s\r\n", host_buf);

    /* copy all client headers INCLUDING WebSocket ones (Upgrade, Connection,
       Sec-WebSocket-Key, etc.) but skip Host and X-Forwarded-* (set below) */
    {
        evhtp_kv_t *kv;
        TAILQ_FOREACH(kv, req->headers_in, next)
        {
            if (!strcasecmp(kv->key, "Host") ||
                !strcasecmp(kv->key, "X-Forwarded-For") ||
                !strcasecmp(kv->key, "X-Forwarded-Proto") ||
                !strcasecmp(kv->key, "X-Forwarded-Host"))
                continue;
            {
                char *newval;

                if (!proxy_forward_req_header(conf, kv, &newval))
                    continue;
                evbuffer_add(req_buf, kv->key, kv->klen);
                evbuffer_add(req_buf, ": ", 2);
                if (newval)
                    evbuffer_add(req_buf, newval, strlen(newval));
                else
                    evbuffer_add(req_buf, kv->val, kv->vlen);
                evbuffer_add(req_buf, "\r\n", 2);
                free(newval);
            }
        }
    }

    /* X-Forwarded-For */
    {
        evhtp_connection_t *client_conn = evhtp_request_get_connection(req);
        char client_ip[INET6_ADDRSTRLEN] = {0};
        const char *existing_xff;
        char xff_buf[512];

        sa_to_string(client_conn->saddr, client_ip, sizeof(client_ip));
        existing_xff = evhtp_header_find(req->headers_in, "X-Forwarded-For");
        if (existing_xff)
            snprintf(xff_buf, sizeof(xff_buf), "%s, %s", existing_xff, client_ip);
        else
            snprintf(xff_buf, sizeof(xff_buf), "%s", client_ip);
        evbuffer_add_printf(req_buf, "X-Forwarded-For: %s\r\n", xff_buf);
    }

    /* X-Forwarded-Proto — preserve existing (e.g. from upstream reverse proxy) */
    {
        const char *existing_proto = evhtp_header_find(req->headers_in, "X-Forwarded-Proto");
        evbuffer_add_printf(req_buf, "X-Forwarded-Proto: %s\r\n",
            existing_proto ? existing_proto : (rp_using_ssl ? "https" : "http"));
    }

    /* X-Forwarded-Host */
    {
        const char *orig_host = evhtp_header_find(req->headers_in, "Host");
        if (orig_host)
            evbuffer_add_printf(req_buf, "X-Forwarded-Host: %s\r\n", orig_host);
    }

    /* extra configured headers */
    {
        int i;
        for (i = 0; i < conf->nheaders; i++)
            evbuffer_add_printf(req_buf, "%s: %s\r\n",
                conf->hkeys[i], conf->hvals[i]);
    }

    /* end of headers */
    evbuffer_add(req_buf, "\r\n", 2);

    /* send the raw request to upstream */
    bufferevent_write_buffer(ws->upstream_bev, req_buf);
    evbuffer_free(req_buf);

    /* handshake timeout */
    tv.tv_sec = conf->timeout_secs ? conf->timeout_secs : 30;
    tv.tv_usec = 0;
    ws->timeout_ev = evtimer_new(base, ws_proxy_timeout_cb, ws);
    evtimer_add(ws->timeout_ev, &tv);
}

/* ---- end WebSocket proxy ---- */

/* ---- re-dispatch: JS request landed on a proxy-only thread ---- */

/* struct proxy_redispatch_s and forward declarations are above fileserver() */

static void redispatch_to_js_thread(evthr_t *thr, void *arg, void *shared)
{
    struct proxy_redispatch_s *rd = (struct proxy_redispatch_s *)arg;
    (void)shared;

    /* migrate the connection's bufferevent to this thread's event_base */
    if (evhtp_connection_migrate(rd->req->conn, evthr_get_base(thr), thr) != 0)
    {
        /* migration failed - send 503 on original thread is not possible,
           the bev is gone.  Just clean up. */
        free(rd);
        return;
    }

    /* openconn was moved to this thread by the dispatcher at defer time */

    /* invoke the original callback on this JS-capable thread */
    if (rd->is_fileserver == 2)
        proxy_callback(rd->req, rd->cbarg);
    else if (rd->is_fileserver)
        fileserver(rd->req, rd->cbarg);
    else
        http_callback(rd->req, rd->cbarg);

    free(rd);
}

/* pick the least-loaded JS-capable thread using server_thread[] array */
static evthr_t *pick_js_thread(void)
{
    evthr_t *min_thread = NULL;
    int min_openconn = -1;
    int i;

    for (i = 0; i < js_thread_count; i++)
    {
        RPTHR *thr = server_thread[i];
        evthr_t *et;

        if (!thr || !thr->evthr)
            continue;

        et = (evthr_t *)thr->evthr;

        if (et->openconn == 0)
            return et;  /* idle thread, use immediately */

        if (min_thread == NULL || et->openconn < min_openconn)
        {
            min_thread = et;
            min_openconn = et->openconn;
        }
    }
    return min_thread;
}

/* ---- end reverse proxy functions ---- */

/* least-loaded thread within a thread-limit set (idle first) */
static evthr_t *tl_pick_thread(tl_set *set)
{
    evthr_t *min_thread = NULL;
    int min_openconn = -1;
    /* unsigned: a signed counter goes negative after 2^31 hand-offs, and
       a negative modulo would index the thread array out of bounds */
    unsigned int start = (unsigned int)__sync_fetch_and_add(&set->rr, 1);
    int j;

    for (j = 0; j < set->nthreads; j++)
    {
        RPTHR *thr = server_thread[set->threads[(start + (unsigned int)j) % (unsigned int)set->nthreads]];
        evthr_t *et;

        if (!thr || !thr->evthr)
            continue;

        et = (evthr_t *)thr->evthr;

        if (et->openconn == 0)
            return et;

        if (min_thread == NULL || et->openconn < min_openconn)
        {
            min_thread = et;
            min_openconn = et->openconn;
        }
    }
    return min_thread;
}

/* thread for a JS request that must leave the current thread:
   the rule's set if the path is limited, otherwise any JS thread */
static evthr_t *tl_pick_js_thread(evhtp_request_t *req)
{
    if (tl_num_rules)
    {
        tl_rule *rule = tl_match(req->uri->path->full);
        if (rule)
        {
            evthr_t *et = tl_pick_thread(rule->set);
            if (et)
                return et;
        }
    }
    return pick_js_thread();
}

static void http_callback(evhtp_request_t *req, void *arg)
{
    DHS newdhs={0}, *dhs = (DHS*)arg;
    int thrno = 0;
    duk_context *ctx;
    evthr_t *thread = get_request_thr(req);
    RPTHR *thr=NULL;

    thread_local_server_thread_num = thrno = *((int *)evthr_get_aux(thread));

    thr = server_thread[thrno];

    /* if this is a proxy-only thread (no Duktape), re-dispatch to a JS thread */
    if (thr->ctx == NULL)
    {
        evthr_t *js_thr = tl_pick_js_thread(req);
        if (js_thr)
            redispatch_request(req, arg, thread, js_thr, 0);
        else
        {
            proxy_send_error(req, 503, "Service Unavailable");
        }
        return;
    }

    /* thread limiter: a limited path runs only on its assigned threads.
       Same hand-off as the proxy re-dispatch above; the target thread
       re-enters http_callback and passes this check. */
    if (tl_num_rules)
    {
        tl_rule *rule = tl_match(req->uri->path->full);
        if (rule && !rule->set->inset[thrno])
        {
            evthr_t *target = tl_pick_thread(rule->set);
            if (target)
            {
                redispatch_request(req, arg, thread, target, 0);
                return;
            }
            /* no member thread is up yet (startup): serve it here */
        }
    }

    ctx = thr->ctx;

    /* rate limiter — before any JS or auth processing */
    if (!rl_check(req))
    {
        send429(req);
        return;
    }

#ifdef __linux__
    if(allow_user_switch && unprivu)
    {
        syscall(SYS_setresgid,0,0,-1);
        syscall(SYS_setresuid,0,0,-1);
        if (syscall(SYS_setresgid, unprivg, unprivg, -1) == -1)
        {
            RP_THROW(ctx, "http_callback: error setting group, setgid() failed");
        }

        if (syscall(SYS_setresuid, unprivu, unprivu, -1) == -1)
        {
            RP_THROW(ctx, "http_callback: error setting user, setuid() failed");
        }
    }
#endif

    /* ****************************
      setup duk function callback
       **************************** */
    newdhs.ctx = ctx;
    newdhs.req = req;
    newdhs.func_idx = dhs->func_idx;
    newdhs.timeout = dhs->timeout;
    newdhs.threadno = (uint16_t)thrno;
    newdhs.pathlen = dhs->pathlen;
    newdhs.module=dhs->module;
    newdhs.module_name=NULL;
    newdhs.aux=dhs->aux;
    //newdhs.reqpath=strdup(req->uri->path->full);
    newdhs.reqpath=req->uri->path->full;
    newdhs.bufsz = 0;
    newdhs.bufpos = 0;
    newdhs.auxbuf= NULL;
    newdhs.freeme=0;
    newdhs.skip_wrap=dhs->skip_wrap;
    dhs = &newdhs;


    /* if a ws callback has been set */
    if(req->cb_has_websock)
    {
        /* if this is not a websocket connection */
        if(!req->websock)
        {
            req->cb_has_websock=0; //otherwise send404 will come back here with infinite recursion.
            send404(req);
            return;
        }
        else
        {
            /* no timeout */
            evhtp_connection_set_timeouts(evhtp_request_get_connection(req), NULL, NULL);
            /* get context that is specifically for websockets (with no timeouts allowed) */
            dhs->ctx = thr->wsctx;
            thr->ctx = thr->wsctx;  //switch back after this event is done.
            ctx = thr->wsctx; //for use in this func only
        }
    }

    /* stack must start empty */
    RP_EMPTY_STACK(ctx);

    duk_get_global_string(ctx, DUK_HIDDEN_SYMBOL("thread_funcstash")); //this should be at index 0;
    //printf("dhs req path = %s, module=%d\n",dhs->reqpath, dhs->module);
    if(dhs->module==MODULE_FILE)
    {
        int res=0;
        /* format for the module_file object in array at position dhs->func_idx:
            {
                "module"   : "mymodule",
                "mymodule" : cb_func     //if loaded
            }
        */
        duk_get_prop_index(ctx, 0, (duk_uarridx_t)dhs->func_idx);
        duk_get_prop_string(ctx,-1,"module");
        dhs->module_name=strdup(duk_get_string(ctx,-1));
        duk_pop_2(ctx);
        dhs->mod_exact_from = 0;        /* a module named in the map: its path is not from the URL */
        res=getmod(dhs);

        if(res==-1)
        {
            free(dhs->module_name);
            dhs->module_name=NULL;
            goto http_req_end;
        }
        else if (res == 0)
        {
            send404(dhs->req);
            free(dhs->module_name);
            goto http_req_end;
        }
    }
    else if (dhs->module==MODULE_PATH)
    {
        int res=getmod_path(dhs);
        if(res==-1)
        {
            free(dhs->module_name);
            goto http_req_end;
        }
        else if (res==0)
        {
            //printf("sending 404 from http_callback\n");
            send404(dhs->req);
            free(dhs->module_name);
            goto http_req_end;
        }
    }

    if(!dhs->skip_wrap)
    {
        if(dhs_beginfuncs && dhs_beginfuncs[thrno])
        {
            DHS *dhs_beginfunc = dhs_beginfuncs[thrno];

            if(dhs_beginfunc->module==MODULE_FILE)
            {
                int res=0;
                dhs_beginfunc->ctx = ctx;
                dhs_beginfunc->req = req;
                res=getmod(dhs_beginfunc);

                if(res==-1) //script error
                    goto http_req_end;

                /* do nothing if beginFunc is missing, error to stderr later in http_dothread
                else if (res == 0) ...
                */
            }
        }

        if(dhs_endfuncs && dhs_endfuncs[thrno])
        {
            DHS* dhs_endfunc = dhs_endfuncs[thrno];

            if(dhs_endfunc->module==MODULE_FILE)
            {
                int res=0;
                dhs_endfunc->ctx = ctx;
                dhs_endfunc->req = req;
                res=getmod(dhs_endfunc);

                if(res==-1) //script error
                    goto http_req_end;

                /* do nothing if beginFunc is missing, error to stderr later in http_dothread
                else if (res == 0) ...
                */
            }
        }
    }

    if(duk_get_global_string(ctx, DUK_HIDDEN_SYMBOL("fdhs")))
    {
        //if not NULL, it is the old one from websock functions, if wsSend was never called
        DHS *fdhs = duk_get_pointer(ctx, -1);
        if(fdhs)
        {
            fdhs = free_dhs(fdhs);
        }
    }
    duk_pop(ctx);

    duk_push_pointer(ctx, (void*) dhs);
    duk_put_global_string(ctx, DUK_HIDDEN_SYMBOL("dhs"));

    /* do JS callback in a thread if there is a scriptTimeout
       otherwise, just do callback.  Then send output to client */
    http_thread_callback(req, dhs, thrno);

    /* cleanup */
    free(dhs->module_name);

    //dhs is gone at end of this function
    //so we mark it as such
    // also note that if redo_ctx, dhs->ctx and thr->ctx has changed and ctx is invalid
    duk_push_pointer(dhs->ctx, (void*) NULL);
    duk_put_global_string(dhs->ctx, DUK_HIDDEN_SYMBOL("dhs"));

    http_req_end:

    // we should only have thread_funcstash on top, but remove everything anyway
    //while (duk_get_top(ctx) > 0) duk_pop(ctx);
    RP_EMPTY_STACK(dhs->ctx);
    thr->ctx = thr->htctx;  //switch back as necessary

    return;
}

/* rampart: pre-bound listening sockets.
   To let privileges be dropped before worker-context creation, the privileged
   bind() is done up front (evhtp_prebind_socket, while still root) and the
   resulting fd attached later by bind_sock_port() via evhtp_accept_socket()
   (which needs no privilege -- it does the listen()). The early pass in start()
   pushes one entry per legacy bind: entry, in bind: order; bind_sock_port()
   consumes them in the same order. The stored (ip,port) is verified on consume
   so any ordering drift fails loudly instead of attaching the wrong socket.
   Only the legacy bind: path uses this for now -- listen mode and httpRedirect
   get -1 from prebind_take() and fall back to a live evhtp_bind_socket(). */

/* Holds any bind address: "1.2.3.4", "ipv6:::1", "fd:3", or "unix:/path",
   whose path can be about 108 bytes at most. */
#define BINDADDRSZ 256
#define BIND_IS_UNIX(a) (!strncmp((a), "unix:", 5))
#define BIND_IS_FD(a)   (!strncmp((a), "fd:", 3))

typedef struct {
    char            ipport[BINDADDRSZ];
    uint16_t        port;
    evutil_socket_t fd;
} rp_prebound_t;

static rp_prebound_t *rp_prebound      = NULL;
static int            rp_prebound_n    = 0;
static int            rp_prebound_used = 0;

static void prebind_push(const char *ip, uint16_t port, evutil_socket_t fd)
{
    REMALLOC(rp_prebound, sizeof(rp_prebound_t) * (rp_prebound_n + 1));
    snprintf(rp_prebound[rp_prebound_n].ipport, BINDADDRSZ, "%s", ip);
    rp_prebound[rp_prebound_n].port = port;
    rp_prebound[rp_prebound_n].fd   = fd;
    rp_prebound_n++;
}

/* Return the next pre-bound fd if it matches (ip,port); else -1 so the caller
   binds live. A mismatch while entries remain means the early pass and the
   attach pass walked bind: differently -- warn; the live bind that follows then
   fails with EADDRINUSE (the orphaned pre-bound fd still holds the port), so
   startup fails rather than silently attaching the wrong socket. */
static evutil_socket_t prebind_take(const char *ip, uint16_t port)
{
    rp_prebound_t *p;
    if (rp_prebound_used >= rp_prebound_n)
        return -1;
    p = &rp_prebound[rp_prebound_used];
    if (p->port != port || strcmp(p->ipport, ip) != 0)
    {
        fprintf(stderr, "server.start: pre-bind order mismatch "
                "(expected %s:%d, attaching %s:%d)\n",
                p->ipport, (int)p->port, ip, (int)port);
        return -1;
    }
    rp_prebound_used++;
    return p->fd;
}

/* "unix:/path".  The file stays when the server ends (by a signal, usually),
   so one that nothing answers on is replaced; one in use is not. */
static evutil_socket_t prebind_unix(const char *baddr)
{
#if defined(NO_SYS_UN) || defined(_WIN32)
    errno = EAFNOSUPPORT;
    return -1;
#else
    const char *path = baddr + 5;
    struct sockaddr_un sun;
    struct stat st;
    evutil_socket_t fd;
    int r;

    if (strlen(path) >= sizeof(sun.sun_path))
    {
        errno = ENAMETOOLONG;
        return -1;
    }
    if (lstat(path, &st) == 0)
    {
        if (!S_ISSOCK(st.st_mode))
        {
            errno = EEXIST;
            return -1;
        }
        memset(&sun, 0, sizeof(sun));
        sun.sun_family = AF_UNIX;
        strcpy(sun.sun_path, path);
        if ((fd = socket(AF_UNIX, SOCK_STREAM, 0)) == -1)
            return -1;
        evutil_make_socket_nonblocking(fd);     /* a full queue is also in use */
        r = connect(fd, (struct sockaddr *)&sun, sizeof(sun)) == 0 ? EADDRINUSE : errno;
        if (r == EAGAIN || r == EINPROGRESS)
            r = EADDRINUSE;
        close(fd);
        if (r != ECONNREFUSED)
        {
            errno = r;
            return -1;
        }
        if (unlink(path) == -1)
            return -1;
    }
    if ((fd = evhtp_prebind_socket(baddr, 0)) == -1)
        return -1;
    /* started as root, to become `user': the socket is that user's, as it
       would be had the bind come after the change */
    if (unprivu && chown(path, unprivu, unprivg) == -1)
    {
        r = errno;
        close(fd);
        unlink(path);
        errno = r;
        return -1;
    }
    return fd;
#endif
}

/* "fd:N": a socket made by whatever started us, and bound if not listening */
static evutil_socket_t prebind_fd(const char *baddr)
{
#ifdef _WIN32
    errno = EOPNOTSUPP;
    return -1;
#else
    struct sockaddr_storage ss;
    socklen_t len = sizeof(int);
    int type = 0, i, fd = atoi(baddr + 3);

    for (i = 0; i < rp_prebound_n; i++)
        if (rp_prebound[i].fd == fd)        /* named twice, or one of ours */
        {
            errno = EADDRINUSE;
            return -1;
        }
    if (getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &len) == -1)
        return -1;                          /* EBADF, ENOTSOCK */
    memset(&ss, 0, sizeof(ss));
    len = sizeof(ss);
    if (type != SOCK_STREAM || getsockname(fd, (struct sockaddr *)&ss, &len) == -1 ||
        (ss.ss_family == AF_INET  && !((struct sockaddr_in *)&ss)->sin_port) ||
        (ss.ss_family == AF_INET6 && !((struct sockaddr_in6 *)&ss)->sin6_port))
    {
        errno = EINVAL;                     /* not a bound stream socket */
        return -1;
    }
    len = sizeof(ss);
    if (getpeername(fd, (struct sockaddr *)&ss, &len) == 0)
    {
        errno = EISCONN;                    /* a connection, not a listener */
        return -1;
    }
    signal(SIGPIPE, SIG_IGN);               /* as evhtp does when it binds */
    evutil_make_socket_closeonexec(fd);
    evutil_make_socket_nonblocking(fd);
    return fd;
#endif
}

static evutil_socket_t prebind(const char *ip, uint16_t port)
{
    if (BIND_IS_UNIX(ip))
        return prebind_unix(ip);
    if (BIND_IS_FD(ip))
        return prebind_fd(ip);
    return evhtp_prebind_socket(ip, port);
}

/* For messages: "1.2.3.4 port 80", "[::1] port 80", "unix:/path", "fd:3" */
static const char *bind_desc(const char *ip, uint16_t port, char *buf, size_t bufsz)
{
    if (BIND_IS_UNIX(ip) || BIND_IS_FD(ip))
        snprintf(buf, bufsz, "%s", ip);
    else if (!strncmp("ipv6:", ip, 5))
        snprintf(buf, bufsz, "[%s] port %d", ip + 5, (int)port);
    else
        snprintf(buf, bufsz, "%s port %d", ip, (int)port);
    return buf;
}
#define BINDDESC(ip, port) bind_desc((ip), (port), (char [BINDADDRSZ + 16]){0}, BINDADDRSZ + 16)

/* bind to addr and port.  Return mallocd string of addr, which
   in the case of ipv6 may differ from ip passed to function */

char *bind_sock_port(evhtp_t *htp, const char *ip, uint16_t port, int backlog)
{
    struct sockaddr_storage sin;
    socklen_t len = sizeof(struct sockaddr_storage);
    evutil_socket_t pfd = prebind_take(ip, port);

    if (pfd != -1)
    {
        /* attach a socket bound earlier while privileged; evhtp_accept_socket
           does the listen() and needs no privilege */
        if (evhtp_accept_socket(htp, pfd, backlog) != 0)
        {
            evutil_closesocket(pfd);
            return NULL;
        }
    }
    else if (BIND_IS_UNIX(ip) || BIND_IS_FD(ip))
        return NULL;        /* always bound up front */
    else if (evhtp_bind_socket(htp, ip, port, backlog) != 0)
        return NULL;

    if (BIND_IS_UNIX(ip) || BIND_IS_FD(ip))
    {
        if (port)
            fprintf(access_fh, "binding to %s port %d\n", ip, port);
        else
            fprintf(access_fh, "binding to %s\n", ip);
        return strdup(ip);
    }

    if (getsockname(
            evconnlistener_get_fd(htp->servers[htp->nservers-1]),
                (struct sockaddr *)&sin, &len) == 0)
    {
        char addr[INET6_ADDRSTRLEN];

        sa_to_string(&sin, addr, INET6_ADDRSTRLEN);
        port = ntohs(((struct sockaddr_in *)&sin)->sin_port);
        if (((struct sockaddr *)&sin)->sa_family == AF_INET6)
        {
            unsigned char a[sizeof(struct in6_addr)];

            /* compress our ipv6 address to compare */
            if (inet_pton(AF_INET6, &ip[5], a) == 1)
            {
                char buf[INET6_ADDRSTRLEN];
                if (inet_ntop(AF_INET6, a, buf, INET6_ADDRSTRLEN) == NULL)
                {
                    return NULL;
                }
                /* compare given compressed *ip with what we are actually bound to */
                if (strcmp(buf, addr) != 0)
                    return NULL;
            }
            else
                return NULL;
        }
        else
        {
            /*  ipv4 doesn't get compressed, it fails above if something like 127.0.0.001 */
            if (strcmp(ip, addr) != 0)
                return NULL;
        }
        fprintf(access_fh, "binding to %s port %d\n", addr, port);
        return strdup(addr);
    }

    return NULL;
}

/*
void testcb(evhtp_request_t *req, void *arg)
{
    char rep[] = "hello world";
    evbuffer_add_printf(req->buffer_out, "%s", rep);
    evhtp_send_reply(req, EVHTP_RES_OK); // for pure speed in testing - no logs
}
*/

pthread_mutex_t thread_setup_lock;
#define SETUPLOCK RP_PTLOCK(&thread_setup_lock)
#define SETUPUNLOCK RP_PTUNLOCK(&thread_setup_lock)
#define SETUPLOCK_INIT RP_PTINIT(&thread_setup_lock)

/* rampart: set once the privilege drop has been done on the MAIN thread (new
   path, when ports are pre-bound). When set, initThread's legacy per-thread
   drop is skipped. */
static int g_privs_dropped = 0;

/* rampart: drop to the unprivileged user/group. Used by the new main-thread
   path (after pre-binding ports, before worker-context creation) so that
   preThreadFunc and the workers run unprivileged. On Linux glibc's setres*id
   applies process-wide and threads created afterwards inherit the dropped
   credentials; this mirrors the original initThread drop (including the
   allowUserSwitching saved-id behavior) minus the per-thread lock. No-op if
   not running with an unprivileged user configured. */
static void rp_drop_privileges(duk_context *ctx)
{
    if (!unprivu)
        return;

    /* setgid()/setuid() do not touch the supplementary groups: give the
       process the group list login/su would, instead of leaving it with
       root's.  Needs root, so it runs before the drop below. */
    if (*unprivname && initgroups(unprivname, unprivg) == -1)
        RP_THROW(ctx, "server.start: error setting supplementary groups for user '%s', initgroups() failed: %s",
                 unprivname, strerror(errno));

#ifdef __linux__
    {
        gid_t sgid = -1;
        uid_t suid = -1;
        if (!allow_user_switch)
        {
            sgid = unprivg;
            suid = unprivu;
        }
        if (setresgid(unprivg, unprivg, sgid) == -1)
            RP_THROW(ctx, "server.start: error setting group, setgid() failed");
        if (setresuid(unprivu, unprivu, suid) == -1)
            RP_THROW(ctx, "server.start: error setting user, setuid() failed");
    }
#else
    if (setgid(unprivg) == -1)
        RP_THROW(ctx, "server.start: error setting group, setgid() failed");
    if (setuid(unprivu) == -1)
        RP_THROW(ctx, "server.start: error setting user, setuid() failed");
#endif
    /* setuid() does not touch the environment, so without this the server
       would keep root's $HOME after the drop and every ~/.rampart lookup
       (module search path, rampart-models' ~/.rampart/models store, ...)
       would resolve into /root -- unreadable and unwritable for the user
       we just became.  Set it to the passwd entry of `user:', the way
       login/su do.  Runs before any threads exist. */
    if (*unprivhome)
        rp_set_home_dir(unprivhome);
    if (*unprivname)
    {
        setenv("USER", unprivname, 1);
        setenv("LOGNAME", unprivname, 1);
    }
    g_privs_dropped = 1;
}

/* rampart: SSL cert/key are loaded into ssl_config->cert_buf / key_buf as
   in-memory PEM, so the (possibly unprivileged, post-drop) server never opens
   the key/cert files. They are set either from the sslCert/sslKey options (a
   String or Buffer of PEM) or by reading sslCertFile/sslKeyFile as root before
   the privilege drop. This also lets letsencrypt keys (behind a 0700 dir) work
   after dropping privileges. */

/* malloc'd NUL-terminated copy of a PEM value given as a String or a Buffer;
   NULL if the arg is neither. */
static char *rp_pem_dup_arg(duk_context *ctx, duk_idx_t idx)
{
    if (duk_is_buffer_data(ctx, idx))
    {
        duk_size_t len = 0;
        const char *p = duk_get_buffer_data(ctx, idx, &len);
        char *s = NULL;
        REMALLOC(s, (size_t)len + 1);
        if (len) memcpy(s, p, (size_t)len);
        s[len] = '\0';
        return s;
    }
    if (duk_is_string(ctx, idx))
        return strdup(duk_get_string(ctx, idx));
    return NULL;
}

/* read a whole file into a malloc'd NUL-terminated PEM buffer (as root, before
   the drop). NULL on error (errno set). */
static char *rp_read_file_pem(const char *path)
{
    FILE  *f = fopen(path, "rb");
    long   n;
    char  *buf = NULL;
    size_t rd;
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0 || (n = ftell(f)) < 0) { fclose(f); return NULL; }
    fseek(f, 0, SEEK_SET);
    REMALLOC(buf, (size_t)n + 1);
    rd = fread(buf, 1, (size_t)n, f);
    fclose(f);
    buf[rd] = '\0';
    return buf;
}

void initThread(evhtp_t *htp, evthr_t *evthr, void *arg)
{
    int *thrno = NULL;
    duk_context *ctx;
    struct event_base *base = evthr_get_base(evthr);
    RPTHR *thr=NULL;

    SETUPLOCK;

    REMALLOC(thrno, sizeof(int));

    /* drop privileges here, after binding port.
       Skipped when the new pre-bind path already dropped on the main thread
       (g_privs_dropped); still used for listen: / secure: legacy fallback. */
    /* Runs on the first worker thread, so a failure here cannot throw:
       main_ctx belongs to the main thread, which is still using it. */
    if(unprivu && !gl_threadno && !g_privs_dropped)
    {
// As a very risky thing to do and as this only works on linux
// this is and always will be an undocumented "feature".  
// Use at your own risk.
#ifdef __linux__
        // if not explicitely allowed, set suid to unpriv user
        // this prevents any changes back to root or any other user
        {
            gid_t sgid=-1;
            uid_t suid=-1;

            if(!allow_user_switch)
            {
                sgid = unprivg;
                suid = unprivu; 
            }

            if (setresgid(unprivg, unprivg, sgid) == -1)
            {
                SETUPUNLOCK;
                fprintf(stderr, "server.start: error setting group, setgid() failed\n");
                fflush(stderr);
                _exit(1);
            }
            if (setresuid(unprivu, unprivu, suid) == -1)
            {
                SETUPUNLOCK;
                fprintf(stderr, "server.start: error setting user, setuid() failed\n");
                fflush(stderr);
                _exit(1);
            }
        }
#else
        if (setgid(unprivg) == -1)
        {
            SETUPUNLOCK;
            fprintf(stderr, "server.start: error setting group, setgid() failed\n");
            fflush(stderr);
            _exit(1);
        }
        if (setuid(unprivu) == -1)
        {
            SETUPUNLOCK;
            fprintf(stderr, "server.start: error setting user, setuid() failed\n");
            fflush(stderr);
            _exit(1);
        }
#endif
    }

    *thrno = gl_threadno++;
    add_exit_func(simplefree, thrno);
    evthr_set_aux(evthr, thrno);
    thr=server_thread[*thrno];
    thr->base=base;
    thr->self=pthread_self();
    thr->evthr=evthr;

    /* proxy-only thread: no Duktape context, just needs dnsbase */
    if (thr->ctx == NULL)
    {
        struct evdns_base *dnsbase = rp_evdns_base_new(base,
            EVDNS_BASE_DISABLE_WHEN_INACTIVE);
        if (dnsbase)
            rp_dns_base_add_system_nameservers(dnsbase);
        thr->dnsbase = dnsbase;
        thread_local_no_js = 1;
        SETUPUNLOCK;
        return;
    }

    set_thread_num(thr->index); // remember, not the same as thrno!!!

    /* for http requests, subject to timeout */
    ctx=thr->ctx;

    duk_put_global_string(ctx, DUK_HIDDEN_SYMBOL("thread_funcstash"));

    /* for websocket requests, no timeout */
    ctx=thr->wsctx;

    duk_put_global_string(ctx, DUK_HIDDEN_SYMBOL("thread_funcstash"));

    /* for rampart-net - evdns_base must be inserted before loop starts
       or it holds exit -- though in rampart-server it is not so important
       since server only exits with kill/ctrl-c.  However we still
       need to make a dnsbase and store the pointer to be freed upon exit.
    */
    thr->dnsbase = rp_make_dns_base(ctx, base);

    // copy dhs_beginfunc_template to dhs_beginfuncs
    if(dhs_beginfunc_template)
    {
        if(!dhs_beginfuncs)
            REMALLOC(dhs_beginfuncs, sizeof (DHS *) * totnthreads);

        dhs_beginfuncs[*thrno]=clone_dhs(dhs_beginfunc_template);
    }

    // copy dhs_endfunc_template to dhs_endfuncs
    if(dhs_endfunc_template)
    {
        if(!dhs_endfuncs)
            REMALLOC(dhs_endfuncs, sizeof (DHS *) * totnthreads);

        dhs_endfuncs[*thrno]=clone_dhs(dhs_endfunc_template);
    }

    /* authMod: copy the config hidden symbol to this thread's context
       so the auth module can read it when loaded lazily.
       (Inline functions were already copied during config parsing.) */
    if(auth_mod_active && auth_mod_name_cached && auth_conf_cbor)
    {
        /* this thread's context only */
        void *b = duk_push_fixed_buffer(ctx, auth_conf_cbor_len);
        memcpy(b, auth_conf_cbor, (size_t)auth_conf_cbor_len);
        duk_cbor_decode(ctx, -1, 0);
        duk_put_global_string(ctx, DUK_HIDDEN_SYMBOL("authModConf"));
    }

    SETUPUNLOCK;
}

/* just like duk_get_prop_string, except that the prop string compare is
   case insensitive */

static int duk_rp_GPS_icase(duk_context *ctx, duk_idx_t idx, const char * prop)
{
    const char *realprop=NULL, *compprop=NULL;

    duk_enum(ctx, idx, 0);
    while (duk_next(ctx, -1 , 0 ))
    {
        compprop=duk_get_string(ctx, -1);
        if ( !strcasecmp( compprop, prop) )
        {
            realprop=compprop;
            duk_pop(ctx);
            break;
        }
        duk_pop(ctx);
    }
    duk_pop(ctx);
    if(realprop)
    {
        duk_get_prop_string(ctx, idx, realprop);
        return 1;
    }
    duk_push_undefined(ctx);
    return 0;
}

/*
#define sslallowconf(opt,flag,defaulton) do {\
    if ( duk_rp_GPS_icase(ctx, ob_idx, opt) ){\
       if(!REQUIRE_BOOL(ctx, -1, "server.start: parameter \"%s\" requires a boolean (true|false)",opt))\
           ssl_config->ssl_opts |= flag;\
    } else if (!defaulton)\
        {printf("'%s'==false\n",opt);ssl_config->ssl_opts |= flag;}\
    duk_pop(ctx);\
} while(0)
*/
static void get_secure(duk_context *ctx, duk_idx_t ob_idx, evhtp_ssl_cfg_t *ssl_config )
{

    ssl_config->ssl_opts = SSL_OP_ALL;
/*
    sslallowconf("allowSSLv2"  ,SSL_OP_NO_SSLv2,0);
    sslallowconf("allowSSLv3"  ,SSL_OP_NO_SSLv3,0);
    sslallowconf("allowTLSv1"  ,SSL_OP_NO_TLSv1,0);
    sslallowconf("allowTLSv1.1",SSL_OP_NO_TLSv1_1,0);
    sslallowconf("allowTLSv1.2",SSL_OP_NO_TLSv1_2,1);
    sslallowconf("allowTLSv1.3",SSL_OP_NO_TLSv1_3,1);
    ssl_config->ssl_opts = SSL_OP_NO_SSLv2 | SSL_OP_NO_SSLv3 | SSL_OP_NO_TLSv1 | SSL_OP_NO_TLSv1_1;
*/



    if (duk_rp_GPS_icase(ctx, ob_idx, "sslkeyfile"))
    {
        ssl_config->privfile = strdup(REQUIRE_UTF8(ctx, -1, "server.start: parameter \"sslkeyfile\" requires a string (filename)"));
    }
    duk_pop(ctx);

    if (duk_rp_GPS_icase(ctx, ob_idx, "sslcertfile"))
    {
        ssl_config->pemfile = strdup(REQUIRE_UTF8(ctx, -1, "server.start: parameter \"sslcertfile\" requires a string (filename)"));
    }
    duk_pop(ctx);

    /* sslCert / sslKey: PEM content directly (String or Buffer), mirroring
       sslCertFile / sslKeyFile. Loaded from memory so the files never need to
       be opened by the server -- handy for letsencrypt keys read by JS as root
       before server.start(), and required for SSL with preThreadFunc. */
    if (duk_rp_GPS_icase(ctx, ob_idx, "sslcert"))
    {
        ssl_config->cert_buf = rp_pem_dup_arg(ctx, -1);
        if (!ssl_config->cert_buf)
            RP_THROW(ctx, "server.start: parameter \"sslCert\" requires a String or Buffer (PEM certificate)");
    }
    duk_pop(ctx);

    if (duk_rp_GPS_icase(ctx, ob_idx, "sslkey"))
    {
        ssl_config->key_buf = rp_pem_dup_arg(ctx, -1);
        if (!ssl_config->key_buf)
            RP_THROW(ctx, "server.start: parameter \"sslKey\" requires a String or Buffer (PEM private key)");
    }
    duk_pop(ctx);
}

static void connection_error_callback(evhtp_connection_t *conn, evhtp_error_flags type, void *arg)
{
    fprintf(stderr, "unhandled connection error of type: 0x%02x", type);
}

/*  This didn't work out.  And makes little difference since devtools won't show a http 404 if ws requested
    Instead - if ws not found, finish connection and handle in send404(req) above.
evhtp_res post_header_cb(evhtp_request_t * req, evhtp_headers_t * hdr, void * arg)
{
    // for websocket paths, we need to check path before connection is upgraded
    printf("cb_has_websock = %d websock=%d\n", (int)req->cb_has_websock, (int)req->websock);

    if(req->cb_has_websock)
    {
        return EVHTP_RES_NOTFOUND;
    }

    return EVHTP_RES_OK;
}
*/

evhtp_res pre_accept_callback(evhtp_connection_t *conn, void *arg)
{
    //evhtp_connection_set_hook(conn, evhtp_hook_on_headers, post_header_cb, NULL);
    evhtp_connection_set_hook(conn, evhtp_hook_on_conn_error, (void *)&connection_error_callback, NULL);
    //evhtp_connection_set_hook(conn, evhtp_hook_on_error,      (void*) &connection_error_callback,  NULL);
    //evhtp_connection_set_hook(conn, evhtp_hook_on_error,      (void*) &request_error_callback,     NULL);
    return EVHTP_RES_OK;
}

const char *access_fn=NULL, *error_fn=NULL;

/* Set when fd 1/2 were pointed at the logs; rotation must redo the dup2
 * or the descriptor keeps writing to the rotated-away file. */
static int stderr_follows_errorlog = 0;
static int stdout_follows_accesslog = 0;

void reopen_logs(int sig)
{
    errno=0;
    if(access_fn)
    {
        fclose(access_fh);
        access_fh=fopen(access_fn,"a");
        if(!access_fh)
        {
            fprintf(stderr,"could not re-open %s for writing - %s\n", access_fn, strerror(errno));
            exit(1);
        }
        stdout=access_fh;
        setvbuf(access_fh, NULL, _IOLBF, 0);
        if(stdout_follows_accesslog)
        {
            int afd = fileno(access_fh);
            if(afd >= 0) dup2(afd, STDOUT_FILENO);
        }
    }

    if(error_fn)
    {
        fclose(error_fh);
        error_fh=fopen(error_fn,"a");
        if(!error_fh)
        {
            fprintf(stderr,"could not re-open %s for writing - %s\n", error_fn, strerror(errno));
            exit(1);
        }
        stderr=error_fh;
        setvbuf(error_fh, NULL, _IOLBF, 0);
        /* and the descriptor with it */
        if(stderr_follows_errorlog)
        {
            int efd = fileno(error_fh);
            if(efd >= 0) dup2(efd, STDERR_FILENO);
        }
    }
}

/* Detach the daemon's std streams.  Runs in the grandchild right after
 * the double fork: held any longer, a slow-starting daemon is still on
 * the launcher's terminal when sudo (use_pty) tears it down, and dies.
 * Needs logging() to have run -- it opens access_fh/error_fh. */
#ifdef _WIN32
/* the name of the event a daemon signals once listening (see server.start) */
static char *daemon_ready_event = NULL;

static duk_ret_t rp_daemon_json_encode(duk_context *ctx, void *udata)
{
    (void)udata;
    duk_json_encode(ctx, -1);
    return 1;
}

static duk_ret_t rp_daemon_json_decode(duk_context *ctx, void *udata)
{
    (void)udata;
    duk_json_decode(ctx, -1);
    return 1;
}

/* Copy the launcher's option values (src, decoded JSON) into this run's
   options (dst), in place: a string, number, boolean or null replaces a
   value of those kinds (or a missing one); an object or array is merged
   into the matching object or array.  Nothing else changes -- functions
   are not in the JSON, and a RegExp or buffer comes through as {}. */
static void rp_daemon_merge_opts(duk_context *ctx, duk_idx_t dst, duk_idx_t src, int depth)
{
    if (depth > 16)
        return;
    duk_enum(ctx, src, DUK_ENUM_OWN_PROPERTIES_ONLY);
    while (duk_next(ctx, -1, 1))
    {
        /* [... enum key val] */
        duk_idx_t val = duk_get_top_index(ctx), key = val - 1;

        if (duk_is_string(ctx, val) || duk_is_number(ctx, val) || duk_is_boolean(ctx, val) || duk_is_null(ctx, val))
        {
            duk_dup(ctx, key);
            duk_get_prop(ctx, dst);
            if (duk_is_undefined(ctx, -1) || duk_is_string(ctx, -1) || duk_is_number(ctx, -1) ||
                duk_is_boolean(ctx, -1) || duk_is_null(ctx, -1))
            {
                duk_dup(ctx, key);
                duk_dup(ctx, val);
                duk_put_prop(ctx, dst);
            }
            duk_pop(ctx);
        }
        else if (duk_is_object(ctx, val))
        {
            duk_dup(ctx, key);
            duk_get_prop(ctx, dst);
            if (duk_is_object(ctx, -1) && !duk_is_function(ctx, -1) &&
                duk_is_array(ctx, -1) == duk_is_array(ctx, val))
                rp_daemon_merge_opts(ctx, duk_get_top_index(ctx), val, depth + 1);
            duk_pop(ctx);
        }
        duk_pop_2(ctx);
    }
    duk_pop(ctx); /* enum */
}
#endif

static void daemonize_stdio(void)
{
    int afd = (access_fh && access_fh != stdout) ? fileno(access_fh) : -1;
    int efd = (error_fh  && error_fh  != stderr) ? fileno(error_fh)  : -1;

    fflush(access_fh);
    fflush(error_fh);

    close(STDIN_FILENO);
    if (open("/dev/null",O_RDONLY) == -1) {
        fprintf(error_fh,"server.start: failed to reopen stdin while daemonising: %s\n", strerror(errno));
        exit(1);
    }

    /* fd 1/2 follow the logs, not just the FILE *s: writes straight to
     * the descriptor (ggml, abort, a child) would otherwise be lost. */
    if (afd >= 0 && dup2(afd, STDOUT_FILENO) != -1)
    {
        stdout_follows_accesslog = 1;
    }
    else
    {
        close(STDOUT_FILENO);
        if (open("/dev/null",O_WRONLY) == -1) {
            fprintf(error_fh,"server.start: failed to reopen stdout while daemonising: %s\n", strerror(errno));
            exit(1);
        }
    }

    if (efd >= 0 && dup2(efd, STDERR_FILENO) != -1)
    {
        stderr_follows_errorlog = 1;
    }
    else
    {
        if (efd >= 0)
            fprintf(error_fh,
                    "server.start: could not point stderr at the error log "
                    "(%s); discarding it instead\n", strerror(errno));
        close(STDERR_FILENO);
        if (open("/dev/null",O_RDWR) == -1) {
            fprintf(error_fh,"server.start: failed to reopen stderr while daemonising: %s\n", strerror(errno));
            exit(1);
        }
    }

    stdout = access_fh;
    stderr = error_fh;
    /* line buffered: FILE * and descriptor share a file now */
    setvbuf(access_fh, NULL, _IOLBF, 0);
    setvbuf(error_fh,  NULL, _IOLBF, 0);
}

static inline void logging(duk_context *ctx, duk_idx_t ob_idx)
{
    if (duk_rp_GPS_icase(ctx, ob_idx, "log") && duk_get_boolean_default(ctx,-1,0) )
    {
        rp_server_logging=1;
    }
    duk_pop(ctx);

    if(rp_server_logging)
    {
        int sig_reload=0;
        struct passwd  *pwd=NULL;

        if (duk_rp_GPS_icase(ctx, ob_idx, "user"))
        {
            if ( geteuid() == 0)
            {
                const char *user=REQUIRE_STRING(ctx, -1, "server.start: parameter \"user\" requires a string (username)");

                if(! (pwd = getpwnam(user)) )
                    RP_THROW(ctx, "server.start: error getting user '%s' in start()",user);
            }
        }
        duk_pop(ctx);

        if(duk_rp_GPS_icase(ctx, ob_idx, "accessLog") &&
            !duk_is_undefined(ctx, -1) && !duk_is_null(ctx, -1) && !(duk_is_boolean(ctx, -1) && !duk_get_boolean(ctx, -1))
        )
        {
            access_fn=REQUIRE_UTF8(ctx,-1,  "server.start: parameter \"accessLog\" requires a string (filename)");
            access_fh=fopen(access_fn,"a");
            if(access_fh==NULL)
                RP_THROW(ctx, "server.start: error opening accessLog file '%s': %s", access_fn, strerror(errno));
            sig_reload=1;
            if(pwd)
            {
                if(chown(access_fn, pwd->pw_uid, -1))
                    RP_THROW(ctx, "server.start: could not chown access log - %s", strerror(errno));
            }
        }
        else
        {
            printf("no accessLog specified, logging to stdout\n");
        }
        duk_pop(ctx);

        if(duk_rp_GPS_icase(ctx, ob_idx, "errorLog") &&
            !duk_is_undefined(ctx, -1) && !duk_is_null(ctx, -1) && !(duk_is_boolean(ctx, -1) && !duk_get_boolean(ctx, -1))
        )
        {
            error_fn=REQUIRE_UTF8(ctx,-1, "server.start: parameter \"errorLog\" requires a string (filename)");
            error_fh=fopen(error_fn,"a");
            if(error_fh==NULL)
                RP_THROW(ctx, "server.start: error opening errorLog file '%s': %s", error_fn, strerror(errno));
            sig_reload=1;
            if(pwd)
            {
                if(chown(error_fn, pwd->pw_uid, -1))
                    RP_THROW(ctx, "server.start: could not chown error log - %s", strerror(errno));
            }
        }
        else
        {
            printf("no errorLog specified, logging to stderr\n");
        }
        duk_pop(ctx);

        if(sig_reload)
        {
            struct sigaction sa = { {0} };

            sa.sa_handler = reopen_logs;
            sigemptyset(&sa.sa_mask);
            sigaction(SIGUSR1, &sa, NULL);
        }
    }
}

/* Daemon mode opens the logs in the forked child, where a throw can't
   reach the caller.  Check each configured log file can be opened for
   append first, in the calling process, so the error surfaces here. */
static void check_logs_writable(duk_context *ctx, duk_idx_t ob_idx)
{
    static const char *keys[] = {"accessLog", "errorLog"};
    int i, on;

    if (ob_idx == -1)
        return;
    on = duk_rp_GPS_icase(ctx, ob_idx, "log") && duk_get_boolean_default(ctx, -1, 0);
    duk_pop(ctx);
    if (!on)
        return;

    for (i = 0; i < 2; i++)
    {
        if (duk_rp_GPS_icase(ctx, ob_idx, keys[i]) && duk_is_string(ctx, -1))
        {
            const char *fn = duk_get_string(ctx, -1);
            FILE *fh = fopen(fn, "a");

            if (!fh)
                RP_THROW(ctx, "server.start: error opening %s file '%s': %s", keys[i], fn, strerror(errno));
            fclose(fh);
        }
        duk_pop(ctx);
    }
}

static void proc_mimes(duk_context *ctx)
{
    // are we adding or just replacing?
    int must_add=0;
    // if we are using any string from the object at idx -1, we need to stash it so it doesn't get freed
    int stashit=0;

    if (duk_is_object(ctx, -1) && !duk_is_array(ctx, -1) && !duk_is_function(ctx, -1))
    {
        duk_enum(ctx, -1, 0);
        while (duk_next(ctx, -1, 1))
        {
            const char *key, *val;
            RP_MTYPES m;
            RP_MTYPES *mres, *m_p = &m;

            key=duk_get_string(ctx, -2);

            val=REQUIRE_STRING(ctx, -1, "server.start: mime - value (mimetype) must be a string");

            if(*key == '.') key++;
            if(!strlen(key))
                RP_THROW(ctx, "server.start: mime - extension '%s' is not valid", duk_get_string(ctx, -2) );

            m.ext = key;
            /* look for proper mime type listed in mime.h */

            mres = bsearch(m_p, allmimes, n_allmimes, sizeof(RP_MTYPES), compare_mtypes);
            if (mres)
            {
                mres->mime=val;
                stashit = 1;
            }
            else
                must_add++;
            duk_pop_2(ctx);
        }

        duk_pop(ctx); /* pop enum */

    }
    else
    {
        duk_pop(ctx);
        RP_THROW(ctx, "server.start: mime - value must be an object (extension to mime-type mappings)");
    }

    /* need to add some more */
    if (must_add)
    {
        int i=0;

        allmimes=NULL;
        n_allmimes += must_add;

        REMALLOC(allmimes, n_allmimes * sizeof (RP_MTYPES) );
        for (;i< nRpMtypes; i++)
        {
            allmimes[i].ext = rp_mimetypes[i].ext;
            allmimes[i].mime= rp_mimetypes[i].mime;
        }

        duk_enum(ctx, -1, 0);
        while (duk_next(ctx, -1, 1))
        {
            const char *key, *val;
            RP_MTYPES m;
            RP_MTYPES *mres, *m_p = &m;

            key=duk_get_string(ctx, -2);

            val=duk_get_string(ctx, -1);

            if(*key == '.') key++;

            m.ext = key;
            /* look for proper mime type listed in mime.h */

            mres = bsearch(m_p, rp_mimetypes, nRpMtypes, sizeof(RP_MTYPES), compare_mtypes);
            if (!mres)
            {
                stashit=1;
                allmimes[i].ext = key;
                allmimes[i].mime= val;
                i++;
            }

            duk_pop_2(ctx);
        }

        duk_pop(ctx); /* pop enum */

        qsort(allmimes, n_allmimes, sizeof(RP_MTYPES), compare_mtypes);


    }
    
    if(stashit) {
        duk_push_global_stash(ctx);
        duk_dup(ctx, -2);
        duk_put_prop_string(ctx, -2, "Modified_mime_mappings");
        duk_pop(ctx); //stash
    }
    /*
    int i=0;
    for (i=0; i<n_allmimes; i++)
        printf("    \"%s\"\t->\t\"%s\"\n",allmimes[i].ext, allmimes[i].mime);
    */
}

/* Parse a bind address: "ip:port", "[ipv6]:port", "unix:/path" or "fd:N".
   Sets ipany (BINDADDRSZ bytes) to "ip", "ipv6:ip", "unix:/path" or "fd:N",
   and *port to the port; 0 for unix:, and for an fd: that is a unix socket. */
static void parse_bind(duk_context *ctx, const char *str, char *ipany, uint16_t *port)
{
    char buf[BINDADDRSZ], *s = buf, *p, *e;
    const char *in;
    long n;

    if (!str)
        RP_THROW(ctx, "Invalid ip/port specification\n");

    for (in = str; isspace((unsigned char)*in); in++);
    if (BIND_IS_UNIX(in))
    {
        if (in[5] != '/')
            RP_THROW(ctx, "server.start() - option bind: \"unix:\" needs an absolute path, as in \"unix:/path/to/socket\"");
        if (strlen(in) >= BINDADDRSZ)
            RP_THROW(ctx, "server.start() - option bind: socket path too long: %s", in + 5);
        strcpy(ipany, in);
        *port = 0;
        return;
    }

    /* white space is ignored anywhere */
    for (p = buf; *in && p < buf + sizeof(buf) - 1; in++)
        if (!isspace((unsigned char)*in))
            *p++ = *in;
    *p = '\0';

    if (BIND_IS_FD(s))
    {
        struct sockaddr_storage ss;
        socklen_t len = sizeof(ss);

        n = strtol(s + 3, &e, 10);
        if (!isdigit((unsigned char)s[3]) || *e || n < 3 || n > INT_MAX)
            RP_THROW(ctx, "server.start() - option bind: \"fd:\" needs the number (3 or more) of an open socket, as in \"fd:3\"");
        snprintf(ipany, BINDADDRSZ, "fd:%ld", n);
        *port = 0;
        memset(&ss, 0, sizeof(ss));
        if (getsockname((int)n, (struct sockaddr *)&ss, &len) == 0)
        {
            if (ss.ss_family == AF_INET)
                *port = ntohs(((struct sockaddr_in *)&ss)->sin_port);
            else if (ss.ss_family == AF_INET6)
                *port = ntohs(((struct sockaddr_in6 *)&ss)->sin6_port);
        }
        return;
    }

    if (*s == '[')
    {
        s++;
        e = strchr(s, ']');
        if (!e)
            RP_THROW(ctx, "server.start() - invalid ipv6 address for option bind. Brackets required.");
        *e = '\0';
        p = e + 1;
        snprintf(ipany, BINDADDRSZ, "ipv6:%.200s", s);
        if (*p != ':')
            RP_THROW(ctx, "server.start() - option bind value must be in format \"ip:port\", \"unix:/path\" or \"fd:N\"");
        p++;
    }
    else
    {
        p = strrchr(s, ':');
        if (!p || !isdigit((unsigned char)*s))
            RP_THROW(ctx, "server.start() - option bind value must be in format \"ip:port\", \"unix:/path\" or \"fd:N\"");
        *p++ = '\0';
        strcpy(ipany, s);
    }
    if (!isdigit((unsigned char)*p))
        RP_THROW(ctx, "server.start() - option bind value must be in format \"ip:port\", \"unix:/path\" or \"fd:N\"");
    *port = (uint16_t)strtol(p, NULL, 10);
    if (!strlen(ipany))
        RP_THROW(ctx, "Error parsing ip address from %s", str);
}
#define getipport(sfn) parse_bind(ctx, (sfn), ipany, &port)

#define DIRLISTFUNC \
"    function (req) {\n"\
"        var html=\"<!DOCTYPE html>\\n\"+\n"\
"        '<html><head><meta charset=\"UTF-8\"><title>Index of ' + \n"\
"            req.path.path+ \n"\
"            \"</title><style>td{padding-right:22px;}</style></head><body><h1>\"+\n"\
"            req.path.path+\n"\
"            '</h1><hr><table>';\n"\
"\n"\
"        function hsize(size) {\n"\
"            var ret=rampart.utils.sprintf(\"%d\",size);\n"\
"            if(size >= 1073741824)\n"\
"                ret=rampart.utils.sprintf(\"%.1fG\", size/1073741824);\n"\
"            else if (size >= 1048576)\n"\
"                ret=rampart.utils.sprintf(\"%.1fM\", size/1048576);\n"\
"            else if (size >=1024)\n"\
"                ret=rampart.utils.sprintf(\"%.1fk\", size/1024); \n"\
"            return ret;\n"\
"        }\n"\
"\n"\
"        if(req.path.path != '/')\n"\
"            html+= '<tr><td><a href=\"../\">Parent Directory</a></td><td></td><td>-</td></tr>';\n"\
"        rampart.utils.readdir(req.fsPath).sort().forEach(function(d){\n"\
"            var st=rampart.utils.stat(req.fsPath+'/'+d);\n"\
"            if (st.isDirectory)\n"\
"                d+='/';\n"\
"            html=rampart.utils.sprintf('%s<tr><td><a href=\"%s\">%s</a></td><td>%s</td><td>%s</td></tr>',\n"\
"                html, d, d, st.mtime.toLocaleString() ,hsize(st.size));\n"\
"        });\n"\
"        \n"\
"        html+=\"</table></body></html>\";\n"\
"        return {html:html};\n"\
"    }\n"



DHS *main_dhs;
evhtp_t *main_htp;

static pid_t server_pid;

/* TODO: figure out how to clean up after a fork */
static void evexit(void *arg)
{
    free(main_dhs);

    if(getpid() != server_pid)
        return;

    evhtp_t *htp = arg;
    evhtp_free(htp);
    event_base_free(mainthr->base);
}

/* httpRedirect: 301 redirect callback used by an auxiliary plain-HTTP
   listener to bounce every request to the equivalent https URL.
   The arg pointer carries the target https port (cast via uintptr_t).
   Port 443 is omitted from the URL; anything else is appended as :port. */
static void http_redirect_cb(evhtp_request_t *req, void *arg)
{
    uint16_t target_port = (uint16_t)(uintptr_t)arg;
    const char *host_hdr = evhtp_kv_find(req->headers_in, "Host");
    char host_buf[256];

    /* Strip :port suffix from Host. IPv6 literals in Host come bracketed
       as "[::1]:port", which we need to preserve up to the closing ']'. */
    if (host_hdr && *host_hdr) {
        size_t i = 0;
        const char *p = host_hdr;
        if (*p == '[') {
            while (*p && *p != ']' && i + 1 < sizeof(host_buf)) host_buf[i++] = *p++;
            if (*p == ']' && i + 1 < sizeof(host_buf)) host_buf[i++] = *p++;
        } else {
            while (*p && *p != ':' && i + 1 < sizeof(host_buf)) host_buf[i++] = *p++;
        }
        host_buf[i] = '\0';
    } else {
        host_buf[0] = '\0';
    }

    const char *path = (req->uri && req->uri->path && req->uri->path->full)
                        ? req->uri->path->full : "/";
    const char *qs = (req->uri && req->uri->query_raw && *req->uri->query_raw)
                      ? (const char *)req->uri->query_raw : NULL;

    char location[2048];
    if (target_port == 443) {
        snprintf(location, sizeof(location), "https://%s%s%s%s",
                 host_buf, path, qs ? "?" : "", qs ? qs : "");
    } else {
        snprintf(location, sizeof(location), "https://%s:%u%s%s%s",
                 host_buf, (unsigned)target_port, path,
                 qs ? "?" : "", qs ? qs : "");
    }

    evhtp_headers_add_header(req->headers_out,
        evhtp_header_new("Location", location, 0, 1));
    evhtp_headers_add_header(req->headers_out,
        evhtp_header_new("Content-Type", "text/html; charset=utf-8", 0, 0));
    evbuffer_add_printf(req->buffer_out,
        "<html><body><h1>301 Moved Permanently</h1>"
        "<p>Document moved <a href=\"%s\">here</a></p></body></html>",
        location);
    evhtp_send_reply(req, 301);
}

/* Phase 3b: per-listen-block SSL init. Builds an evhtp_ssl_cfg_t from
   block-level sslKeyFile/sslCertFile (with top-level fallback),
   validates the files load, calls evhtp_ssl_init on the block's htp,
   and applies top-level sslMinVersion (default TLS 1.2). Throws on
   any error. The ssl_config is allocated here and is owned by evhtp
   for process lifetime (same as the legacy single-htp path). */
/* get option `name` from the block, falling back to the top-level options.
   Returns 1 with the value left on the stack, or 0 with nothing on the stack. */
static int listen_get_opt_(duk_context *ctx, duk_idx_t block_idx, duk_idx_t ob_idx, const char *name)
{
    if (duk_rp_GPS_icase(ctx, block_idx, name))
        return 1;
    duk_pop(ctx);
    if (duk_rp_GPS_icase(ctx, ob_idx, name))
        return 1;
    duk_pop(ctx);
    return 0;
}

/* rampart: BUILD a listen block's SSL config with the cert/key in memory,
   while still privileged (before the drop). cert/key may come from sslCert /
   sslKey (String|Buffer, preferred) or sslCertFile / sslKeyFile (read here as
   root); each looked up per-block then top-level. evhtp_ssl_init (in the apply
   phase) then loads from memory, so the files are never opened post-drop -- the
   same in-memory path used by the legacy bind: mode. */
static evhtp_ssl_cfg_t *listen_block_build_ssl_cfg_(duk_context *ctx, duk_idx_t ob_idx,
                                                    duk_idx_t block_idx, int block_num)
{
    evhtp_ssl_cfg_t *cfg = calloc(1, sizeof(evhtp_ssl_cfg_t));
    if (!cfg)
        RP_THROW(ctx, "server.start: listen[%d]: calloc ssl_cfg failed", block_num);
    cfg->ssl_opts = SSL_OP_ALL;

    /* cert: sslCert (String|Buffer) preferred over sslCertFile */
    if (listen_get_opt_(ctx, block_idx, ob_idx, "sslCert")) {
        cfg->cert_buf = rp_pem_dup_arg(ctx, -1);
        duk_pop(ctx);
        if (!cfg->cert_buf)
            RP_THROW(ctx, "server.start: listen[%d]: sslCert must be a String or Buffer (PEM certificate)", block_num);
    } else if (listen_get_opt_(ctx, block_idx, ob_idx, "sslCertFile")) {
        cfg->pemfile = strdup(duk_get_string(ctx, -1));
        duk_pop(ctx);
    }

    /* key: sslKey (String|Buffer) preferred over sslKeyFile */
    if (listen_get_opt_(ctx, block_idx, ob_idx, "sslKey")) {
        cfg->key_buf = rp_pem_dup_arg(ctx, -1);
        duk_pop(ctx);
        if (!cfg->key_buf)
            RP_THROW(ctx, "server.start: listen[%d]: sslKey must be a String or Buffer (PEM private key)", block_num);
    } else if (listen_get_opt_(ctx, block_idx, ob_idx, "sslKeyFile")) {
        cfg->privfile = strdup(duk_get_string(ctx, -1));
        duk_pop(ctx);
    }

    /* read file forms into memory now, while still privileged */
    if (!cfg->cert_buf && cfg->pemfile) {
        cfg->cert_buf = rp_read_file_pem(cfg->pemfile);
        if (!cfg->cert_buf)
            RP_THROW(ctx, "server.start: listen[%d]: cannot read SSL cert '%s': %s", block_num, cfg->pemfile, strerror(errno));
    }
    if (!cfg->key_buf && cfg->privfile) {
        cfg->key_buf = rp_read_file_pem(cfg->privfile);
        if (!cfg->key_buf)
            RP_THROW(ctx, "server.start: listen[%d]: cannot read SSL key '%s': %s", block_num, cfg->privfile, strerror(errno));
    }

    if (!cfg->cert_buf || !cfg->key_buf)
        RP_THROW(ctx, "server.start: listen[%d].secure:true requires a cert and key "
                 "(sslCert/sslKey or sslCertFile/sslKeyFile, per-block or top-level)", block_num);

    return cfg;
}

/* rampart: APPLY a pre-built SSL config to its htp (post-drop). evhtp_ssl_init
   loads the in-memory cert/key -- no files are opened. */
static void listen_block_apply_ssl_(duk_context *ctx, evhtp_t *htp, evhtp_ssl_cfg_t *cfg,
                                    duk_idx_t ob_idx, int block_num)
{
    fprintf(access_fh, "Initializing ssl/tls for listen[%d]\n", block_num);

    if (evhtp_ssl_init(htp, cfg) == -1)
        RP_THROW(ctx, "server.start: listen[%d]: evhtp_ssl_init failed", block_num);
    {
        unsigned long err = ERR_get_error();
        if (err) {
            char tbuf[256]; ERR_error_string(err, tbuf);
            RP_THROW(ctx, "server.start: listen[%d]: Ssl init err: %s", block_num, tbuf);
        }
    }

    /* sslMinVersion is process-global in v1 (top-level only). */
    if (duk_rp_GPS_icase(ctx, ob_idx, "sslMinVersion")) {
        const char *v = duk_get_string(ctx, -1);
        if (v) {
            if      (!strcmp("tls1.2", v)) SSL_CTX_set_min_proto_version(htp->ssl_ctx, TLS1_2_VERSION);
            else if (!strcmp("tls1.1", v)) SSL_CTX_set_min_proto_version(htp->ssl_ctx, TLS1_1_VERSION);
            else if (!strcmp("tls1.0", v) || !strcmp("tls1", v))
                                            SSL_CTX_set_min_proto_version(htp->ssl_ctx, TLS1_VERSION);
            else if (!strcmp("ssl3",  v))  SSL_CTX_set_min_proto_version(htp->ssl_ctx, SSL3_VERSION);
            else RP_THROW(ctx, "server.start: sslMinVersion must be ssl3, tls1, tls1.1, or tls1.2");
        }
    } else {
        SSL_CTX_set_min_proto_version(htp->ssl_ctx, TLS1_2_VERSION);
    }
    duk_pop(ctx);
}

/* Resolve effective per-block maxBodySize (returns -1 if unset both
   places, caller uses its own default). */
static int64_t listen_block_effective_max_body_size_(duk_context *ctx,
                                                      duk_idx_t ob_idx,
                                                      duk_idx_t block_idx)
{
    int64_t v = -1;
    if (duk_rp_GPS_icase(ctx, block_idx, "maxBodySize")) {
        v = (int64_t)duk_get_number(ctx, -1);
        duk_pop(ctx);
        return v;
    }
    duk_pop(ctx);
    if (duk_rp_GPS_icase(ctx, ob_idx, "maxBodySize"))
        v = (int64_t)duk_get_number(ctx, -1);
    duk_pop(ctx);
    return v;
}

/* Resolve effective per-block scriptTimeout in MILLISECONDS (matching
   the units stored on `dhs->timeout`). Returns -1 if unset both
   places — caller falls back to the existing dhs->timeout default. */
static int listen_block_effective_script_timeout_ms_(duk_context *ctx,
                                                      duk_idx_t ob_idx,
                                                      duk_idx_t block_idx)
{
    double sec = -1.0;
    if (duk_rp_GPS_icase(ctx, block_idx, "scriptTimeout")) {
        sec = duk_get_number(ctx, -1);
        duk_pop(ctx);
    } else {
        duk_pop(ctx);
        if (duk_rp_GPS_icase(ctx, ob_idx, "scriptTimeout"))
            sec = duk_get_number(ctx, -1);
        duk_pop(ctx);
    }
    if (sec <= 0.0)
        return -1;
    return (int)(sec * 1000.0);
}

/* Resolve effective per-block connectTimeout (in seconds, fractional).
   Returns -1.0 if unset both places — caller uses its own default. */
static double listen_block_effective_connect_timeout_(duk_context *ctx,
                                                       duk_idx_t ob_idx,
                                                       duk_idx_t block_idx)
{
    double v = -1.0;
    if (duk_rp_GPS_icase(ctx, block_idx, "connectTimeout")) {
        v = duk_get_number(ctx, -1);
        duk_pop(ctx);
        return v;
    }
    duk_pop(ctx);
    if (duk_rp_GPS_icase(ctx, ob_idx, "connectTimeout"))
        v = duk_get_number(ctx, -1);
    duk_pop(ctx);
    return v;
}

/* Resolve effective `secure` for a listen block: block-local secure
   wins; falling back to top-level secure if unspecified. */
static int listen_block_effective_secure_(duk_context *ctx,
                                          duk_idx_t ob_idx,
                                          duk_idx_t block_idx)
{
    int result = 0;
    if (duk_rp_GPS_icase(ctx, block_idx, "secure")) {
        result = duk_get_boolean(ctx, -1) ? 1 : 0;
        duk_pop(ctx);
        return result;
    }
    duk_pop(ctx);
    if (duk_rp_GPS_icase(ctx, ob_idx, "secure"))
        result = duk_get_boolean(ctx, -1) ? 1 : 0;
    duk_pop(ctx);
    return result;
}

/* Bind one listen block (by stash index) onto a given htp.
   Reads listen[block_idx].bind which is a string or array of strings;
   for each "ip:port" entry calls bind_sock_port. The block's stack
   entry is left on the stack on entry and exit unchanged. */
static void listen_bind_block_to_htp_(duk_context *ctx, evhtp_t *htp,
                                      duk_idx_t listen_idx, int block_idx)
{
    /* Push the block. */
    duk_get_prop_index(ctx, listen_idx, (duk_uarridx_t)block_idx);

    /* Bind entries. */
    duk_get_prop_string(ctx, -1, "bind");
    if (duk_is_string(ctx, -1)) {
        char ipany[BINDADDRSZ] = {0};
        uint16_t port = 0;
        char *ip_addr = NULL;
        getipport(duk_get_string(ctx, -1));
        if (!(ip_addr = bind_sock_port(htp, ipany, port, SOCKBACKLOG))) {
            RP_THROW(ctx, "server.start: listen[%d]: could not bind to %s",
                     block_idx, BINDDESC(ipany, port));
        }
        free(ip_addr);
    } else {
        /* array */
        duk_size_t n = duk_get_length(ctx, -1);
        for (duk_uarridx_t i = 0; i < (duk_uarridx_t)n; i++) {
            duk_get_prop_index(ctx, -1, i);
            char ipany[BINDADDRSZ] = {0};
            uint16_t port = 0;
            char *ip_addr = NULL;
            getipport(duk_get_string(ctx, -1));
            if (!(ip_addr = bind_sock_port(htp, ipany, port, SOCKBACKLOG))) {
                RP_THROW(ctx, "server.start: listen[%d].bind[%u]: could not bind to %s",
                         block_idx, (unsigned)i, BINDDESC(ipany, port));
            }
            free(ip_addr);
            duk_pop(ctx);
        }
    }
    duk_pop(ctx); /* pop bind */
    duk_pop(ctx); /* pop block */
}

/* rampart: pre-bind a listen block's sockets (socket()+bind() up front, while
   privileged); the matching evhtp_accept_socket() happens later in
   listen_bind_block_to_htp_ via bind_sock_port(). Mirrors that function's
   traversal exactly so the FIFO consume lines up. */
static void listen_prebind_block_(duk_context *ctx, duk_idx_t listen_idx, int block_idx)
{
    duk_get_prop_index(ctx, listen_idx, (duk_uarridx_t)block_idx);
    duk_get_prop_string(ctx, -1, "bind");
    if (duk_is_string(ctx, -1)) {
        char ipany[BINDADDRSZ] = {0};
        uint16_t port = 0;
        evutil_socket_t fd;
        getipport(duk_get_string(ctx, -1));
        if ((fd = prebind(ipany, port)) == -1)
            RP_THROW(ctx, "server.start: listen[%d]: could not bind to %s: %s", block_idx, BINDDESC(ipany, port), strerror(errno));
        prebind_push(ipany, port, fd);
    } else {
        duk_size_t n = duk_get_length(ctx, -1);
        for (duk_uarridx_t i = 0; i < (duk_uarridx_t)n; i++) {
            duk_get_prop_index(ctx, -1, i);
            char ipany[BINDADDRSZ] = {0};
            uint16_t port = 0;
            evutil_socket_t fd;
            getipport(duk_get_string(ctx, -1));
            if ((fd = prebind(ipany, port)) == -1)
                RP_THROW(ctx, "server.start: listen[%d].bind[%u]: could not bind to %s: %s", block_idx, (unsigned)i, BINDDESC(ipany, port), strerror(errno));
            prebind_push(ipany, port, fd);
            duk_pop(ctx);
        }
    }
    duk_pop(ctx); /* pop bind */
    duk_pop(ctx); /* pop block */
}

/* ====================================================================
 * listen:[] block parsing.
 *
 * `listen:` is an array of listen-block objects. Presence of `listen:`
 * activates the new multi-htp construction path. `listen:` and `bind:`
 * are mutually exclusive at the top level.
 *
 * Phase 3 scope (this commit): HTTP-only multi-listener. The block
 * allowlist is intentionally narrow:
 *   bind        — required, "ip:port" string or array thereof
 *   secure      — boolean; must be false in Phase 3 (true is Phase 3b)
 *
 * Per-block features deferred to later phases (rejected by validator
 * with a clear "Phase X" message so users know it's known-missing):
 *   map               — Phase 4
 *   sslKeyFile/sslCertFile, secure:true   — Phase 3b
 *   connectTimeout/scriptTimeout/maxBodySize — later
 *
 * Top-level rejections when listen: is present:
 *   bind   — mutually exclusive with listen:
 *   map    — Phase 4 (per-block only)
 *   secure:true — Phase 3b (no SSL in listen mode yet)
 *
 * Process-global keys (must be top-level only; not allowed in a block):
 *   threads/useThreads, daemon, user, allowUserSwitching,
 *   appendProcTitle, postForkFunc, mimeMap, developerMode,
 *   accessLog, errorLog, log, logIpFromHeader, maxRead, maxWrite
 * ==================================================================== */

static const char * const listen_block_allowed_[] = {
    "bind", "map", "secure",
    "sslKeyFile", "sslCertFile",
    "sslCert", "sslKey",   /* in-memory PEM (String|Buffer), per-block */
    "connectTimeout", "scriptTimeout", "maxBodySize",
    NULL
};

/* Keys present in the validator allowlist of future phases but
   explicitly rejected with a "coming soon" message.
   (Empty for now — all v1 per-block keys are wired.) */
static const struct { const char *name; const char *phase; } listen_block_deferred_[] = {
    {NULL, NULL}
};

static int listen_block_key_allowed_(const char *k)
{
    for (int i = 0; listen_block_allowed_[i]; i++) {
        if (!strcasecmp(k, listen_block_allowed_[i]))
            return 1;
    }
    return 0;
}

/* Validate one listen block. Block object is on top of stack.
   Idx is the block's array index, for error messages. */
static void validate_listen_block_(duk_context *ctx, duk_uarridx_t idx)
{
    duk_idx_t block_idx = duk_get_top_index(ctx);

    /* Required: bind (string or array of strings) */
    if (!duk_get_prop_string(ctx, block_idx, "bind")) {
        duk_pop(ctx);
        RP_THROW(ctx, "server.start: listen[%u] requires 'bind'", (unsigned)idx);
    }
    /* Required: map (object); validated for shape below at the map check. */
    {
        int has_map = duk_get_prop_string(ctx, block_idx, "map");
        if (!has_map) {
            duk_pop(ctx); /* undefined */
            duk_pop(ctx); /* bind value still on top from line above */
            RP_THROW(ctx, "server.start: listen[%u] requires 'map'", (unsigned)idx);
        }
        if (!duk_is_object(ctx, -1) || duk_is_array(ctx, -1) || duk_is_function(ctx, -1)) {
            RP_THROW(ctx, "server.start: listen[%u].map must be an object", (unsigned)idx);
        }
        duk_pop(ctx); /* pop map */
    }
    if (duk_is_string(ctx, -1)) {
        /* ok */
    } else if (duk_is_array(ctx, -1)) {
        duk_size_t n = duk_get_length(ctx, -1);
        if (n == 0)
            RP_THROW(ctx, "server.start: listen[%u].bind array must contain at least one entry", (unsigned)idx);
        for (duk_uarridx_t i = 0; i < (duk_uarridx_t)n; i++) {
            duk_get_prop_index(ctx, -1, i);
            if (!duk_is_string(ctx, -1))
                RP_THROW(ctx, "server.start: listen[%u].bind[%u] must be a string \"ip:port\"", (unsigned)idx, (unsigned)i);
            duk_pop(ctx);
        }
    } else {
        RP_THROW(ctx, "server.start: listen[%u].bind must be a string or array of strings", (unsigned)idx);
    }
    duk_pop(ctx);

    /* secure: boolean if present. Phase 3b accepts true. */
    if (duk_rp_GPS_icase(ctx, block_idx, "secure")) {
        if (!duk_is_boolean(ctx, -1))
            RP_THROW(ctx, "server.start: listen[%u].secure must be boolean", (unsigned)idx);
    }
    duk_pop(ctx);

    /* sslKeyFile / sslCertFile: strings if present. Actual file
       validation + load happens at evhtp_ssl_init time in the
       construction loop, with top-level fallback resolution. */
    if (duk_rp_GPS_icase(ctx, block_idx, "sslKeyFile")) {
        if (!duk_is_string(ctx, -1))
            RP_THROW(ctx, "server.start: listen[%u].sslKeyFile must be a string", (unsigned)idx);
    }
    duk_pop(ctx);
    if (duk_rp_GPS_icase(ctx, block_idx, "sslCertFile")) {
        if (!duk_is_string(ctx, -1))
            RP_THROW(ctx, "server.start: listen[%u].sslCertFile must be a string", (unsigned)idx);
    }
    duk_pop(ctx);

    /* connectTimeout: number (seconds, fractional ok). */
    if (duk_rp_GPS_icase(ctx, block_idx, "connectTimeout")) {
        if (!duk_is_number(ctx, -1))
            RP_THROW(ctx, "server.start: listen[%u].connectTimeout must be a number (seconds)", (unsigned)idx);
        if (duk_get_number(ctx, -1) < 0)
            RP_THROW(ctx, "server.start: listen[%u].connectTimeout must be >= 0", (unsigned)idx);
    }
    duk_pop(ctx);

    /* scriptTimeout: number (seconds, fractional ok). */
    if (duk_rp_GPS_icase(ctx, block_idx, "scriptTimeout")) {
        if (!duk_is_number(ctx, -1))
            RP_THROW(ctx, "server.start: listen[%u].scriptTimeout must be a number (seconds)", (unsigned)idx);
        if (duk_get_number(ctx, -1) <= 0)
            RP_THROW(ctx, "server.start: listen[%u].scriptTimeout must be > 0", (unsigned)idx);
    }
    duk_pop(ctx);

    /* maxBodySize: number of bytes. */
    if (duk_rp_GPS_icase(ctx, block_idx, "maxBodySize")) {
        if (!duk_is_number(ctx, -1))
            RP_THROW(ctx, "server.start: listen[%u].maxBodySize must be a number (bytes)", (unsigned)idx);
        if (duk_get_number(ctx, -1) < 0)
            RP_THROW(ctx, "server.start: listen[%u].maxBodySize must be >= 0", (unsigned)idx);
    }
    duk_pop(ctx);

    /* Reject keys that are reserved for later phases with a clear message. */
    for (int j = 0; listen_block_deferred_[j].name; j++) {
        if (duk_rp_GPS_icase(ctx, block_idx, listen_block_deferred_[j].name)) {
            RP_THROW(ctx, "server.start: listen[%u].%s is not yet implemented (%s — keep it at the top level for now)",
                (unsigned)idx, listen_block_deferred_[j].name, listen_block_deferred_[j].phase);
        }
        duk_pop(ctx);
    }

    /* Reject any key not in the Phase 3 per-listener allowlist. */
    duk_enum(ctx, block_idx, 0);
    while (duk_next(ctx, -1, 0)) {
        const char *k = duk_get_string(ctx, -1);
        if (!listen_block_key_allowed_(k)) {
            /* deferred keys would have been caught above with a better msg;
               this branch only fires for truly-unrecognised/global-only keys. */
            RP_THROW(ctx, "server.start: listen[%u]: option '%s' is not allowed inside a listen block (either process-global or not yet supported per-listener — keep it at the top level)", (unsigned)idx, k);
        }
        duk_pop(ctx);
    }
    duk_pop(ctx);
}

/* Validate the listen: array. Called only when listen: is present on
   the top-level options object. Throws on any malformed input. */
static void validate_listen_array_(duk_context *ctx, duk_idx_t ob_idx)
{
    /* Caller leaves the listen array on top of stack. */
    if (!duk_is_array(ctx, -1))
        RP_THROW(ctx, "server.start: 'listen' must be an array of objects");

    duk_size_t n = duk_get_length(ctx, -1);
    if (n == 0)
        RP_THROW(ctx, "server.start: 'listen' must contain at least one block");

    /* Top-level bind: is mutually exclusive with listen: */
    if (duk_rp_GPS_icase(ctx, ob_idx, "bind")) {
        duk_pop(ctx);
        RP_THROW(ctx, "server.start: 'bind' and 'listen' are mutually exclusive — use one or the other");
    }
    duk_pop(ctx);

    /* Top-level map: rejected when listen: is present — each block defines its own map. */
    if (duk_rp_GPS_icase(ctx, ob_idx, "map")) {
        duk_pop(ctx);
        RP_THROW(ctx, "server.start: top-level 'map' is not allowed with 'listen:' — put map inside each listen block");
    }
    duk_pop(ctx);

    /* Phase 3b: top-level secure / sslKeyFile / sslCertFile are
       allowed as inheritable defaults when listen: is present.
       Each listen block may override them. */

    duk_idx_t listen_idx = duk_get_top_index(ctx);
    for (duk_uarridx_t i = 0; i < (duk_uarridx_t)n; i++) {
        duk_get_prop_index(ctx, listen_idx, i);
        if (!duk_is_object(ctx, -1) || duk_is_array(ctx, -1) || duk_is_function(ctx, -1))
            RP_THROW(ctx, "server.start: listen[%u] must be an object", (unsigned)i);
        validate_listen_block_(ctx, i);
        duk_pop(ctx);
    }
}

/* The godzilla function.  Big, Scary and you just don't know what it's gonna
   step on next.
   TODO: turn this function from hell into something readable */

duk_ret_t duk_server_start(duk_context *ctx)
{
    DHS *dhs = new_dhs(ctx, -1);
    duk_idx_t ob_idx = -1;
    char *ipv6 = "ipv6:::1";
    char *ipv4 = "127.0.0.1";
    char ipany[BINDADDRSZ]={0};
    char *ip_addr = NULL;
    uint16_t port = 8088;
    int nthr=0, mapsort=1;
    evhtp_t *htp = NULL;
    evhtp_t *rhtp = NULL;  /* httpRedirect listener, NULL = disabled. Hoisted
                              so post-pool fixup can attach it to the worker pool. */
    evhtp_ssl_cfg_t *ssl_config = NULL;
    int i=0, confThreads = -1, daemon=0, settitle=0;
    struct stat f_stat;
    duk_uarridx_t fpos =0;
    pid_t dpid=0;
    ctimeout.tv_sec = RP_TIME_T_FOREVER;
    ctimeout.tv_usec = 0;
    uint64_t max_body_size = 52428800;
    const char *cache_control="max-age=84600, public";
    /* httpRedirect: optional plain-HTTP listener that 301's everything to https. */
    uint16_t http_redirect_port = 0;       /* 0 = disabled */
    char *http_redirect_bind_ip = NULL;    /* NULL = bind on 0.0.0.0 + [::] */
    uint16_t http_redirect_target = 0;     /* set later from the secure listener's port */
    /* httpRedirect passthrough: URL prefixes that serve from disk on
       the http listener instead of being 301'd. Typical use: ACME
       /.well-known/acme-challenge/ for letsencrypt renewals. */
    char **http_redirect_pt_paths = NULL;
    char **http_redirect_pt_dirs = NULL;
    int http_redirect_n_pt = 0;
    size_t maxread=65536, maxwrite=65536;

    main_dhs=dhs;
    server_pid = getpid();

    SETUPLOCK_INIT;

    if(rampart_server_started)
        RP_THROW(ctx, "server.start - error- only one server per process may be running - use daemon:true to launch multiples");

    /*  an array at stack index 0 to hold all the callback function
        This gets it off of an otherwise growing and shrink stack and makes
        managment of their locations less error prone in the thread stacks.
    */
    duk_push_array(ctx);
    duk_insert(ctx,0);
    if (
        (duk_is_object(ctx, 1) && !duk_is_array(ctx, 1) && !duk_is_function(ctx, 1))
       )
            ob_idx = 1;
    else
        RP_THROW(ctx, "server.start - error - argument must be an object (options)");

    /* listen:[] detection. If present, validate the array shape, then
       stash it on the duktape global STASH (not the global object). The
       global stash isn't reached by function-copy traversal (copy_obj_recurse),
       so the user's function values inside listen[i].map don't get
       double-tagged with objRefId via the global-object enumeration path.
       Legacy bind:/port: path runs only when listen: is absent —
       no behavior change in that mode. */
    int listen_block_count = 0;
    if (duk_rp_GPS_icase(ctx, ob_idx, "listen")) {
        validate_listen_array_(ctx, ob_idx);
        listen_block_count = (int)duk_get_length(ctx, -1);
        /* Stash on the global STASH (not the global object). */
        duk_push_global_stash(ctx);
        duk_dup(ctx, -2);
        duk_put_prop_string(ctx, -2, "rampart_server_listen");
        duk_pop(ctx); /* global stash */
    }
    duk_pop(ctx);

    /* get ip address for logging from a header (if set by proxy like nginx) */
    if (duk_rp_GPS_icase(ctx, ob_idx, "logIpFromHeader"))
    {
        ip_in_header = REQUIRE_STRING(ctx, -1, "server.start: parameter logIpFromHeader must be a string");
    }
    duk_pop(ctx);

    /* get max read and write */

    if (duk_rp_GPS_icase(ctx, ob_idx, "maxRead"))
    {
        double max=REQUIRE_NUMBER(ctx, -1, "server.start: parameter maxRead must be a positive integer");
        if(max<0)
            RP_THROW(ctx, "server.start: parameter maxRead must be a positive integer");
        if(max) //zero is default
            maxread=(size_t)max;
    }
    duk_pop(ctx);

    if (duk_rp_GPS_icase(ctx, ob_idx, "maxWrite"))
    {
        double max=REQUIRE_NUMBER(ctx, -1, "server.start: parameter maxWrite must be a positive integer");
        if(max<0)
            RP_THROW(ctx, "server.start: parameter maxWrite must be a positive integer");
        if(max) //zero is default
        maxwrite=(size_t)max;
    }
    duk_pop(ctx);

    /* check if we are forking before doing any setup*/
    /* daemon */
    if (duk_rp_GPS_icase(ctx, ob_idx, "daemon"))
    {
        daemon = REQUIRE_BOOL(ctx, -1, "server.start: parameter \"daemon\" requires a boolean (true|false)");
    }
    duk_pop(ctx);

    if(daemon)
    {
        if (duk_rp_GPS_icase(ctx, ob_idx, "appendProcTitle"))
        {
            settitle = REQUIRE_BOOL(ctx, -1, "server.start: parameter \"appendProcTitle\" requires a boolean (true|false)");
        }
        duk_pop(ctx);
    }

    if (duk_rp_GPS_icase(ctx, ob_idx, "mimeMap"))
    {
        proc_mimes(ctx);
    }
    duk_pop(ctx);

#ifdef _WIN32
    /* Windows cannot fork: the daemon is a new, detached rampart running the
       same script with the same arguments.  It finds RAMPART_DAEMON_READY
       set, so on reaching this point it carries on as the server (as the
       grandchild does below), and once listening it signals the named event
       in that variable.  The launcher waits for that -- or for the daemon to
       exit -- and returns its pid, as the parent does below.  The script
       runs again in the daemon up to server.start(), so what it does before
       that point happens twice.

       A script may start several daemons.  The variable is
       "<event name>;<n>;<pid>,<pid>,..." -- the daemon is the one started by
       the script's n-th daemon server.start() (from 1), and the pids are
       those of the daemons the launcher started before it.  In the daemon,
       those earlier calls return their pid again and start nothing. */
    if (daemon)
    {
        /* in the launcher: pids of the daemons started so far; in a daemon:
           the pids its launcher passed it, and which call is the daemon */
        static int ndaemons = 0, daemon_ordinal = 0, npids = 0;
        static pid_t *daemon_pids = NULL;
        static int env_read = 0;
        static char *launcher_opts = NULL;
        const char *ready = getenv("RAMPART_DAEMON_READY");

        if (!env_read)
        {
            env_read = 1;
            if (ready && *ready)
            {
                const char *o = getenv("RAMPART_DAEMON_OPTS");
                if (o && *o)
                    launcher_opts = strdup(o);
                unsetenv("RAMPART_DAEMON_OPTS");
                const char *p = strchr(ready, ';');
                daemon_ready_event = strdup(ready);
                if (p)
                {
                    daemon_ready_event[p - ready] = '\0';
                    daemon_ordinal = atoi(p + 1);
                    p = strchr(p + 1, ';');
                    while (p && *(++p))
                    {
                        if (!(daemon_pids = realloc(daemon_pids, (npids + 1) * sizeof(pid_t))))
                            RP_THROW(ctx, "server.start: out of memory");
                        daemon_pids[npids++] = (pid_t)atoi(p);
                        p = strchr(p, ',');
                    }
                }
                else
                    daemon_ordinal = 1;
                unsetenv("RAMPART_DAEMON_READY");      /* not for anything it runs */
            }
        }
        ndaemons++;

        if (daemon_ordinal && ndaemons == daemon_ordinal && launcher_opts && ob_idx != -1)
        {
            /* this is the daemon: take the launcher's option values (a port
               computed from the pid, a path from the time, ...); functions,
               which JSON leaves out, come from this run of the script */
            duk_push_string(ctx, launcher_opts);
            if (duk_safe_call(ctx, rp_daemon_json_decode, NULL, 1, 1) == DUK_EXEC_SUCCESS)
                rp_daemon_merge_opts(ctx, ob_idx, duk_normalize_index(ctx, -1), 0);
            duk_pop(ctx);
            free(launcher_opts);
            launcher_opts = NULL;
        }

        check_logs_writable(ctx, ob_idx);
        if (daemon_ordinal && ndaemons < daemon_ordinal)
        {
            /* in a daemon: an earlier daemon's server.start() -- that one is
               already running, and this process is a later one */
            duk_push_int(ctx, ndaemons <= npids ? (int)daemon_pids[ndaemons - 1] : 0);
            return 1;
        }
        if (!daemon_ordinal || ndaemons > daemon_ordinal)
        {
            static LONG daemon_count = 0;
            char evname[64], *envval, *e;
            HANDLE ev, ph, hs[2];
            DWORD r;
            pid_t pid;
            int i;
            rpc_spawn_opts so = RPC_SPAWN_OPTS_INIT;

            if (daemon_ordinal)
                RP_THROW(ctx, "server.start: a daemon server cannot start another daemon server on Windows");

            snprintf(evname, sizeof(evname), "Local\\rampart-daemon-%lu-%ld",
                     (unsigned long)GetCurrentProcessId(), (long)InterlockedIncrement(&daemon_count));
            ev = CreateEventA(NULL, TRUE, FALSE, evname);
            if (!ev)
                RP_THROW(ctx, "server.start: could not create the daemon start event");
            if (!(envval = malloc(sizeof(evname) + 16 + 12 * (size_t)npids)))
                RP_THROW(ctx, "server.start: out of memory");
            e = envval + sprintf(envval, "%s;%d;", evname, ndaemons);
            for (i = 0; i < npids; i++)
                e += sprintf(e, "%s%d", i ? "," : "", (int)daemon_pids[i]);
            setenv("RAMPART_DAEMON_READY", envval, 1);
            free(envval);
            /* this call's option values, for the daemon (see above); an
               environment variable holds at most 32767 characters */
            if (ob_idx != -1)
            {
                duk_dup(ctx, ob_idx);
                if (duk_safe_call(ctx, rp_daemon_json_encode, NULL, 1, 1) == DUK_EXEC_SUCCESS &&
                    duk_is_string(ctx, -1) && duk_get_length(ctx, -1) < 32000)
                    setenv("RAMPART_DAEMON_OPTS", duk_get_string(ctx, -1), 1);
                duk_pop(ctx);
            }
            so.flags = RPC_SPAWN_DETACH;
            {
                /* started where this process was: the arguments (the script
                   path) are relative to that, and the script may have
                   changed directory since */
                extern char rampart_start_dir[];
                if (rampart_start_dir[0])
                    so.cwd = rampart_start_dir;
            }
            pid = rpc_spawn(rampart_exec, rampart_argv, &so);
            unsetenv("RAMPART_DAEMON_READY");
            unsetenv("RAMPART_DAEMON_OPTS");
            {
                /* a failed start keeps its place too, so ordinals line up */
                pid_t *np = realloc(daemon_pids, (npids + 1) * sizeof(pid_t));
                if (np)
                {
                    daemon_pids = np;
                    daemon_pids[npids++] = pid == -1 ? 0 : pid;
                }
            }
            if (pid == -1)
            {
                int e = errno;
                CloseHandle(ev);
                RP_THROW(ctx, "server.start: could not start the daemon: %s", strerror(e));
            }
            ph = OpenProcess(SYNCHRONIZE, FALSE, (DWORD)pid);
            hs[0] = ev;
            hs[1] = ph;
            r = WaitForMultipleObjects(ph ? 2 : 1, hs, FALSE, 120000);
            if (r != WAIT_OBJECT_0)
                fprintf(error_fh, "server.start: the daemon (pid %d) %s\n", (int)pid,
                        r == WAIT_OBJECT_0 + 1 ? "exited before it was listening" :
                                                 "did not report that it was listening");
            if (ph)
                CloseHandle(ph);
            CloseHandle(ev);
            duk_push_int(ctx, (int)pid);
            return 1;
        }

        /* this is the daemon */
        logging(ctx, ob_idx);
        server_pid = getpid();
        daemonize_stdio();

        /* get first port used */
        if (duk_rp_GPS_icase(ctx, ob_idx, "bind"))
        {
            if ( duk_is_string(ctx, -1) )
                getipport(duk_get_string(ctx,-1));
            else if ( duk_is_array(ctx, -1) )
            {
                if(duk_get_prop_index(ctx, -1, 0))
                    getipport(duk_get_string(ctx, -1));
                duk_pop(ctx);
            }
        }
        duk_pop(ctx);

        // run post fork function after "fork", before threads
        if (duk_rp_GPS_icase(ctx, ob_idx, "postForkFunc"))
        {
            REQUIRE_FUNCTION(ctx, -1, "server.start: postForkFunc must be a function");
            duk_call(ctx, 0);
        }
        duk_pop(ctx);
    }
#else
    if (daemon)
    {
        int child2par[2]={0};

        check_logs_writable(ctx, ob_idx);

        if (pipe(child2par) == -1)
        {
            fprintf(error_fh, "child2par pipe failed\n");
            exit (1);
        }

        signal(SIGHUP,SIG_IGN);

        //lock (almost) all locks in this thread
        rp_claim_all_locks();

        dpid=fork();
        if(dpid==-1)
        {
            fprintf(stderr, "server.start: fork failed\n");
            exit(1);
        }
        else if(!dpid)
        {   /* child */
            pid_t dpid2;

            close(child2par[0]);
            logging(ctx,ob_idx);
            if (setsid()==-1) {
                fprintf(error_fh, "server.start: failed to become a session leader while daemonising: %s",strerror(errno));
                exit(1);
            }
            /* need to double fork, and need to write back the pid of grandchild to parent. */

            dpid2=fork();

            if(dpid2==-1)
            {
                fprintf(stderr, "server.start: fork failed\n");
                exit(1);
            }
            else if(dpid2)
            {	/* still child */
                if(-1 == write(child2par[1], &dpid2, sizeof(pid_t)) )
                {
                    fprintf(error_fh, "server.start: failed to send pid to parent\n");
                }
                close(child2par[1]);
                exit(0);
            }
            
            /* else grandchild */

#ifdef __APPLE__
            /* Prevent macOS from throttling the daemon process.
               Without this, double-forked processes get QoS 9 (background)
               which on Apple Silicon means efficiency cores only (~12% speed).
               Must be set before any threads are created. */
            pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#endif

            rp_post_fork_clean_threads(); //threads are gone, remove related data
                                          //this call also does rp_unlock_all_locks(0)
            server_pid=getpid();
            ctx = (get_current_thread())->ctx;

            /* release the launcher's terminal before the slow part */
            daemonize_stdio();

            /* get first port used */
            if (duk_rp_GPS_icase(ctx, ob_idx, "bind"))
            {
                if ( duk_is_string(ctx, -1) )
                {
                    getipport(duk_get_string(ctx,-1));
                }
                else if ( duk_is_array(ctx, -1) )
                {
                    if(duk_get_prop_index(ctx, -1, 0))
                    {
                        getipport(duk_get_string(ctx, -1));
                    }
                    duk_pop(ctx);
                }
            }
            duk_pop(ctx);

            if(settitle)
            {
                if (BIND_IS_UNIX(ipany) || BIND_IS_FD(ipany))
                    setproctitle("rampart %s %s", RP_script, ipany);
                else
                    setproctitle("rampart %s %s:%d", RP_script, ipany, port);
            }
            else
                setproctitle("%s %s", rampart_argv[0], RP_script); //full path of script

            // run post fork function after fork, before threads
            if (duk_rp_GPS_icase(ctx, ob_idx, "postForkFunc"))
            {
                REQUIRE_FUNCTION(ctx, -1, "server.start: postForkFunc must be a function");
                duk_call(ctx, 0);
            }
            duk_pop(ctx);

        }
        else
        {
            //parent
            pid_t dpid2=0;
            int pstatus;

            rp_unlock_all_locks(1); //release claimed locks right befor fork

            close(child2par[1]);

            if(-1 == read(child2par[0], &dpid2, sizeof(pid_t)) )
            {
                fprintf(error_fh, "server.start: failed to get pid from child\n");
            }
            close(child2par[0]);

            //sometimes macos hangs with normal wait even though process dies. No idea why.
            while(waitpid(dpid,&pstatus,WNOHANG) == 0 ) usleep(1000);

            duk_push_int(ctx,(int)dpid2);
            return 1;
        }
    }
#endif /* _WIN32 */
    /* done with forking, now calloc */
    ssl_config = calloc(1, sizeof(evhtp_ssl_cfg_t));

    /* options from server({options},...) */
    if (ob_idx != -1)
    {
        if(!daemon)
            logging(ctx, ob_idx);

        /* unprivileged user if we are root */
#ifdef __linux__
        allow_user_switch=0;
#endif
        unprivu=0;
        unprivg=0;
        if (geteuid() == 0 || getuid() == 0)
        {
// As a very risky thing to do and as this only works on linux,
// this is and always will be an undocumented "feature".  
// Use at your own risk.
#ifdef __linux__
            if(duk_rp_GPS_icase(ctx, ob_idx, "allowUserSwitching"))
            {
                allow_user_switch=(int)REQUIRE_BOOL(ctx, -1, "server.start: parameter \"allowUserSwitching\" must be a Boolean");
            }
            duk_pop(ctx);
#endif
            if(duk_rp_GPS_icase(ctx, ob_idx, "user"))
            {
                const char *user=REQUIRE_STRING(ctx, -1, "server.start: parameter \"user\" requires a string (username)");
                struct passwd  *pwd;

                if(! (pwd = getpwnam(user)) )
                    RP_THROW(ctx, "server.start: error getting user '%s' in start()\n",user);

                if( !strcmp("root",user) )
                    fprintf(stderr,"\n******* WARNING: YOU ARE RUNNING SERVER AS ROOT. NOT A GOOD IDEA UNLESS YOU ARE DOING LIMITED TESTING. YOU'VE BEEN WARNED!!!! ********\n\n");
                else
                    fprintf(access_fh,"setting unprivileged user '%s'\n",user);
                unprivu=pwd->pw_uid;
                unprivg=pwd->pw_gid;
                /* remember for the $HOME fixup in rp_drop_privileges() */
                *unprivhome='\0';
                if(pwd->pw_dir && *pwd->pw_dir && strlen(pwd->pw_dir) < sizeof(unprivhome))
                    strcpy(unprivhome, pwd->pw_dir);
                snprintf(unprivname, sizeof(unprivname), "%s", user);
            }
            else
                RP_THROW(ctx, "server.start: starting as root requires you name a {user:'unpriv_user_name'} in start()");

            duk_pop(ctx);
        }

        /* threads */
        if (duk_rp_GPS_icase(ctx, ob_idx, "threads"))
        {
            confThreads = duk_rp_get_int_default(ctx, -1, -1);
            if(confThreads < 1)
            {
                // if we explicitly put a negative number - that is the same as unset.
                if(!duk_is_number(ctx, -1))
                    RP_THROW(ctx,"server.start: parameter \"threads\" invalid");
            }
        }
        duk_pop(ctx);

        /* cache-control header for fileserver */
        if (duk_rp_GPS_icase(ctx, ob_idx, "cacheControl"))
        {
            if(duk_is_boolean(ctx, -1))
            {
                if(!duk_get_boolean(ctx, -1))
                    cache_control=NULL;
            }
            else
                cache_control = REQUIRE_STRING(ctx, -1, "server.start: cacheControl requires a string");
        }
        duk_pop(ctx);

        /* default charset appended to "text/" Content-Type for fileserver */
        if (duk_rp_GPS_icase(ctx, ob_idx, "defaultCharset"))
        {
            if(duk_is_boolean(ctx, -1))
            {
                if(!duk_get_boolean(ctx, -1))
                    default_charset=NULL;
            }
            else
                default_charset = REQUIRE_STRING(ctx, -1, "server.start: defaultCharset requires a string or false");
        }
        duk_pop(ctx);

        /* fileserver compression */
        if (duk_rp_GPS_icase(ctx, ob_idx, "compressFiles"))
        {
            if(duk_is_boolean(ctx, -1))
            {
                if(!duk_get_boolean(ctx, -1))
                    compressibles=NULL;
            }
            else if (duk_is_array(ctx, -1))
            {
                size_t i=0, members = (size_t)duk_get_length(ctx, -1);

                compressibles=NULL;
                REMALLOC(compressibles, (members+1)*sizeof(char*));
                for (;i<members;i++)
                {
                    duk_get_prop_index(ctx, -1, (duk_uarridx_t)i);
                    compressibles[(int)i] = strdup(REQUIRE_STRING(ctx, -1, "server.start compressFiles - requires a Boolean or an array of strings (file extensions)"));
                    duk_pop(ctx);
                }
                compressibles[members]=NULL;
            }
            else
                RP_THROW(ctx, "server.start compressFiles - requires a Boolean or an array of strings (file extensions)");
        }
        else
        {   //turn off gzip compression by default
            compressibles=NULL;
        }
        duk_pop(ctx);

        /* compress scripts */
        if (duk_rp_GPS_icase(ctx, ob_idx, "compressScripts"))
        {
            compress_scripts = REQUIRE_BOOL(ctx, -1, "server.start compressScripts - requires a Boolean");
        }
        duk_pop(ctx);


        /* compress level */
        if (duk_rp_GPS_icase(ctx, ob_idx, "compressLevel"))
        {
            int cl = REQUIRE_INT(ctx, -1, "server.start compressLevel - requires an Integer 1-10");
            if (cl < 1 || cl > 10)
                RP_THROW(ctx, "server.start compressLevel - requires an Integer 1-10");
            compress_level=cl;
        }
        duk_pop(ctx);

        /* compress min size */
        if (duk_rp_GPS_icase(ctx, ob_idx, "compressMinSize"))
        {
            int cs = REQUIRE_INT(ctx, -1, "server.start compressMinSize - requires an Integer greater than 0");
            if (cs < 1)
                RP_THROW(ctx, "server.start compressMinSize - requires an Integer greater than 0");
            comp_min_size=cs;
        }
        duk_pop(ctx);

        /* max body size, for post and websockets */
        if (duk_rp_GPS_icase(ctx, ob_idx, "maxBodySize"))
        {
            max_body_size = (uint64_t) (REQUIRE_NUMBER(ctx, -1, "server.start: maxBodySize requires a number" ));
        }
        duk_pop(ctx);

        /* developer's mode throws errors to client as 500 Internal Server Error
           with the error message.  Otherwise a 404 is sent */
        if (duk_rp_GPS_icase(ctx, ob_idx, "developerMode"))
        {
            REQUIRE_BOOL(ctx, -1, "developerMode requires a boolean (true|false)");
            if(duk_get_boolean(ctx, -1))
                developer_mode=1;
        }
        duk_pop(ctx);

        /* multithreaded */
        if (duk_rp_GPS_icase(ctx, ob_idx, "usethreads"))
        {
            if(!REQUIRE_BOOL(ctx, -1, "server.start: parameter \"threads\" requires a boolean (true|false)"))
                confThreads=1;
        }
        duk_pop(ctx);

         /* connect timeout */
        if (duk_rp_GPS_icase(ctx, ob_idx, "connectTimeout"))
        {
            double to = REQUIRE_NUMBER(ctx, -1,  "server.start: parameter \"connectTimeout\" requires a number (float)");
            ctimeout.tv_sec = (time_t)to;
            ctimeout.tv_usec = (suseconds_t)1000000.0 * (to - (double)ctimeout.tv_sec);
            fprintf(access_fh, "set connection timeout to %d sec and %d microseconds\n", (int)ctimeout.tv_sec, (int)ctimeout.tv_usec);
        }
        duk_pop(ctx);

        /* script timeout */
        if (duk_rp_GPS_icase(ctx, ob_idx, "scriptTimeout"))
        {
            double to = REQUIRE_NUMBER(ctx, -1, "server.start: parameter \"scriptTimeout\" requires a number (float)");
            if(to>0.0)
            {
                dhs->timeout = (int)(to*1000.0);
                fprintf(access_fh, "set script timeout to %d millisecs\n", dhs->timeout);
            }
        }
        duk_pop(ctx);

        /* ssl opts*/
        if (duk_rp_GPS_icase(ctx, ob_idx, "secure"))
        {
            rp_using_ssl = REQUIRE_BOOL(ctx, -1, "server.start: parameter \"secure\" requires a boolean (true|false)");
        }
        duk_pop(ctx);

        if (rp_using_ssl)
        {
            get_secure(ctx, ob_idx, ssl_config);
        }

        /* httpRedirect: <number>, "ip:port" string, or
           { port: N | bind: "ip:port", passthrough: { "/url/": "/fs/dir/", ... } }
           Spawns an auxiliary plain-HTTP listener that 301-redirects
           every request to https://<host>:<https-port><path>?<query>,
           except paths matching a passthrough prefix — those are
           served from disk via the existing fileserver callback.
           Typical passthrough use: ACME /.well-known/acme-challenge/
           for letsencrypt renewals. */
        if (duk_rp_GPS_icase(ctx, ob_idx, "httpRedirect")) {
            if (duk_is_number(ctx, -1)) {
                double p = duk_get_number(ctx, -1);
                if (p < 1.0 || p > 65535.0)
                    RP_THROW(ctx, "server.start: httpRedirect port must be 1..65535");
                http_redirect_port = (uint16_t)p;
            } else if (duk_is_string(ctx, -1)) {
                /* getipport writes into the function's own ipany[] + port locals,
                   so snapshot afterwards. */
                getipport(duk_get_string(ctx, -1));
                if (BIND_IS_UNIX(ipany) || BIND_IS_FD(ipany))
                    RP_THROW(ctx, "server.start: httpRedirect must be a port number or an 'ip:port' string");
                http_redirect_port = port;
                http_redirect_bind_ip = strdup(ipany);
            } else if (duk_is_object(ctx, -1) && !duk_is_array(ctx, -1) && !duk_is_function(ctx, -1)) {
                /* object form: port or bind, plus optional passthrough */
                int got_port = 0;
                if (duk_get_prop_string(ctx, -1, "port")) {
                    if (!duk_is_number(ctx, -1))
                        RP_THROW(ctx, "server.start: httpRedirect.port must be a number");
                    double p = duk_get_number(ctx, -1);
                    if (p < 1.0 || p > 65535.0)
                        RP_THROW(ctx, "server.start: httpRedirect.port must be 1..65535");
                    http_redirect_port = (uint16_t)p;
                    got_port = 1;
                }
                duk_pop(ctx);
                if (!got_port) {
                    if (duk_get_prop_string(ctx, -1, "bind")) {
                        if (!duk_is_string(ctx, -1))
                            RP_THROW(ctx, "server.start: httpRedirect.bind must be an 'ip:port' string");
                        getipport(duk_get_string(ctx, -1));
                        if (BIND_IS_UNIX(ipany) || BIND_IS_FD(ipany))
                            RP_THROW(ctx, "server.start: httpRedirect.bind must be an 'ip:port' string");
                        http_redirect_port = port;
                        http_redirect_bind_ip = strdup(ipany);
                        got_port = 1;
                    }
                    duk_pop(ctx);
                }
                if (!got_port)
                    RP_THROW(ctx, "server.start: httpRedirect object requires either 'port' or 'bind'");

                if (duk_get_prop_string(ctx, -1, "passthrough")) {
                    if (!duk_is_object(ctx, -1) || duk_is_array(ctx, -1) || duk_is_function(ctx, -1))
                        RP_THROW(ctx, "server.start: httpRedirect.passthrough must be an object mapping url prefixes to filesystem paths");
                    duk_enum(ctx, -1, 0);
                    while (duk_next(ctx, -1, 1)) {
                        const char *k = duk_get_string(ctx, -2);
                        if (!duk_is_string(ctx, -1))
                            RP_THROW(ctx, "server.start: httpRedirect.passthrough[%s] must be a filesystem-path string", k ? k : "?");
                        const char *v = duk_get_string(ctx, -1);
                        if (!k || !*k || k[0] != '/')
                            RP_THROW(ctx, "server.start: httpRedirect.passthrough key '%s' must start with '/'", k ? k : "?");
                        /* fs-path validation up front so a bad config fails
                           fast — before the worker pool starts. */
                        if (!v || !*v)
                            RP_THROW(ctx, "server.start: httpRedirect.passthrough[%s] fs path is empty", k);
                        struct stat _pt_sb;
                        if (stat(v, &_pt_sb) != 0)
                            RP_THROW(ctx, "server.start: httpRedirect.passthrough[%s] fs path '%s' does not exist (%s)",
                                k, v, strerror(errno));
                        if (!S_ISDIR(_pt_sb.st_mode))
                            RP_THROW(ctx, "server.start: httpRedirect.passthrough[%s] fs path '%s' is not a directory",
                                k, v);
                        int n = http_redirect_n_pt + 1;
                        REMALLOC(http_redirect_pt_paths, n * sizeof(char*));
                        REMALLOC(http_redirect_pt_dirs,  n * sizeof(char*));
                        http_redirect_pt_paths[n-1] = strdup(k);
                        http_redirect_pt_dirs[n-1]  = strdup(v);
                        http_redirect_n_pt = n;
                        duk_pop_2(ctx);
                    }
                    duk_pop(ctx); /* enum */
                }
                duk_pop(ctx);     /* passthrough value (or undefined) */
            } else {
                RP_THROW(ctx, "server.start: httpRedirect must be a number (port), 'ip:port' string, or an object {port|bind, passthrough?}");
            }
            /* Validate early — before any pool init — that we have a secure
               listener somewhere. Bind: mode → top-level secure; listen mode →
               at least one block must be secure:true. The block check is left
               to construction (we'd have to scan the array twice otherwise);
               this early check catches the common bind:-mode mistake cleanly. */
            if (listen_block_count == 0 && !rp_using_ssl)
                RP_THROW(ctx, "server.start: httpRedirect requires secure:true (in bind: mode) or at least one secure listen block");
        }
        duk_pop(ctx);
    }

    /* use specified number of threads */
    if (confThreads > 0)
    {
        nthr = confThreads;
    }
    else
    /* not specified, so set to number of processor cores */
    {
        nthr = sysconf(_SC_NPROCESSORS_ONLN);
    }

    totnthreads = nthr;

    fprintf(access_fh, "HTTP server - initializing with %d threads\n",
           totnthreads);

    /* logging function */
    if (duk_rp_GPS_icase(ctx, ob_idx, "logFunc"))
    {
        const char *fname=NULL;
        if (duk_is_function(ctx, -1))
        {
            duk_get_prop_string(ctx, -1, "name");
            fname = duk_get_string(ctx, -1);
            duk_pop(ctx);
            fprintf(access_fh, "mapping logFunc    to function   %-20s ->    function %s()\n", "", fname);
        }
        else if (duk_is_null(ctx, -1) || ( duk_is_boolean(ctx, -1) && ! duk_get_boolean(ctx, -1) ) )
            goto endlogfunc;
        else
            RP_THROW(ctx, "server.start: Option for logFunc must be a function or null/false");

        rp_have_log_func=1;

        /* copy function into hidden symbol. it will be copied to each thr stack in rp_new_thread() */
        duk_put_global_string(ctx, DUK_HIDDEN_SYMBOL("logfunc"));
    }

    endlogfunc:

    /* rampart: pre-bind the legacy bind: sockets now, while still privileged,
       so a privilege drop can later move ahead of worker-context creation
       (globals set after the drop still propagate to workers). The matching
       attach happens further below in bind_sock_port() -> evhtp_accept_socket().
       This mirrors the legacy bind traversal at the bottom of start() and MUST
       keep the same order so the prebind_take() consume lines up. Listen mode
       (listen_block_count>0) binds on the existing path. ip/port state that
       getipport() clobbers is saved/restored because the late path re-derives
       it but other setup in between may read `port`. */
    if (listen_block_count == 0)
    {
        uint16_t saved_port = port;
        char     saved_ipany[BINDADDRSZ];
        memcpy(saved_ipany, ipany, sizeof saved_ipany);

        if (duk_rp_GPS_icase(ctx, ob_idx, "bind"))
        {
            if (duk_is_string(ctx, -1))
            {
                evutil_socket_t fd;
                getipport(duk_get_string(ctx, -1));
                if ((fd = prebind(ipany, port)) == -1)
                    RP_THROW(ctx, "server.start: could not bind to %s: %s", BINDDESC(ipany, port), strerror(errno));
                prebind_push(ipany, port, fd);
            }
            else if (duk_is_array(ctx, -1))
            {
                int n = duk_get_length(ctx, -1);
                for (i = 0; i < n; i++)
                {
                    if (duk_get_prop_index(ctx, -1, (duk_uarridx_t)i))
                    {
                        evutil_socket_t fd;
                        getipport(duk_get_string(ctx, -1));
                        if ((fd = prebind(ipany, port)) == -1)
                            RP_THROW(ctx, "server.start: could not bind to %s: %s", BINDDESC(ipany, port), strerror(errno));
                        prebind_push(ipany, port, fd);
                    }
                    duk_pop(ctx);
                }
            }
            /* else: bad type -- leave the descriptive throw to the late path */
        }
        else
        {
            evutil_socket_t fd;
            if ((fd = evhtp_prebind_socket(ipv4, port)) == -1)
                RP_THROW(ctx, "server.start: could not bind to %s port %d", ipv4, port);
            prebind_push(ipv4, port, fd);
            if ((fd = evhtp_prebind_socket(ipv6, port)) == -1)
                RP_THROW(ctx, "server.start: could not bind to %s port %d", ipv6, port);
            prebind_push(ipv6, port, fd);
        }
        duk_pop(ctx);

        port = saved_port;
        memcpy(ipany, saved_ipany, sizeof saved_ipany);
    }
    else  /* listen_block_count > 0 : pre-bind every block's sockets, in the
             same block/entry order the late listen_bind_block_to_htp_ pass uses */
    {
        duk_push_global_stash(ctx);
        duk_get_prop_string(ctx, -1, "rampart_server_listen");
        duk_remove(ctx, -2);
        duk_idx_t lidx = duk_get_top_index(ctx);
        for (int b = 0; b < listen_block_count; b++)
            listen_prebind_block_(ctx, lidx, b);
        duk_pop(ctx);
    }

    /* rampart: pre-bind the httpRedirect (redir) low port too, in BOTH modes,
       so it is bound before the drop -- its late bind is the last bind_sock_port
       call, so it is pushed last here to keep the FIFO consume aligned. */
    if (http_redirect_port)
    {
        evutil_socket_t fd;
        if (http_redirect_bind_ip)
        {
            if ((fd = evhtp_prebind_socket(http_redirect_bind_ip, http_redirect_port)) == -1)
                RP_THROW(ctx, "server.start: httpRedirect: could not bind to %s port %u", http_redirect_bind_ip, (unsigned)http_redirect_port);
            prebind_push(http_redirect_bind_ip, http_redirect_port, fd);
        }
        else
        {
            if ((fd = evhtp_prebind_socket("0.0.0.0", http_redirect_port)) == -1)
                RP_THROW(ctx, "server.start: httpRedirect: could not bind to 0.0.0.0 port %u", (unsigned)http_redirect_port);
            prebind_push("0.0.0.0", http_redirect_port, fd);
            if ((fd = evhtp_prebind_socket("ipv6:::", http_redirect_port)) == -1)
                RP_THROW(ctx, "server.start: httpRedirect: could not bind to [::] port %u", (unsigned)http_redirect_port);
            prebind_push("ipv6:::", http_redirect_port, fd);
        }
    }

    /* rampart: with the legacy bind: ports now pre-bound above (while still
       privileged), drop privileges on THIS (main) thread and run preThreadFunc
       on the main ctx -- BEFORE worker-context creation, so globals it sets
       propagate to the workers, and it (and the workers) run unprivileged.
       Gated to the cases the pre-bind path fully covers: legacy bind: and no
       SSL. SSL key files (loaded further below) and listen: binds still need
       root, so those keep the legacy initThread drop; preThreadFunc is refused
       there rather than run with the wrong privileges. */
    /* rampart: per-block SSL configs for listen mode, pre-built (cert/key in
       memory) before the drop, applied after htp creation. NULL per non-secure
       block, NULL array entirely in legacy mode. */
    evhtp_ssl_cfg_t **listen_ssl_cfgs = NULL;

    if (listen_block_count == 0)
    {
        /* legacy SSL: make sure cert + key are in memory before dropping. If
           given as files (sslCertFile/sslKeyFile), read them now while still
           root; if given as sslCert/sslKey they are already in ssl_config.
           evhtp then loads from memory and never opens the (possibly root-only)
           files after the drop. */
        if (rp_using_ssl && ssl_config)
        {
            if (!ssl_config->cert_buf && ssl_config->pemfile)
            {
                ssl_config->cert_buf = rp_read_file_pem(ssl_config->pemfile);
                if (!ssl_config->cert_buf)
                    RP_THROW(ctx, "server.start: cannot read SSL cert '%s': %s",
                             ssl_config->pemfile, strerror(errno));
            }
            if (!ssl_config->key_buf && ssl_config->privfile)
            {
                ssl_config->key_buf = rp_read_file_pem(ssl_config->privfile);
                if (!ssl_config->key_buf)
                    RP_THROW(ctx, "server.start: cannot read SSL key '%s': %s",
                             ssl_config->privfile, strerror(errno));
            }
        }
    }
    else
    {
        /* listen SSL: build each secure block's cfg with cert/key in memory
           (read here as root); applied later via listen_block_apply_ssl_. */
        CALLOC(listen_ssl_cfgs, sizeof(evhtp_ssl_cfg_t*) * (size_t)listen_block_count);

        duk_push_global_stash(ctx);
        duk_get_prop_string(ctx, -1, "rampart_server_listen");
        duk_remove(ctx, -2);
        duk_idx_t lidx = duk_get_top_index(ctx);
        for (int b = 0; b < listen_block_count; b++)
        {
            duk_get_prop_index(ctx, lidx, (duk_uarridx_t)b);
            duk_idx_t bidx = duk_get_top_index(ctx);
            if (listen_block_effective_secure_(ctx, ob_idx, bidx))
                listen_ssl_cfgs[b] = listen_block_build_ssl_cfg_(ctx, ob_idx, bidx, b);
            duk_pop(ctx); /* block */
        }
        duk_pop(ctx); /* listen array */
    }

    rp_drop_privileges(ctx);   /* no-op unless started as root with a user: */

    /* preThreadFunc: runs on the main ctx, post-drop, before worker creation,
       in BOTH legacy and listen modes */
    if (duk_rp_GPS_icase(ctx, ob_idx, "preThreadFunc"))
    {
        REQUIRE_FUNCTION(ctx, -1, "server.start: preThreadFunc must be a function");
        duk_call(ctx, 0);
    }
    duk_pop(ctx);              /* return value, or the undefined from GPS_icase */

    // keep a separate array distinct from **rpthread just for the server.
    REMALLOC(server_thread, totnthreads*sizeof(RPTHR*));
    for (i = 0; i < totnthreads; i++)
    {
        /* rp_new_thread will initialize two contexts for each thread
           the second one is used for websockets and will never
           be destroyed in a timeout.
        */
        if(i)
            server_thread[i]=rp_new_thread(RPTHR_FLAG_SERVER, NULL);
        else
            server_thread[i]=rp_new_thread(RPTHR_FLAG_SERVER|RPTHR_FLAG_THR_SAFE, NULL);

        if(!server_thread[i])
            RP_THROW(ctx, "server.start(): could not create a new thread structure");

        /* the arrays that hold functions. will be stored to global stash in initThread */
        duk_push_array(server_thread[i]->ctx);
        duk_push_array(server_thread[i]->wsctx);
    }

    htp = evhtp_new(mainthr->base, NULL);
    main_htp = htp;

    /* TCP_NODELAY on every accepted socket. Disables Nagle so headers
       go out immediately and don't wait 40+ ms for the body's first
       segment. Critical for sub-MSS responses; benign for large ones.
       Same pattern as nginx, Apache, every modern HTTP server. */
    htp->flags |= EVHTP_FLAG_ENABLE_NODELAY;

    evhtp_set_max_keepalive_requests(htp, 128);
    evhtp_set_max_body_size(htp, max_body_size);

    /* Phase 4: in listen mode, hoist creation of htps for blocks 1..N-1
       *before* the map block, so per-block map registration has a
       target htp to register against. listen_htps[0] is always main_htp.
       Phase 3b also runs SSL init for each `secure: true` block here,
       BEFORE the thread pool is started (so a cert/key validation throw
       doesn't strand worker threads). Full bind/timeouts/pool-borrow
       still happen in the Phase 3 finalisation loop after threads init. */
    evhtp_t **listen_htps = NULL;
    if (listen_block_count > 0) {
        listen_htps = malloc(sizeof(evhtp_t*) * (size_t)listen_block_count);
        if (!listen_htps)
            RP_THROW(ctx, "server.start: malloc listen_htps failed");
        listen_htps[0] = htp;  /* main_htp */
        for (int b = 1; b < listen_block_count; b++) {
            listen_htps[b] = evhtp_new(mainthr->base, NULL);
            if (!listen_htps[b])
                RP_THROW(ctx, "server.start: listen[%d]: evhtp_new failed", b);
            listen_htps[b]->flags |= EVHTP_FLAG_ENABLE_NODELAY;
            evhtp_set_max_keepalive_requests(listen_htps[b], 128);
            evhtp_set_max_body_size(listen_htps[b], max_body_size);
        }
        /* Per-block SSL init + maxBodySize override (before threads, before map). */
        duk_push_global_stash(ctx);
        duk_get_prop_string(ctx, -1, "rampart_server_listen");
        duk_remove(ctx, -2);
        duk_idx_t larr = duk_get_top_index(ctx);
        for (int b = 0; b < listen_block_count; b++) {
            duk_get_prop_index(ctx, larr, (duk_uarridx_t)b);
            duk_idx_t bidx = duk_get_top_index(ctx);

            int64_t mbs = listen_block_effective_max_body_size_(ctx, ob_idx, bidx);
            if (mbs >= 0)
                evhtp_set_max_body_size(listen_htps[b], (uint64_t)mbs);

            if (listen_ssl_cfgs && listen_ssl_cfgs[b]) {
                /* cfg built (cert/key in memory) before the drop; apply now */
                listen_block_apply_ssl_(ctx, listen_htps[b], listen_ssl_cfgs[b], ob_idx, b);
                if (!rp_using_ssl) { rp_using_ssl = 1; scheme = "https://"; }
            }
            duk_pop(ctx);
        }
        duk_pop(ctx); /* listen array */
    }

    /* testing for pure c benchmarking*
    evhtp_set_cb(htp, "/test", testcb, NULL);
    */
    /* file system and function mapping */

    if (ob_idx != -1)
    {
        /* default number of bytes for an open ended range request */
        if (duk_rp_GPS_icase(ctx, ob_idx, "defaultRangeMBytes"))
        {
            double drmb = REQUIRE_NUMBER(ctx, -1, "server.start: Option 'defaultRangeMBytes' must be a number >0.01 and <=1000 (megabytes)");
            if(drmb < 0.01 || drmb > 1000.0)
                RP_THROW(ctx,  "server.start: Option 'defaultRangeMBytes' must be a number >0.01 and <=1000 (megabytes)");

            default_range_bytes = (size_t)( drmb * 1048576.0);
        }
        duk_pop(ctx);

        /* custom 404 page/function */
        if (duk_rp_GPS_icase(ctx, ob_idx, "notFoundFunc"))
        {
            if ( duk_is_object(ctx,-1) )
            {   /* map to function or module */
                /* copy the function to array at stack pos 0 */
                const char *fname;
                char mod=MODULE_NONE;

                if (duk_is_function(ctx, -1))
                {
                    duk_get_prop_string(ctx, -1, "name");
                    fname = duk_get_string(ctx, -1);
                    duk_pop(ctx);
                    fprintf(access_fh, "mapping not found  to function   %-20s ->    function %s()\n", "404", fname);
                }
                else if (duk_get_prop_string(ctx,-1, "module") )
                {
                    fname = duk_get_string(ctx, -1);
                    duk_pop(ctx);
                    fprintf(access_fh, "mapping not found  to function   %-20s ->    module:%s\n", "404", fname);
                    mod=MODULE_FILE;
                }
                else
                    RP_THROW(ctx, "server.start: Option for notFoundFunc must be a function or an object to load a module (e.g. {module:'mymodule'}");

                /* copy function into array at pos 0 in stack and into index fpos in array */
                duk_put_prop_index(ctx, 0, fpos);

                dhs404 = new_dhs(ctx, fpos);
                dhs404->module=mod;

                dhs404->timeout = dhs->timeout;
                /* copy function to all the heaps/ctxs */

                if(mod)
                {
                    for (i=0;i<totnthreads;i++) 
                    {
                        copy_mod_func(ctx, server_thread[i]->ctx, fpos);
                        copy_mod_func(ctx, server_thread[i]->wsctx, fpos);
                    }
                }
                else
                    copy_cb_func(dhs404, totnthreads);
                fpos++;
            }
            else
                RP_THROW(ctx, "server.start: Option for notFoundFunc must be a function or an object to load a module (e.g. {module:'mymodule'}");

        }
        // NO POP

        /* beginFunc */
        if (duk_rp_GPS_icase(ctx, ob_idx, "beginFunc"))
        {
            if ( duk_is_object(ctx,-1) )
            {   /* map to function or module */
                /* copy the function to array at stack pos 0 */
                const char *fname;
                char mod=MODULE_NONE;

                if (duk_is_function(ctx, -1))
                {
                    duk_get_prop_string(ctx, -1, "name");
                    fname = duk_get_string(ctx, -1);
                    duk_pop(ctx);
                    fprintf(access_fh, "mapping beginFunc  to function   %-20s ->    function %s()\n", "", fname);
                }
                else if (duk_get_prop_string(ctx,-1, "module") )
                {
                    fname = REQUIRE_STRING(ctx, -1, "beginFunc: property 'module' must be a string");
                    duk_pop(ctx);
                    fprintf(access_fh, "mapping beginFunc  to function   %-20s ->    module:%s\n", "", fname);
                    mod=MODULE_FILE;
                }
                else
                    RP_THROW(ctx, "server.start: Option for beginFunc must be a function or an object to load a module (e.g. {module:'mymodule'}");

                /* copy function into array at pos 0 in stack and into index fpos in array */
                duk_put_prop_index(ctx, 0, fpos);

                dhs_beginfunc_template = new_dhs(ctx, fpos);
                dhs_beginfunc_template->module=mod;

                dhs_beginfunc_template->timeout = dhs->timeout;

                /* copy function to all the heaps/ctxs */

                if(mod)
                {
                    dhs_beginfunc_template->module_name=(char*)fname; //this will always be a valid bit of memory reffed on duktape main thread stack
                    for (i=0;i<totnthreads;i++)
                    {
                        copy_mod_func(ctx, server_thread[i]->ctx, fpos);
                        copy_mod_func(ctx, server_thread[i]->wsctx, fpos);
                    }
                }
                else
                    copy_cb_func(dhs_beginfunc_template, totnthreads);
                fpos++;
            }
            else if(! (duk_is_boolean(ctx,-1) && !duk_get_boolean(ctx, -1)) && !duk_is_null(ctx, -1) )
                RP_THROW(ctx, "server.start: Option for beginFunc must be false, a Function or an Object to load a module (e.g. {module:'mymodule'}");

            if (duk_rp_GPS_icase(ctx, ob_idx, "beginFuncOnFile"))
                begin_run_on_file=REQUIRE_BOOL(ctx, -1, "server.start: Option for beginFuncOnFile must be a Boolean");
            duk_pop(ctx);
        }
        // NO POP

        /* authMod */
        if (duk_rp_GPS_icase(ctx, ob_idx, "authMod"))
        {
            const char *auth_mod_name = NULL;
            char auth_mod_name_buf[PATH_MAX] = {0};
            int auth_is_inline_func = 0;

            if (duk_is_boolean(ctx, -1) && duk_get_boolean(ctx, -1))
            {
                /* authMod: true — use default rampart-auth */
                auth_mod_name = "rampart-auth";
            }
            else if (duk_is_function(ctx, -1))
            {
                /* authMod: function(req){...} — inline function.
                   Cache on main ctx. Threads get it copied in initThread
                   via auth_inline_fpos + copy_cb_func pattern. */
                auth_is_inline_func = 1;
                duk_dup(ctx, -1);
                duk_put_global_string(ctx, DUK_HIDDEN_SYMBOL(AUTH_FUNC_SYM));
            }
            else if (duk_is_string(ctx, -1))
            {
                /* authMod: "my-custom-auth" — module name/path */
                strncpy(auth_mod_name_buf, duk_get_string(ctx, -1), PATH_MAX - 1);
                auth_mod_name = auth_mod_name_buf;
            }
            else if (duk_is_object(ctx, -1) && !duk_is_array(ctx, -1))
            {
                /* authMod: {module: "my-custom-auth"} — beginFunc style */
                if (duk_get_prop_string(ctx, -1, "module"))
                {
                    auth_mod_name = REQUIRE_STRING(ctx, -1,
                        "server.start: authMod.module must be a string");
                    strncpy(auth_mod_name_buf, auth_mod_name, PATH_MAX - 1);
                    auth_mod_name = auth_mod_name_buf;
                }
                else
                    RP_THROW(ctx, "server.start: authMod object must have a 'module' property");
                duk_pop(ctx); /* pop module string */
            }
            else if (!(duk_is_boolean(ctx, -1) && !duk_get_boolean(ctx, -1)) && !duk_is_null(ctx, -1))
            {
                RP_THROW(ctx, "server.start: authMod must be true, false, a Function, a String, or {module:'name'}");
            }
            duk_pop(ctx);

            if (auth_mod_name || auth_is_inline_func)
            {
                char auth_conf_path_buf[PATH_MAX] = {0};
                const char *auth_conf_path = NULL;

                /* load authModConf — a JS module that exports config object */
                if (duk_rp_GPS_icase(ctx, ob_idx, "authModConf"))
                {
                    auth_conf_path = REQUIRE_STRING(ctx, -1, "server.start: authModConf must be a string path to a config module");
                    strncpy(auth_conf_path_buf, auth_conf_path, PATH_MAX - 1);
                    auth_conf_path = auth_conf_path_buf;
                    duk_pop(ctx);
                }
                else
                {
                    duk_pop(ctx);
                    /* authModConf is required for the built-in rampart-auth module */
                    if (auth_mod_name && strcmp(auth_mod_name, "rampart-auth") == 0)
                        RP_THROW(ctx, "server.start: authModConf is required when authMod is true (path to config module)");
                    auth_conf_path = NULL;
                }

                /* load the config module via require(), if provided */
                if (auth_conf_path)
                {
                    int j;

                    if (duk_rp_resolve(ctx, auth_conf_path) != 1)
                    {
                        const char *err = duk_safe_to_string(ctx, -1);
                        RP_THROW(ctx, "server.start: authModConf: failed to load '%s': %s", auth_conf_path, err);
                    }
                    /* stack: [ ... module_obj ] */
                    duk_get_prop_string(ctx, -1, "exports");
                    duk_remove(ctx, -2);
                    /* stack: [ ... config_obj ] */

                    if (!duk_is_object(ctx, -1))
                        RP_THROW(ctx, "server.start: authModConf: module '%s' must export an object", auth_conf_path);

                    /* how often to revalidate an open websocket */
                    if (duk_get_prop_string(ctx, -1, "wsRecheckSeconds"))
                    {
                        if (duk_is_number(ctx, -1))
                        {
                            auth_ws_recheck = duk_get_int(ctx, -1);
                            if (auth_ws_recheck < 0) auth_ws_recheck = 0;
                        }
                    }
                    duk_pop(ctx);

                    /* extract protected paths config into C structs for server-side enforcement */
                    if (duk_get_prop_string(ctx, -1, "protectedPaths") && duk_is_object(ctx, -1))
                    {
                        int count = 0;
                        duk_enum(ctx, -1, 0);
                        while (duk_next(ctx, -1, 0)) { count++; duk_pop(ctx); }
                        duk_pop(ctx); /* pop enum */

                        REMALLOC(auth_ppaths, count * sizeof(rp_auth_ppath));
                        auth_num_ppaths = count;

                        j = 0;
                        duk_enum(ctx, -1, 0);
                        while (duk_next(ctx, -1, 1))
                        {
                            auth_ppaths[j].path = strdup(duk_get_string(ctx, -2));
                            auth_ppaths[j].pathlen = (int)strlen(auth_ppaths[j].path);
                            if (duk_get_prop_string(ctx, -1, "level"))
                                auth_ppaths[j].level = duk_get_int_default(ctx, -1, 0);
                            duk_pop(ctx);
                            if (duk_get_prop_string(ctx, -1, "redirect"))
                                auth_ppaths[j].redirect = strdup(duk_get_string(ctx, -1));
                            else
                                auth_ppaths[j].redirect = NULL;
                            duk_pop(ctx);
                            duk_pop_2(ctx); /* key and value */
                            j++;
                        }
                        duk_pop(ctx); /* pop enum */
                    }
                    duk_pop(ctx); /* pop protectedPaths or undefined */

                    /* extract redirectExtensions */
                    if (duk_get_prop_string(ctx, -1, "redirectExtensions") && duk_is_array(ctx, -1))
                    {
                        int n = (int)duk_get_length(ctx, -1);
                        REMALLOC(auth_redir_exts, n * sizeof(char *));
                        auth_num_redir_exts = n;
                        for (j = 0; j < n; j++)
                        {
                            duk_get_prop_index(ctx, -1, (duk_uarridx_t)j);
                            auth_redir_exts[j] = strdup(duk_safe_to_string(ctx, -1));
                            duk_pop(ctx);
                        }
                    }
                    else
                    {
                        auth_num_redir_exts = 4;
                        REMALLOC(auth_redir_exts, 4 * sizeof(char *));
                        auth_redir_exts[0] = strdup("");
                        auth_redir_exts[1] = strdup(".html");
                        auth_redir_exts[2] = strdup(".htm");
                        auth_redir_exts[3] = strdup(".txt");
                    }
                    duk_pop(ctx); /* pop redirectExtensions or undefined */

                    /* resolve dbPath to an absolute disk path.  Prefer
                       serverConf.dataRoot (set explicitly by the user, e.g.
                       in entry_script.js) over RP_script_path (which for a
                       bundle is the virtual ":zip:" sentinel and can't be
                       a real LMDB location). */
                    {
                        const char *db_base = NULL;
                        /* fish out serverConf.dataRoot from the outer config */
                        if (duk_rp_GPS_icase(ctx, ob_idx, "dataRoot")
                            && duk_is_string(ctx, -1))
                            db_base = duk_get_string(ctx, -1);
                        /* leave it on the stack so the pointer stays valid;
                           we'll pop after we're done using db_base */
                        if (!db_base || !*db_base
                            || strncmp(db_base, ":zip:", 5) == 0)
                            db_base = RP_script_path;

                        /* a relative dbPath is relative to serverRoot, as in
                           apps/auth.js; only the default lives in dataRoot. */
                        {
                            const char *srv_base = NULL;
                            if (duk_rp_GPS_icase(ctx, ob_idx, "serverRoot")
                                && duk_is_string(ctx, -1))
                                srv_base = duk_get_string(ctx, -1);
                            if (!srv_base || !*srv_base
                                || strncmp(srv_base, ":zip:", 5) == 0)
                                srv_base = RP_script_path;
                            /* stack: [ ... config dataRoot serverRoot ] */

                            if (duk_get_prop_string(ctx, -3, "dbPath"))
                            {
                                const char *dbrel = duk_get_string(ctx, -1);
                                if (dbrel && !RP_IS_ABS_PATH(dbrel))
                                {
                                    char resolved[PATH_MAX];
                                    snprintf(resolved, PATH_MAX, "%s/%s", srv_base, dbrel);
                                    duk_pop(ctx);
                                    duk_push_string(ctx, resolved);
                                    duk_put_prop_string(ctx, -4, "dbPath");
                                }
                                else
                                    duk_pop(ctx);
                            }
                            else
                            {
                                duk_pop(ctx);
                                char resolved[PATH_MAX];
                                snprintf(resolved, PATH_MAX, "%s/auth", db_base);
                                duk_push_string(ctx, resolved);
                                duk_put_prop_string(ctx, -4, "dbPath");
                            }
                            duk_pop(ctx); /* pop serverRoot or undefined */
                        }
                        duk_pop(ctx); /* pop dataRoot or undefined */
                    }

                    /* store parsed config in a hidden symbol for the auth module to read */
                    duk_dup(ctx, -1);                           /* stack: [ ... config config ] */
                    duk_put_global_string(ctx, DUK_HIDDEN_SYMBOL("authModConf")); /* stack: [ ... config ] */

                    /* Encoded here, on the main thread: a thread must not do
                       duktape work on main_ctx, which the main thread is using. */
                    if (auth_conf_cbor)
                    {
                        free(auth_conf_cbor);
                        auth_conf_cbor = NULL;
                        auth_conf_cbor_len = 0;
                    }
                    duk_dup(ctx, -1);                           /* stack: [ ... config config ] */
                    duk_cbor_encode(ctx, -1, 0);                /* stack: [ ... config buf ] */
                    {
                        duk_size_t sz = 0;
                        void *b = duk_get_buffer_data(ctx, -1, &sz);
                        if (b && sz)
                        {
                            REMALLOC(auth_conf_cbor, sz);
                            memcpy(auth_conf_cbor, b, (size_t)sz);
                            auth_conf_cbor_len = sz;
                        }
                    }
                    duk_pop(ctx);                               /* stack: [ ... config ] */

                    duk_pop(ctx);                               /* stack: [ ... ] */
                }

                if (auth_is_inline_func)
                {
                    /* function is cached in hidden symbol on main ctx.
                       Copy to all thread contexts during initThread. We store
                       it in funcstash temporarily to use copy_cb_func, then
                       also cache in each thread's hidden symbol. */
                    {
                        DHS *tmp_dhs = new_dhs(ctx, fpos);
                        tmp_dhs->module = MODULE_NONE;
                        tmp_dhs->timeout = dhs->timeout;

                        /* put the function in funcstash at fpos */
                        duk_get_global_string(ctx, DUK_HIDDEN_SYMBOL(AUTH_FUNC_SYM));
                        duk_put_prop_index(ctx, 0, fpos);

                        /* copy bytecode to all thread contexts */
                        copy_cb_func(tmp_dhs, totnthreads);

                        /* now pull the function from each thread's funcstash
                           and store in their hidden symbol */
                        for (i = 0; i < totnthreads; i++)
                        {
                            duk_context *tctx = server_thread[i]->ctx;
                            duk_get_prop_index(tctx, 0, (duk_uarridx_t)fpos);
                            duk_put_global_string(tctx, DUK_HIDDEN_SYMBOL(AUTH_FUNC_SYM));
                        }
                        fpos++;
                        free(tmp_dhs);
                    }
                    fprintf(access_fh, "authMod loaded: inline function (config: %s, %d protected paths)\n",
                            auth_conf_path, auth_num_ppaths);
                }
                else
                {
                    /* save module name for lazy per-thread loading in auth_get_func() */
                    auth_mod_name_cached = strdup(auth_mod_name);

                    /* pre-load on main context to verify the module works */
                    if (!auth_get_func(ctx))
                        RP_THROW(ctx, "server.start: authMod: failed to load '%s'", auth_mod_name);
                    duk_pop(ctx); /* pop the function — it's cached in hidden symbol */

                    fprintf(access_fh, "authMod loaded: %s (config: %s, %d protected paths)\n",
                            auth_mod_name, auth_conf_path, auth_num_ppaths);
                }
                auth_mod_active = 1;
                /* gate websocket upgrades too -- they are decided during
                 * header parsing, before the per-request check runs */
                evhtp_set_ws_auth_cb(rp_ws_auth_cb);
            }
        }
        else
            duk_pop(ctx);

        /* rateLimit */
        if (duk_rp_GPS_icase(ctx, ob_idx, "rateLimit"))
        {
            if (duk_is_object(ctx, -1) && !duk_is_array(ctx, -1))
            {
                int count = 0, j = 0;

                /* count entries */
                duk_enum(ctx, -1, 0);
                while (duk_next(ctx, -1, 0)) { count++; duk_pop(ctx); }
                duk_pop(ctx);

                if (count > 0)
                {
                    REMALLOC(rl_rules, count * sizeof(rl_rule));
                    rl_num_rules = count;

                    duk_enum(ctx, -1, 0);
                    while (duk_next(ctx, -1, 1))
                    {
                        /* key = path, value = {rate, window, key} */
                        rl_rules[j].path = strdup(duk_get_string(ctx, -2));
                        rl_rules[j].pathlen = (int)strlen(rl_rules[j].path);
                        rl_rules[j].rate = 60;
                        rl_rules[j].window = 60;
                        rl_rules[j].key_type = RL_KEY_IP;
                        rl_rules[j].cookie_name = NULL;

                        if (duk_get_prop_string(ctx, -1, "rate"))
                            rl_rules[j].rate = duk_get_int_default(ctx, -1, 60);
                        duk_pop(ctx);

                        if (duk_get_prop_string(ctx, -1, "window"))
                            rl_rules[j].window = duk_get_int_default(ctx, -1, 60);
                        duk_pop(ctx);

                        if (duk_get_prop_string(ctx, -1, "key"))
                        {
                            const char *keystr = duk_get_string(ctx, -1);
                            if (keystr)
                            {
                                if (strcmp(keystr, "fingerprint") == 0)
                                    rl_rules[j].key_type = RL_KEY_FINGERPRINT;
                                else if (strncmp(keystr, "cookie:", 7) == 0)
                                {
                                    rl_rules[j].key_type = RL_KEY_COOKIE;
                                    rl_rules[j].cookie_name = strdup(keystr + 7);
                                }
                                /* else default to "ip" */
                            }
                        }
                        duk_pop(ctx);

                        fprintf(access_fh, "rateLimit: %s (%d/%ds, key=%s%s)\n",
                                rl_rules[j].path,
                                rl_rules[j].rate, rl_rules[j].window,
                                rl_rules[j].key_type == RL_KEY_IP ? "ip" :
                                rl_rules[j].key_type == RL_KEY_FINGERPRINT ? "fingerprint" : "cookie",
                                rl_rules[j].cookie_name ? rl_rules[j].cookie_name : "");

                        duk_pop_2(ctx); /* key and value */
                        j++;
                    }
                    duk_pop(ctx); /* enum */

                    rl_init_locks();
                }
            }
            else
                RP_THROW(ctx, "server.start: rateLimit must be an object");
        }
        duk_pop(ctx);

        /* threadLimit */
        if (duk_rp_GPS_icase(ctx, ob_idx, "threadLimit"))
        {
            if (duk_is_object(ctx, -1) && !duk_is_array(ctx, -1))
            {
                int j, k;

                duk_enum(ctx, -1, 0);
                while (duk_next(ctx, -1, 1))
                {
                    /* key = path, value = N or {threads: N, group: "name"} */
                    const char *path = duk_get_string(ctx, -2);
                    char *group = NULL;
                    int count = 0, setidx = -1;

                    if (duk_is_number(ctx, -1))
                        count = duk_get_int(ctx, -1);
                    else if (duk_is_object(ctx, -1))
                    {
                        if (duk_get_prop_string(ctx, -1, "threads"))
                            count = duk_get_int_default(ctx, -1, 0);
                        duk_pop(ctx);

                        if (duk_get_prop_string(ctx, -1, "group") && duk_is_string(ctx, -1))
                            group = strdup(duk_get_string(ctx, -1));
                        duk_pop(ctx);
                    }

                    if (count < 1)
                        RP_THROW(ctx, "server.start: threadLimit[\"%s\"]: threads must be a number greater than 0", path);

                    if (group)
                    {
                        for (k = 0; k < tl_num_sets; k++)
                        {
                            if (tl_sets[k].group && strcmp(tl_sets[k].group, group) == 0)
                            {
                                setidx = k;
                                if (count > tl_sets[k].count)
                                    tl_sets[k].count = count;
                                free(group);
                                break;
                            }
                        }
                    }

                    if (setidx < 0)
                    {
                        REMALLOC(tl_sets, (tl_num_sets + 1) * sizeof(tl_set));
                        setidx = tl_num_sets++;
                        memset(&tl_sets[setidx], 0, sizeof(tl_set));
                        tl_sets[setidx].group = group;
                        tl_sets[setidx].count = count;
                    }

                    REMALLOC(tl_rules, (tl_num_rules + 1) * sizeof(tl_rule));
                    tl_rules[tl_num_rules].path = strdup(path);
                    tl_rules[tl_num_rules].pathlen = (int)strlen(path);
                    tl_rules[tl_num_rules].setidx = setidx;
                    tl_rules[tl_num_rules].set = NULL;
                    tl_num_rules++;

                    duk_pop_2(ctx); /* key and value */
                }
                duk_pop(ctx); /* enum */

                /* tl_sets is final now; resolve rule -> set pointers */
                for (j = 0; j < tl_num_rules; j++)
                    tl_rules[j].set = &tl_sets[tl_rules[j].setidx];

                tl_assign_threads(totnthreads);

                for (j = 0; j < tl_num_rules; j++)
                {
                    tl_set *s = tl_rules[j].set;
                    char list[512];
                    int pos = 0;

                    for (k = 0; k < s->nthreads && pos < (int)sizeof(list) - 8; k++)
                        pos += snprintf(list + pos, sizeof(list) - pos, "%s%d", k ? "," : "", s->threads[k]);

                    fprintf(access_fh, "threadLimit: %s -> %d thread%s [%s]%s%s%s\n",
                            tl_rules[j].path, s->nthreads, s->nthreads == 1 ? "" : "s", list,
                            s->group ? " group=" : "", s->group ? s->group : "",
                            s->nthreads < s->count ? " (clamped: fewer threads available)" : "");
                }
            }
            else
                RP_THROW(ctx, "server.start: threadLimit must be an object");
        }
        duk_pop(ctx);

        /* endFunc */
        if (duk_rp_GPS_icase(ctx, ob_idx, "endFunc"))
        {
            if ( duk_is_object(ctx,-1) )
            {   /* map to function or module */
                /* copy the function to array at stack pos 0 */
                const char *fname;
                char mod=MODULE_NONE;

                if (duk_is_function(ctx, -1))
                {
                    duk_get_prop_string(ctx, -1, "name");
                    fname = duk_get_string(ctx, -1);
                    duk_pop(ctx);
                    fprintf(access_fh, "mapping endFunc    to function   %-20s ->    function %s()\n", "", fname);
                }
                else if (duk_get_prop_string(ctx,-1, "module") )
                {
                    fname = REQUIRE_STRING(ctx, -1, "endFunc: property 'module' must be a string");
                    duk_pop(ctx);
                    fprintf(access_fh, "mapping endFunc    to function   %-20s ->    module:%s\n", "", fname);
                    mod=MODULE_FILE;
                }
                else
                    RP_THROW(ctx, "server.start: Option for endFunc must be a function or an object to load a module (e.g. {module:'mymodule'}");

                /* copy function into array at pos 0 in stack and into index fpos in array */
                duk_put_prop_index(ctx, 0, fpos);

                dhs_endfunc_template = new_dhs(ctx, fpos);
                dhs_endfunc_template->module=mod;

                dhs_endfunc_template->timeout = dhs->timeout;

                /* copy function to all the heaps/ctxs */

                if(mod)
                {
                    dhs_endfunc_template->module_name=(char*)fname; //this will always be a valid bit of memory reffed on duktape main thread stack
                    for (i=0;i<totnthreads;i++)
                    {
                        copy_mod_func(ctx, server_thread[i]->ctx, fpos);
                        copy_mod_func(ctx, server_thread[i]->wsctx, fpos);
                    }
                }
                else
                    copy_cb_func(dhs_endfunc_template, totnthreads);
                fpos++;
            }
            else if(! (duk_is_boolean(ctx,-1) && !duk_get_boolean(ctx, -1)) && !duk_is_null(ctx, -1) )
                RP_THROW(ctx, "server.start: Option for endFunc must be false, a Function or an Object to load a module (e.g. {module:'mymodule'}");
        }
        // NO POP

        /* directory listing page/function */
        if (duk_rp_GPS_icase(ctx, ob_idx, "directoryFunc"))
        {
            if ( duk_is_object(ctx,-1) || duk_is_boolean(ctx, -1) )
            {   /* map to function or module */
                /* copy the function to array at stack pos 0 */
                const char *fname;
                char mod=MODULE_NONE;

                if(duk_is_boolean(ctx, -1))
                {
                    if(duk_get_boolean(ctx, -1))
                    {
                        duk_compile_string(ctx, DUK_COMPILE_FUNCTION, DIRLISTFUNC);
                        fname="defaultDirlist";
                        fprintf(access_fh, "mapping dir  list  to function   %-20s ->    function %s()\n", "Directory List", fname);
                    }
                    else
                    {
                        duk_pop(ctx);
                        goto dfunc_end;
                    }
                }
                else if (duk_is_function(ctx, -1))
                {
                    duk_get_prop_string(ctx, -1, "name");
                    fname = duk_get_string(ctx, -1);
                    duk_pop(ctx);
                    fprintf(access_fh, "mapping dir  list  to function   %-20s ->    function %s()\n", "Directory List", fname);
                }
                else if (duk_get_prop_string(ctx,-1, "module") )
                {
                    fname = duk_get_string(ctx, -1);
                    duk_pop(ctx);
                    fprintf(access_fh, "mapping dir  list  to function   %-20s ->    module:%s\n", "Directory List", fname);
                    mod=MODULE_FILE;
                }
                else
                    RP_THROW(ctx, "server.start: Option for directoryFunc must be a boolean, a function or an object to load a module (e.g. {module:'mymodule'}");
                /* copy function into array at pos 0 in stack and into index fpos in array */
                /* SO NO NEED TO POP OFF STACK */
                duk_put_prop_index(ctx, 0, fpos);

                dhs_dirlist = new_dhs(ctx, fpos);
                dhs_dirlist->module=mod;
                dhs_dirlist->timeout = dhs->timeout;
                /* copy function to all the heaps/ctxs */
                if(mod)
                {
                    for (i=0;i<totnthreads;i++)
                    {
                        copy_mod_func(ctx, server_thread[i]->ctx, fpos);
                        copy_mod_func(ctx, server_thread[i]->wsctx, fpos);
                    }
                }
                else
                    copy_cb_func(dhs_dirlist, totnthreads);

                fpos++;

            }
            else
                RP_THROW(ctx, "server.start: Option for directoryFunc must be a boolean, a function or an object to load a module (e.g. {module:'mymodule'}");
        }
        dfunc_end:

        if (duk_rp_GPS_icase(ctx, ob_idx, "mapSort"))
        {
            mapsort=REQUIRE_BOOL(ctx, -1, "server.start: parameter mapSort requires a boolean");
        }
        duk_pop(ctx);

        /* Phase 4: map registration. In legacy mode iterates once with
           the top-level map registered against main_htp. In listen mode
           iterates per block, registering listen[b].map against
           listen_htps[b]. The inner code uses target_htp for all
           evhtp_set_*_cb calls; the outer loop swaps it per iteration. */
        evhtp_t *target_htp = htp;
        duk_idx_t listen_arr_idx = -1;
        int map_n_iters = (listen_block_count > 0) ? listen_block_count : 1;
        if (listen_block_count > 0) {
            duk_push_global_stash(ctx);
            duk_get_prop_string(ctx, -1, "rampart_server_listen");
            duk_remove(ctx, -2);  /* drop global stash, leave array on top */
            listen_arr_idx = duk_get_top_index(ctx);
        }
        for (int map_iter = 0; map_iter < map_n_iters; map_iter++)
        {
        int map_found;
        int block_script_timeout_ms = dhs->timeout;  /* default: top-level */
        if (listen_block_count > 0) {
            target_htp = listen_htps[map_iter];
            duk_get_prop_index(ctx, listen_arr_idx, (duk_uarridx_t)map_iter);
            duk_idx_t bidx_local = duk_get_top_index(ctx);
            int t = listen_block_effective_script_timeout_ms_(ctx, ob_idx, bidx_local);
            if (t >= 0)
                block_script_timeout_ms = t;
            duk_get_prop_string(ctx, -1, "map");
            duk_remove(ctx, -2);  /* drop the block, leave map on top */
            map_found = 1;  /* validator already enforced map presence */
        } else {
            map_found = duk_rp_GPS_icase(ctx, ob_idx, "map");
        }
        if (map_found)
        {
            if (duk_is_object(ctx, -1) && !duk_is_function(ctx, -1) && !duk_is_array(ctx, -1))
            {
                int mlen=0,j=0;
                static char *pathtypes[]= { "exact", "glob ", "regex", "dir  " };

                if(mapsort)
                {
                    /* longer == more specific/match first */
                    //duk_push_string(ctx,"function(map) { return Object.keys(map).sort(function(a, b){  return b.length - a.length; }); }");
                    /* priority to exact, regex, path, then by length */
                    duk_push_string(ctx, "function(map){return Object.keys(map).sort(function(a, b){\n\
                                     a=a.replace(/^ws:/, ''); b=b.replace(/^ws:/, '');\n\
                                     var blen=b.length, alen=a.length;\n\
                                     if(a.charAt(0) == '~') alen+=1000; else if(a.charAt(0) == '/') alen+=1000000;\n\
                                     if(b.charAt(0) == '~') blen+=1000; else if(b.charAt(0) == '/') blen+=1000000;\n\
                                     return blen - alen;});}");
                }
                else
                {
                    duk_push_string(ctx, "function(map){return Object.keys(map)}");
                }

                /* FIXME:  Allow \* in filesystem mappings and remove the
                   \ from both
                */
                duk_push_string(ctx,"mapsort");
                duk_compile(ctx,DUK_COMPILE_FUNCTION);
                duk_dup(ctx,-2);
                duk_call(ctx,1);
                /* Object.keys - sorted is on top of stack */
                duk_idx_t mapobj=duk_get_top_index(ctx);
                mlen=(int)duk_get_length(ctx, -1);
                for (j=0; j<mlen; j++)
                {
                    char *path, *fspath, *fs = (char *)NULL, *s = (char *)NULL;
                    int pathlen=0, isobject=0, isfsobject=0;

                    duk_get_prop_index(ctx,mapobj,j);
                    path = (char*)duk_get_string(ctx,-1);
                    duk_get_prop_string(ctx,-3,path);

                    if(duk_is_object(ctx, -1))
                    {
                        isobject=1;
                        if (!duk_is_function(ctx, -1) && duk_has_prop_string(ctx,-1, "path") )
                        {
                            isfsobject=1;
                        }
                    }

                    if (isobject && !isfsobject)
                    { /* map to function or module */
                        /* copy the function to array at stack pos 0 */
                        DHS *cb_dhs;
                        const char *fname;
                        char mod=MODULE_NONE;
                        int cbtype=0;
                        evhtp_callback_t  *req_callback;
                        size_t mlen=strlen(path) + 3;

                        REMALLOC(s, mlen);

                        if(*path == 'w' && *(path+1) =='s' && *(path+2) ==':' &&  *(path+3) =='/')
                        {
                            sprintf(s, "%s", path);
                            if  (*(s + strlen(s) - 1)=='/')
                                cbtype=3;
                        }
                        else if (*path == '~')
                        {
                            cbtype=2;
                            path++;
                            sprintf(s, "%s", path);
                        }
                        else
                        {
                            int k, len=(int)strlen(path);
                            for (k=0; k<len; k++)
                            {
                                if (path[k]=='*' && (k!=0 && path[k-1]!='\\'))
                                {
                                    cbtype=1;
                                    break;
                                }
                            }

                            if (*path != '/' && *path != '*')
                                sprintf(s, "/%s", path);
                            else
                                sprintf(s, "%s", path);

                            if  (!cbtype && *(s + strlen(s) - 1)=='/')
                                cbtype=3;
                        }

                        if (duk_is_function(ctx, -1))
                        {
                            duk_get_prop_string(ctx, -1, "name");
                            fname = duk_get_string(ctx, -1);
                            duk_pop(ctx);
                            /* `new Function(src)` produces a function with
                               name == "anonymous". rampart-server's
                               function-copy machinery cannot replicate such
                               functions into worker threads reliably
                               (fatal "function 'anonymous' not found"
                               when assigned to a top-level var, "big time
                               error" when constructed in a loop). Reject
                               up front with a clear message — modulePath
                               or a named function declaration covers the
                               legitimate use cases. */
                            if (fname && !strcmp(fname, "anonymous"))
                                RP_THROW(ctx, "server.start: map[%s]: function with name 'anonymous' is not supported (looks like `new Function(...)`). Use a named function declaration (function foo(req){...}) or modulePath.", s);
                            fprintf(access_fh, "mapping %s path to function   %-20s ->    function %s()\n", pathtypes[cbtype], s, fname);
                            goto copyfunction;
                        }
                        else
                        {
                            if (duk_get_prop_string(ctx,-1, "module") )
                            {
                                fname = duk_get_string(ctx, -1);
                                fprintf(access_fh, "mapping %s path to function   %-20s ->    module:%s\n", pathtypes[cbtype],s, fname);
                                mod=MODULE_FILE;
                                duk_pop(ctx);
                                /* setting path length allows modules to return Objects with keys/urls
                                   greater than one directory.  Can always be used for modulePath: modules,
                                   but only for non glob/regex paths for module:
                                */
                                if(cbtype == 0 || cbtype == 3)
                                {
                                    if(*s=='w'  && *(s+1)=='s' && *(s+2)==':')
                                    {
                                        char *p=s+3;
                                        while(*p=='/') p++;
                                        pathlen=strlen(p)+1;
                                    }
                                    else
                                        pathlen=strlen(s);
                                }
                                goto copyfunction;

                            }
                            duk_pop(ctx);
                            if (duk_get_prop_string(ctx,-1, "modulePath") )
                            {
                                if( cbtype == 2 || cbtype==1 )
                                    RP_THROW(ctx, "server.start: parameter \"map:modulePath\" -- glob and regex not allowed in module path %s",s);

                                fname = duk_get_string(ctx, -1);
                                /* relative to script path -- but not when it
                                   already names a zip-virtual root (:zip:/...) */
                                if (!RP_IS_ABS_PATH(fname) && strncmp(fname, ":zip:/", 6) != 0)
                                {
                                    int l = strlen(RP_script_path) + strlen(fname) +2;
                                    char np[l];
                                    //printf("scriptpath='%s'\n",RP_script_path);
                                    strcpy(np, RP_script_path);
                                    strcat(np,"/");
                                    strcat(np,fname);
                                    duk_pop(ctx);
                                    duk_push_string(ctx, np);
                                    duk_put_prop_string(ctx, -2, "modulePath");
                                    duk_get_prop_string(ctx,-1, "modulePath");
                                    fname = duk_get_string(ctx, -1);
                                    //printf("should be '%s' at %d\n",np,fpos);
                                    //prettyprintstack(ctx);
                                }

                                /* must end with '/' */
                                if (fname[strlen(fname)-1] !='/')
                                {
                                    duk_push_string(ctx, "/");
                                    duk_concat(ctx, 2);
                                    duk_put_prop_string(ctx, -2, "modulePath");
                                    duk_get_prop_string(ctx,-1, "modulePath");
                                    fname = duk_get_string(ctx, -1);
                                    //printf("should be '%s' at %d\n",np,fpos);
                                    //prettyprintstack(ctx);
                                }

                                //path should also end in '/'
                                if( s[strlen(s)-1] != '/' )
                                    strcat(s,"/");

                                fprintf(access_fh, "mapping %s path to mod folder %-20s ->    module path:%s\n", pathtypes[cbtype], s, fname);
                                mod=MODULE_PATH;
                                duk_pop(ctx);

                                if(*s=='w'  && *(s+1)=='s' && *(s+2)==':')
                                {
                                    char *p=s+3;
                                    while(*p=='/') p++;
                                    pathlen=strlen(p)+1;
                                }
                                else
                                    pathlen=strlen(s);

                                goto copyfunction;
                            }
                            duk_pop(ctx);

                            /* check for proxy configuration */
                            if (duk_get_prop_string(ctx, -1, "proxy"))
                            {
                                const char *proxy_url = REQUIRE_STRING(ctx, -1,
                                    "server.start: map '%s' - 'proxy' must be a String (URL)", path);
                                PROXY_CONF *pconf = NULL;
                                char *purl, *phost, *ppath, *punix = NULL;
                                int pssl = 0;
                                uint16_t pport = 80;

                                /* parse the proxy URL: http(s)://host:port/path, or
                                   for a unix socket [http(s)://]unix:/socket/path[:/path] */
                                purl = strdup(proxy_url);
                                phost = purl;

                                if (!strncmp(phost, "unix:", 5))
                                    ;                       /* plain http over the socket */
                                else if (!strncmp(phost, "https://", 8))
                                {
                                    pssl = 1;
                                    phost += 8;
                                    pport = 443;
                                }
                                else if (!strncmp(phost, "http://", 7))
                                {
                                    phost += 7;
                                    pport = 80;
                                }
                                else
                                {
                                    free(purl);
                                    duk_pop(ctx);
                                    RP_THROW(ctx, "server.start: map '%s' - proxy URL must start with http://, https:// or unix:/", path);
                                }

                                if (!strncmp(phost, "unix:", 5))
                                {
#ifdef _WIN32
                                    free(purl);
                                    RP_THROW(ctx, "server.start: map '%s' - proxy to a unix socket is not available on Windows", path);
#else
                                    struct sockaddr_un sun;

                                    punix = phost + 5;
                                    /* the upstream path follows the socket's, after a colon */
                                    ppath = strchr(punix, ':');
                                    if (ppath)
                                    {
                                        *ppath++ = '\0';
                                        if (*ppath == '/')
                                            ppath++;
                                    }
                                    if (*punix != '/' || strlen(punix) >= sizeof(sun.sun_path))
                                    {
                                        size_t max = sizeof(sun.sun_path) - 1;
                                        free(purl);
                                        RP_THROW(ctx, "server.start: map '%s' - proxy to a unix socket needs an absolute path of at most %d bytes, as in \"unix:/path/to/socket\"",
                                                 path, (int)max);
                                    }
                                    phost = "localhost";
#endif
                                }
                                else
                                {
                                /* find path portion */
                                ppath = strchr(phost, '/');
                                if (ppath)
                                {
                                    *ppath = '\0';
                                    ppath++; /* now points past the '/' */
                                }
                                }

                                /* check for port in host */
                                if (!punix)
                                {
                                    char *colon = strchr(phost, ':');
                                    if (colon)
                                    {
                                        *colon = '\0';
                                        pport = (uint16_t)atoi(colon + 1);
                                    }
                                }

                                REMALLOC(pconf, sizeof(PROXY_CONF));
                                memset(pconf, 0, sizeof(PROXY_CONF));
                                pconf->upstream_host = strdup(phost);
                                if (punix)
                                    pconf->upstream_unix = strdup(punix);
                                pconf->upstream_port = pport;
                                pconf->use_ssl = pssl;

                                /* upstream path: rebuild with leading '/' */
                                if (ppath && *ppath)
                                {
                                    REMALLOC(pconf->upstream_path, strlen(ppath) + 2);
                                    sprintf(pconf->upstream_path, "/%s", ppath);
                                }
                                else
                                    pconf->upstream_path = strdup("/");

                                free(purl);
                                duk_pop(ctx); /* pop proxy string */

                                /* local path */
                                if (*path != '/')
                                {
                                    REMALLOC(pconf->local_path, strlen(path) + 2);
                                    sprintf(pconf->local_path, "/%s", path);
                                }
                                else
                                    pconf->local_path = strdup(path);
                                pconf->local_path_len = (int)strlen(pconf->local_path);

                                /* optional headers */
                                if (duk_get_prop_string(ctx, -1, "headers"))
                                {
                                    if (duk_is_object(ctx, -1) && !duk_is_array(ctx, -1))
                                    {
                                        int nhdrs = 0;
                                        duk_enum(ctx, -1, DUK_ENUM_OWN_PROPERTIES_ONLY);
                                        while (duk_next(ctx, -1, 1)) { nhdrs++; duk_pop_2(ctx); }
                                        duk_pop(ctx); /* pop enum */

                                        /* nhdrs is the most either list can need */
                                        REMALLOC(pconf->hkeys, sizeof(char*) * (nhdrs + 1));
                                        REMALLOC(pconf->hvals, sizeof(char*) * (nhdrs + 1));
                                        REMALLOC(pconf->drop,  sizeof(char*) * (nhdrs + 1));

                                        nhdrs = 0;
                                        duk_enum(ctx, -1, DUK_ENUM_OWN_PROPERTIES_ONLY);
                                        while (duk_next(ctx, -1, 1))
                                        {
                                            /* null or false: the client's header is not forwarded */
                                            if (duk_is_null(ctx, -1) || (duk_is_boolean(ctx, -1) && !duk_get_boolean(ctx, -1)))
                                                pconf->drop[pconf->ndrop++] = strdup(duk_get_string(ctx, -2));
                                            else
                                            {
                                                pconf->hkeys[nhdrs] = strdup(duk_get_string(ctx, -2));
                                                pconf->hvals[nhdrs] = strdup(duk_safe_to_string(ctx, -1));
                                                nhdrs++;
                                            }
                                            duk_pop_2(ctx);
                                        }
                                        duk_pop(ctx); /* pop enum */
                                        pconf->nheaders = nhdrs;
                                    }
                                }
                                duk_pop(ctx); /* pop headers (or undefined) */

                                /* optional dropCookies: names of cookies the upstream
                                   is neither sent nor allowed to set */
                                if (duk_get_prop_string(ctx, -1, "dropCookies"))
                                {
                                    duk_uarridx_t ci, cn;

                                    if (duk_is_string(ctx, -1))
                                    {
                                        duk_push_array(ctx);
                                        duk_pull(ctx, -2);
                                        duk_put_prop_index(ctx, -2, 0);
                                    }
                                    if (!duk_is_array(ctx, -1))
                                        RP_THROW(ctx, "server.start: map '%s' - 'dropCookies' must be a String or an Array of Strings (cookie names)", path);
                                    cn = (duk_uarridx_t)duk_get_length(ctx, -1);
                                    REMALLOC(pconf->dropcookies, sizeof(char*) * (cn + 1));
                                    for (ci = 0; ci < cn; ci++)
                                    {
                                        duk_get_prop_index(ctx, -1, ci);
                                        if (!duk_is_string(ctx, -1) || !duk_get_length(ctx, -1))
                                            RP_THROW(ctx, "server.start: map '%s' - 'dropCookies' must be a String or an Array of Strings (cookie names)", path);
                                        pconf->dropcookies[pconf->ndropcookies++] = strdup(duk_get_string(ctx, -1));
                                        duk_pop(ctx);
                                    }
                                }
                                duk_pop(ctx);

                                /* optional timeout */
                                if (duk_get_prop_string(ctx, -1, "timeout"))
                                    pconf->timeout_secs = (int)duk_get_number_default(ctx, -1, 0);
                                duk_pop(ctx);

                                /* optional insecure (skip SSL certificate verification) */
                                if (duk_get_prop_string(ctx, -1, "insecure"))
                                    pconf->insecure = duk_to_boolean(ctx, -1);
                                duk_pop(ctx);

#ifndef EVHTP_DISABLE_SSL
                                /* create SSL context for upstream HTTPS */
                                if (pconf->use_ssl)
                                {
                                    pconf->ssl_ctx = SSL_CTX_new(TLS_client_method());
                                    if (pconf->ssl_ctx)
                                    {
                                        if (pconf->insecure)
                                        {
                                            SSL_CTX_set_verify(pconf->ssl_ctx, SSL_VERIFY_NONE, NULL);
                                        }
                                        else
                                        {
                                            /* use the same CA bundle as rampart-curl and rampart-net */
                                            if (rp_ca_bundle && *rp_ca_bundle)
                                                SSL_CTX_load_verify_locations(pconf->ssl_ctx, rp_ca_bundle, NULL);
                                            else
                                                SSL_CTX_set_default_verify_paths(pconf->ssl_ctx);
                                            SSL_CTX_set_verify(pconf->ssl_ctx, SSL_VERIFY_PEER, NULL);
                                        }
                                    }
                                }
#endif
                                if (pconf->upstream_unix)
                                    fprintf(access_fh, "mapping %s path to proxy     %-20s ->    %sunix:%s:%s\n",
                                        pathtypes[cbtype], s,
                                        pssl ? "https://" : "http://",
                                        pconf->upstream_unix, pconf->upstream_path);
                                else
                                fprintf(access_fh, "mapping %s path to proxy     %-20s ->    %s%s:%d%s\n",
                                    pathtypes[cbtype], s,
                                    pssl ? "https://" : "http://",
                                    pconf->upstream_host, pconf->upstream_port,
                                    pconf->upstream_path);

                                /* register with evhtp using proxy_callback */
                                if (cbtype == 2)
                                    evhtp_set_regex_cb(target_htp, s, proxy_callback, pconf);
                                else if (cbtype == 1)
                                    evhtp_set_glob_cb(target_htp, s, proxy_callback, pconf);
                                else if (cbtype == 3)
                                    evhtp_set_cb(target_htp, s, proxy_callback, pconf);
                                else
                                    evhtp_set_exact_cb(target_htp, s, proxy_callback, pconf);

                                n_proxy_confs++;
                                add_exit_func(simplefree, pconf);

                                free(s);
                                duk_pop_2(ctx);  /* pop map value object and key string */
                                continue; /* next map entry - skip copyfunction */
                            }
                            duk_pop(ctx);

                            RP_THROW(ctx, "server.start - map '%s' - Object must contain a key named 'module', 'modulePath', 'proxy' or 'path'", path);
                        }

                        duk_push_error_object(ctx, DUK_ERR_ERROR, "server.start: parameter \"map\" -- Option for path %s must be a function or an object to load a module (e.g. {module:'mymodule'}",s);
                        free(s);
                        (void)duk_throw(ctx);

                        copyfunction:
                        /* copy function into array at pos 0 in stack and into index fpos in array */
                        duk_put_prop_index(ctx,0,fpos);
                        cb_dhs = new_dhs(ctx, fpos);
                        add_exit_func(simplefree, cb_dhs);
                        cb_dhs->module=mod;
                        cb_dhs->pathlen=pathlen;
                        cb_dhs->timeout = block_script_timeout_ms;
                        /* copy function to all the heaps/ctxs */
                        if(mod)
                        {
                            for (i=0;i<totnthreads;i++)
                            {
                                copy_mod_func(ctx, server_thread[i]->ctx, fpos);
                                copy_mod_func(ctx, server_thread[i]->wsctx, fpos);
                            }
                        }
                        else
                            copy_cb_func(cb_dhs, totnthreads);

                        fpos++;
                        /* register callback with evhtp using the callback dhs struct */
                        if(cbtype==2)
                        {
                            req_callback =evhtp_set_regex_cb(target_htp, s, http_callback, cb_dhs);
                            if(!req_callback)
                                RP_THROW(ctx, "server.start - parameter \"map\": Bad regular expression");
                        }
                        else if (cbtype==1)
                            evhtp_set_glob_cb(target_htp, s, http_callback, cb_dhs);
                        else if (cbtype==3)
                            evhtp_set_cb(target_htp, s, http_callback, cb_dhs);
                        else
                        {
                            size_t slen = strlen(s);
                            //printf("setting exact path %s %d\n",s, cb_dhs->module);
                            evhtp_set_exact_cb(target_htp, s, http_callback, cb_dhs);

                            // if '*/index.html', then map '/' as well
                            if(slen > 10 && !strcmp ( s + (slen - 11), "/index.html") )
                            {
                                s[slen - 10] = '\0';
                                evhtp_set_exact_cb(target_htp, s, http_callback, cb_dhs);
                            }
                        }
                        free(s);
                        duk_pop(ctx);
                    }
                    else
                    /*TODO: duk_is_object and get some config options
                            for each mapped http path                   */
                    { /* map to filesystem */
                        DHMAP *map = NULL;
                        mode_t mode;
                        struct stat sb;
                        int j, len=(int)strlen(path);

                        for (j=0; j<len; j++)
                        {
                            if (path[j]=='*' && (j!=0 && path[j-1]!='\\'))
                            {
                                RP_THROW(ctx, "server.start: parameter \"map\" -- system path \"%s\" name cannot contain glob \"*\"", path);
                            }
                        }

                        REMALLOC(map, sizeof(DHMAP));
                        n_dhmaps++;
                        REMALLOC(all_dhmaps, n_dhmaps * sizeof(DHMAP*));
                        all_dhmaps[n_dhmaps-1] = map;
                        REMALLOC(s, strlen(path) + 4);

                        if (*path != '/')
                            sprintf(s, "/%s", path);
                        else
                            sprintf(s, "%s", path);

                        /* we need the libevhtp library to match /path as well as /path/
                           We'll take care of the redirect in fileserver()
                        */
                        if(s[strlen(s)-1] == '/')
                            s[strlen(s)-1] = '\0';

                        map->key = s;
                        map->dhs = dhs;
                        map->nheaders=0;
                        map->hkeys=NULL;
                        map->hvals=NULL;

                        if(cache_control)
                        {
                            map->nheaders=1;
                            REMALLOC(map->hkeys, sizeof(char*) *1 );
                            REMALLOC(map->hvals, sizeof(char*) *1 );
                            map->hkeys[0]="Cache-Control";
                            map->hvals[0]=(char *)cache_control;
                        }

                        if(isfsobject)
                        {
                            duk_get_prop_string(ctx, -1, "path");
                            fspath = (char *)REQUIRE_UTF8(ctx, -1, "server.start: map '%s'- 'path' must be a String", path);
                            duk_pop(ctx);
                            if(duk_get_prop_string(ctx, -1, "headers")){
                                int len=0, ix;
                                REQUIRE_OBJECT(ctx, -1, "server.start: map '%s'- 'headers' must be an Object", path);
                                duk_enum(ctx,-1,DUK_ENUM_OWN_PROPERTIES_ONLY);
                                while (duk_next(ctx, -1, 1))
                                {
                                    if( cache_control && !strcasecmp(duk_get_string(ctx, -2), "cache-control") )
                                        map->nheaders=0; // overwrite the default cache-control
                                    len++;
                                    if (duk_is_array(ctx, -1))
                                    {
                                        len += (int)duk_get_length(ctx, -1) - 1;
                                    }
                                    duk_pop_2(ctx);
                                }
                                duk_pop(ctx);

                                ix=map->nheaders;
                                map->nheaders+=len;
                                REMALLOC(map->hkeys, sizeof(char*) * map->nheaders );
                                REMALLOC(map->hvals, sizeof(char*) * map->nheaders );
                                /* now do again, inserting values */
                                duk_enum(ctx,-1,DUK_ENUM_OWN_PROPERTIES_ONLY);
                                while (duk_next(ctx, -1, 1))
                                {
                                    if(!duk_is_array(ctx, -1))
                                    {
                                        map->hkeys[ix] = (char*) duk_get_string(ctx, -2);
                                        if(duk_is_string(ctx, -1))
                                            map->hvals[ix] = (char*) duk_get_string(ctx, -1);
                                        else
                                        {
                                            map->hvals[ix] = (char*) duk_json_encode(ctx, -1);
                                            /* save it so duktape doesn't free it */
                                            duk_dup(ctx, -1);
                                            duk_put_prop_string(ctx, -5, map->hkeys[ix]);
                                        }
                                        ix++;
                                    }
                                    else
                                    {
                                        duk_uarridx_t aidx=0,
                                            len = (duk_uarridx_t) duk_get_length(ctx, -1);

                                        for (;aidx<len;aidx++)
                                        {
                                            map->hkeys[ix] = (char*) duk_get_string(ctx, -2);
                                            duk_get_prop_index(ctx, -1, aidx);
                                            if (duk_is_string(ctx, -1))
                                            {
                                                map->hvals[ix] = (char*) duk_get_string(ctx, -1);
                                                duk_pop(ctx);
                                            }
                                            else
                                            {
                                                map->hvals[ix] = (char*) duk_json_encode(ctx, -1);
                                                /* save it so duktape doesn't free it */
                                                duk_put_prop_index(ctx, -2, aidx);
                                            }
                                            ix++;
                                        }
                                    }
                                    duk_pop_2(ctx);
                                }
                                duk_pop(ctx);
                            }
                            duk_pop(ctx);
                        }
                        else
                        {
                            fspath = (char *)REQUIRE_UTF8(ctx, -1, "server.start: map '%s'- value must be a String, Object, Function", path);
                        }

                        /* :zip:/ roots are virtual; skip stat & directory check. */
                        if (rp_has_zip_payload == 1 && strncmp(fspath, ":zip:/", 6) == 0)
                        {
                            /* nothing to validate -- entries are looked up at request time */
                        }
                        else
                        {
                            if (stat(fspath, &sb) == -1)
                            {
                                RP_THROW(ctx, "server.start: parameter \"map\" -- Couldn't find fileserver path '%s'",fspath);
                            }
                            mode = sb.st_mode & S_IFMT;

                            if (mode != S_IFDIR)
                                RP_THROW(ctx, "server.start: parameter \"map\" -- Fileserver path '%s' requires a directory",fspath);
                        }

                        REMALLOC(fs, strlen(fspath) + 2);

                        if (*(fspath + strlen(fspath) - 1) != '/')
                        {
                            sprintf(fs, "%s/", fspath);
                        }
                        else
                            sprintf(fs, "%s", fspath);

                        map->val = fs;

                        if(!*s)
                        {
                            fprintf(access_fh, "mapping filesystem folder        %-20s ->    %s\n", "/", fs);
                            evhtp_set_cb(target_htp, "/", fileserver, map);
                        }
                        else
                        {
                            fprintf(access_fh, "mapping filesystem folder        %-20s ->    %s\n", s, fs);
                            evhtp_set_cb(target_htp, s, fileserver, map);
                        }
                        duk_pop_2(ctx);
                    }
                }
            }
            else
                RP_THROW(ctx, "server.start: value of parameter \"map\" requires an object");
        }
        else if (listen_block_count == 0)
            RP_THROW(ctx, "server.start: No \"map\" object provided, nothing to do");
        duk_pop(ctx);  /* pop map */
        }  /* end outer map_iter for-loop */
        if (listen_block_count > 0) {
            duk_pop(ctx);  /* listen array */
        }
    }
    duk_pop(ctx);

    /* if proxy routes were configured, add extra proxy-only thread(s) */
    js_thread_count = totnthreads;
    if (n_proxy_confs > 0)
    {
        proxy_extra_threads = 1;  /* one extra thread is sufficient */
        totnthreads += proxy_extra_threads;
        nthr = totnthreads;

        REMALLOC(server_thread, totnthreads * sizeof(RPTHR*));

        for (i = js_thread_count; i < totnthreads; i++)
        {
            RPTHR *pthr;
            CALLOC(pthr, sizeof(RPTHR));
            pthr->ctx = NULL;
            pthr->wsctx = NULL;
            pthr->htctx = NULL;
            pthr->base = NULL;
            pthr->dnsbase = NULL;
            pthr->index = 0;  /* not in rpthread[] */
            server_thread[i] = pthr;
        }

        fprintf(access_fh, "HTTP server - adding %d proxy thread(s), total %d threads\n",
            proxy_extra_threads, totnthreads);
    }

    /* Phase 3b: skip the legacy single-htp SSL init when listen mode is
       active — per-block SSL init runs later in the construction loop
       and may install different certs on different htps. */
    if (rp_using_ssl && listen_block_count == 0)
    {
        int filecount = 0;

        /* TLS files stay disk-only: shipping private keys in a redistributable
           bundle is a bad idea, and h2o/OpenSSL load these by path internally
           so faking validation through :zip: would just defer the failure.
           cert/key may instead be in memory (cert_buf/key_buf) -- from the
           sslCert/sslKey options or pre-read as root before the drop -- in
           which case evhtp validates them at load and there is no file to
           open here (which post-drop we could not read anyway). */
        if (ssl_config->cert_buf)
            filecount++;
        else if (ssl_config->pemfile)
        {
            filecount++;
            if (stat(ssl_config->pemfile, &f_stat) != 0)
                RP_THROW(ctx, "server.start: Cannot load SSL cert '%s' (%s)", ssl_config->pemfile, strerror(errno));
            else
            {
                FILE* file = fopen(ssl_config->pemfile,"r");
                X509* x509 = PEM_read_X509(file, NULL, NULL, NULL);
                unsigned long err = ERR_get_error();

                if(x509)
                    X509_free(x509);
                if(err)
                {
                    char tbuf[256];
                    ERR_error_string(err,tbuf);
                    RP_THROW(ctx,"Invalid sslcertfile: %s",tbuf);
                }
            }
        }

        if (ssl_config->key_buf)
            filecount++;
        else if (ssl_config->privfile)
        {
            filecount++;
            if (stat(ssl_config->privfile, &f_stat) != 0)
                RP_THROW(ctx, "server.start: Cannot load SSL key '%s' (%s)", ssl_config->privfile, strerror(errno));
            else
            {
                FILE* file = fopen(ssl_config->privfile,"r");
                EVP_PKEY* pkey = PEM_read_PrivateKey(file, NULL, NULL, NULL);
                unsigned long err = ERR_get_error();

                if(pkey)
                    EVP_PKEY_free(pkey);
                if(err)
                {
                    char tbuf[256];
                    ERR_error_string(err,tbuf);
                    RP_THROW(ctx, "Invalid sslkeyfile: %s", tbuf);
                }
            }
        }

        if (ssl_config->cafile)
        {
            if (stat(ssl_config->cafile, &f_stat) != 0)
                RP_THROW(ctx, "server.start: Cannot load SSL CA File '%s' (%s)", ssl_config->cafile, strerror(errno));
        }
        if (filecount < 2)
            RP_THROW(ctx, "server.start: Minimally ssl must be configured with, e.g. -\n"
                                  "{\n\t\"secure\":true,\n\t\"sslkeyfile\": \"/path/to/privkey.pem\","
                                  "\n\t\"sslcertfile\":\"/path/to/fullchain.pem\"\n}");
        fprintf(access_fh, "Initializing ssl/tls\n");
        {
            unsigned long err=0;
            if (evhtp_ssl_init(htp, ssl_config) == -1)
                RP_THROW(ctx, "server.start: error setting up ssl/tls server");
            err = ERR_get_error();
            if(err)
            {
                char tbuf[256];
                ERR_error_string(err,tbuf);
                RP_THROW(ctx, "Ssl failed. Error message: %s\n",tbuf);
            }
        }
        if (duk_rp_GPS_icase(ctx, ob_idx, "sslMinVersion"))
        {
            const char *sslver=REQUIRE_STRING(ctx, -1, "server.start: parameter \"sslMinVersion\" requires a string (ssl3|tls1|tls1.1|tls1.2)");
            if (!strcmp("tls1.2",sslver))
                SSL_CTX_set_min_proto_version(htp->ssl_ctx, TLS1_2_VERSION);
            else if (!strcmp("tls1.1",sslver))
                SSL_CTX_set_min_proto_version(htp->ssl_ctx, TLS1_1_VERSION);
            else if (!strcmp("tls1.0",sslver))
                SSL_CTX_set_min_proto_version(htp->ssl_ctx, TLS1_VERSION);
            else if (!strcmp("tls1",sslver))
                SSL_CTX_set_min_proto_version(htp->ssl_ctx, TLS1_VERSION);
            else if (!strcmp("ssl3",sslver))
                SSL_CTX_set_min_proto_version(htp->ssl_ctx, SSL3_VERSION);
            else
                RP_THROW(ctx, "server.start: parameter \"sslMinVersion\" must be ssl3, tls1, tls1.1 or tls1.2");
        }
        else
            SSL_CTX_set_min_proto_version(htp->ssl_ctx, TLS1_2_VERSION);
        duk_pop(ctx);

        scheme="https://";
    }
    else
        free(ssl_config);

    if (listen_block_count == 0)
    {
        if (duk_rp_GPS_icase(ctx, ob_idx, "bind"))
        {
            if ( duk_is_string(ctx, -1) )
            {
                getipport(duk_get_string(ctx,-1));
                if (!(ip_addr = bind_sock_port(htp, ipany, port, SOCKBACKLOG)))
                    RP_THROW(ctx, "server.start: could not bind to %s", BINDDESC(ipany, port));
                free(ip_addr);
                ip_addr=NULL;
            }
            else if ( duk_is_array(ctx, -1) )
            {
                int n=duk_get_length(ctx, -1);
                for (i=0;i<n;i++)
                {
                    if(duk_get_prop_index(ctx,-1,(duk_uarridx_t)i))
                    {
                        getipport(duk_get_string(ctx,-1));
                        if (!(ip_addr = bind_sock_port(htp, ipany, port, SOCKBACKLOG)))
                            RP_THROW(ctx, "server.start: could not bind to %s", BINDDESC(ipany, port));
                        free(ip_addr);
                        ip_addr=NULL;
                    }
                    duk_pop(ctx);
                }
            }
            else
                RP_THROW(ctx,"server.start() - option bind requires a string or array of strings");
        }
        else
        {
            if (!(ip_addr = bind_sock_port(htp, ipv4, port, SOCKBACKLOG)))
                RP_THROW(ctx, "server.start: could not bind to %s port %d", ipv4, port);
            if (!(ip_addr = bind_sock_port(htp, ipv6, port, SOCKBACKLOG)))
                RP_THROW(ctx, "server.start: could not bind to %s, %d", ipv6, port);
        }
        duk_pop(ctx);
    }
    /* Phase 3b: duk_remove(ctx, ob_idx) deferred until after the
       listen construction loop, since per-block SSL init needs to read
       top-level sslKeyFile/sslCertFile/secure as inheritable defaults. */

    if(ctimeout.tv_sec != RP_TIME_T_FOREVER)
        evhtp_set_timeouts(htp, &ctimeout, &ctimeout);
    else
        evhtp_set_timeouts(htp, NULL, NULL);

    evhtp_set_pre_accept_cb(htp, pre_accept_callback, NULL);

    /* Phase 3/4 listen-mode pre-pool finalisation. main_htp (= listen_htps[0])
       and listen_htps[1..N-1] were created earlier (before map block) so
       Phase 4 map registration could target each. They had only evhtp_new +
       set_max_keepalive_requests + set_max_body_size. Now finish per-htp
       setup (timeouts, pre_accept_cb, binds) BEFORE the thread pool starts —
       binding low ports requires CAP_NET_BIND_SERVICE, and Linux glibc's
       setresuid in initThread broadcasts the privilege drop process-wide.
       The pool attach (evhtp_use_existing_threads) is deferred to the
       post-pool fixup below. */
    if (listen_block_count > 0) {
        duk_push_global_stash(ctx);
        duk_get_prop_string(ctx, -1, "rampart_server_listen");
        duk_remove(ctx, -2);  /* drop global stash, leave array on top */
        duk_idx_t listen_idx = duk_get_top_index(ctx);

        for (int b = 0; b < listen_block_count; b++) {
            evhtp_t *h = listen_htps[b];

            /* Per-block connectTimeout override (block-local or top-level
               fallback). Applies to all htps including main_htp — calling
               evhtp_set_timeouts twice on main_htp is harmless. */
            duk_get_prop_index(ctx, listen_idx, (duk_uarridx_t)b);
            duk_idx_t bidx = duk_get_top_index(ctx);
            double to = listen_block_effective_connect_timeout_(ctx, ob_idx, bidx);
            duk_pop(ctx); /* pop block */
            if (to >= 0.0) {
                struct timeval block_to;
                block_to.tv_sec  = (time_t)to;
                block_to.tv_usec = (suseconds_t)(1000000.0 * (to - (double)block_to.tv_sec));
                evhtp_set_timeouts(h, &block_to, &block_to);
            } else if (b > 0) {
                /* No per-block override + non-main htp: inherit the global
                   ctimeout that legacy lines just above already applied to
                   main_htp. */
                if (ctimeout.tv_sec != RP_TIME_T_FOREVER)
                    evhtp_set_timeouts(h, &ctimeout, &ctimeout);
                else
                    evhtp_set_timeouts(h, NULL, NULL);
            }

            if (b > 0)
                evhtp_set_pre_accept_cb(h, pre_accept_callback, NULL);
            listen_bind_block_to_htp_(ctx, h, listen_idx, b);
            fprintf(access_fh, "HTTP server - listen[%d] -> %s\n", b,
                (b == 0) ? "main_htp" : "borrowed thread pool from main_htp");
        }
        duk_pop(ctx); /* listen array */
        /* listen_htps free deferred to post-pool fixup */
    }

    /* httpRedirect: auxiliary plain-HTTP listener that 301s to https.
       Setup + bind happens BEFORE evhtp_use_threads_wexit so we still
       have CAP_NET_BIND_SERVICE for low ports (port 80 is the common
       case). Pool attach is deferred to the post-pool fixup. */
    if (http_redirect_port) {
        /* Determine the https target port. In bind: mode, `port` is the
           last parsed bind port. In listen mode we need the first secure
           block's port. */
        if (http_redirect_target == 0) {
            if (listen_block_count > 0) {
                duk_push_global_stash(ctx);
                duk_get_prop_string(ctx, -1, "rampart_server_listen");
                duk_remove(ctx, -2);
                duk_idx_t larr = duk_get_top_index(ctx);
                for (int b = 0; b < listen_block_count; b++) {
                    duk_get_prop_index(ctx, larr, (duk_uarridx_t)b);
                    duk_idx_t bidx = duk_get_top_index(ctx);
                    if (listen_block_effective_secure_(ctx, ob_idx, bidx)) {
                        /* first secure block: grab the first bind's port */
                        duk_get_prop_string(ctx, bidx, "bind");
                        const char *bind_str = NULL;
                        if (duk_is_string(ctx, -1)) {
                            bind_str = duk_get_string(ctx, -1);
                        } else if (duk_is_array(ctx, -1)) {
                            duk_get_prop_index(ctx, -1, 0);
                            bind_str = duk_get_string(ctx, -1);
                            duk_pop(ctx);
                        }
                        if (bind_str) {
                            getipport(bind_str);
                            http_redirect_target = port;
                        }
                        duk_pop(ctx); /* bind */
                        duk_pop(ctx); /* block */
                        break;
                    }
                    duk_pop(ctx); /* block */
                }
                duk_pop(ctx); /* listen array */
            } else {
                http_redirect_target = port;  /* legacy bind: port */
            }
        }

        if (!rp_using_ssl && listen_block_count == 0)
            RP_THROW(ctx, "server.start: httpRedirect requires secure:true (or a secure listen block)");
        if (http_redirect_target == 0)
            RP_THROW(ctx, "server.start: httpRedirect requires at least one secure listener to point at");
        if (http_redirect_target == http_redirect_port)
            RP_THROW(ctx, "server.start: httpRedirect port (%u) must differ from the https target port", (unsigned)http_redirect_port);

        rhtp = evhtp_new(mainthr->base, NULL);
        if (!rhtp)
            RP_THROW(ctx, "server.start: httpRedirect: evhtp_new failed");
        rhtp->flags |= EVHTP_FLAG_ENABLE_NODELAY;
        evhtp_set_max_keepalive_requests(rhtp, 128);
        evhtp_set_max_body_size(rhtp, max_body_size);
        if (ctimeout.tv_sec != RP_TIME_T_FOREVER)
            evhtp_set_timeouts(rhtp, &ctimeout, &ctimeout);
        evhtp_set_pre_accept_cb(rhtp, pre_accept_callback, NULL);

        /* passthrough paths: register fileserver callbacks for each
           URL prefix BEFORE the catch-all gencb. evhtp tries explicit
           callbacks first; anything not matched falls through to the
           gencb (the 301 handler).
           DHMAP fields mirror the legacy map-block fileserver setup:
           map->key holds the URL prefix WITHOUT trailing slash;
           map->val holds the filesystem dir WITH trailing slash;
           map->dhs/nheaders/hkeys/hvals are set so fileserver's
           header-injection loop sees a valid (empty) header set. */
        for (int i = 0; i < http_redirect_n_pt; i++) {
            const char *raw_dir = http_redirect_pt_dirs[i];
            size_t dlen = strlen(raw_dir);  /* fs path was validated at parse time */
            /* normalise fs path to end with '/' (REMALLOC pattern
               requires the pointer to start NULL). */
            char *fs_norm = NULL;
            REMALLOC(fs_norm, dlen + 2);
            strcpy(fs_norm, raw_dir);
            if (fs_norm[dlen - 1] != '/') {
                fs_norm[dlen]     = '/';
                fs_norm[dlen + 1] = '\0';
            }
            /* URL prefix without trailing slash (libevhtp's prefix
               matching handles both /foo and /foo/ that way). */
            const char *raw_url = http_redirect_pt_paths[i];
            size_t ulen = strlen(raw_url);
            char *url_key = NULL;
            REMALLOC(url_key, ulen + 1);
            strcpy(url_key, raw_url);
            if (ulen > 1 && url_key[ulen - 1] == '/')
                url_key[ulen - 1] = '\0';

            DHMAP *pmap = NULL;
            REMALLOC(pmap, sizeof(DHMAP));
            memset(pmap, 0, sizeof(*pmap));
            pmap->key      = url_key;
            pmap->val      = fs_norm;
            pmap->dhs      = dhs;
            pmap->nheaders = 0;
            pmap->hkeys    = NULL;
            pmap->hvals    = NULL;
            evhtp_set_cb(rhtp, url_key, fileserver, pmap);
            fprintf(access_fh, "httpRedirect passthrough: %s -> %s\n",
                url_key, fs_norm);
        }

        evhtp_set_gencb(rhtp, http_redirect_cb,
            (void *)(uintptr_t)http_redirect_target);

        char *ip_addr2 = NULL;
        if (http_redirect_bind_ip) {
            if (!(ip_addr2 = bind_sock_port(rhtp, http_redirect_bind_ip,
                                            http_redirect_port, SOCKBACKLOG)))
                RP_THROW(ctx, "server.start: httpRedirect: could not bind to %s port %u",
                    http_redirect_bind_ip, (unsigned)http_redirect_port);
            free(ip_addr2);
        } else {
            /* number form: bind on all interfaces (v4 + v6). The
               legacy ipv4/ipv6 defaults are 127.0.0.1/::1, which is
               wrong for a redirect listener — the whole point is
               that the public can reach it. */
            if (!(ip_addr2 = bind_sock_port(rhtp, "0.0.0.0", http_redirect_port, SOCKBACKLOG)))
                RP_THROW(ctx, "server.start: httpRedirect: could not bind to %s port %u",
                    "0.0.0.0", (unsigned)http_redirect_port);
            free(ip_addr2);
            if (!(ip_addr2 = bind_sock_port(rhtp, "ipv6:::", http_redirect_port, SOCKBACKLOG)))
                RP_THROW(ctx, "server.start: httpRedirect: could not bind to %s port %u",
                    "[::]", (unsigned)http_redirect_port);
            free(ip_addr2);
        }
        fprintf(access_fh, "httpRedirect: listening on %s port %u -> https port %u\n",
            http_redirect_bind_ip ? http_redirect_bind_ip : "0.0.0.0+[::]",
            (unsigned)http_redirect_port, (unsigned)http_redirect_target);
    }

    evhtp_use_threads_wexit(htp, initThread, NULL, nthr, NULL);

    /* Post-pool fixup: pool attach for listen blocks + httpRedirect.
       evhtp_use_existing_threads writes htp->thr_pool, so it requires
       evhtp_use_threads_wexit to have completed on the donor htp. */
    if (listen_block_count > 0) {
        for (int b = 1; b < listen_block_count; b++) {
            if (evhtp_use_existing_threads(listen_htps[b], htp) < 0)
                RP_THROW(ctx, "server.start: listen[%d]: evhtp_use_existing_threads failed", b);
        }
        free(listen_htps);
        listen_htps = NULL;
    }
    if (rhtp) {
        if (evhtp_use_existing_threads(rhtp, htp) < 0)
            RP_THROW(ctx, "server.start: httpRedirect: evhtp_use_existing_threads failed");
    }

    /* now safe to remove ob_idx — all top-level option reads are done */
    duk_remove(ctx, ob_idx);

    evhtp_set_max_single_read(maxread);
    evhtp_set_max_single_write(maxwrite);

    fflush(access_fh);
    fflush(error_fh);

    if (daemon)
    {
        /* std streams were detached in daemonize_stdio(), after the fork */
        duk_pull(ctx,0);
        duk_put_global_string(ctx, DUK_HIDDEN_SYMBOL("funcstash"));
        // if forking as a daemon, run loop here in child and don't continue with rest of script
        // script will continue in parent process
        add_exit_func(evexit, htp);

        /* run things that need to be run before the loop starts */
        run_b4loop_funcs();

#ifdef _WIN32
        /* listening now: let the launcher's server.start() return */
        if (daemon_ready_event)
        {
            HANDLE e = OpenEventA(EVENT_MODIFY_STATE, FALSE, daemon_ready_event);
            if (e)
            {
                SetEvent(e);
                CloseHandle(e);
            }
        }
#endif
        event_base_loop(mainthr->base, 0);
        duk_rp_exit(ctx, 0); //currently we never get here
    }
    else
        rampart_server_started=1;

    duk_pull(ctx,0);
    duk_put_global_string(ctx, DUK_HIDDEN_SYMBOL("funcstash"));
    duk_push_int(ctx, (int) getpid() );

    return 1;
}

/* functions for c modules via server */
static const char * _get_(rpserv *serv, duk_idx_t req_idx, const char *name, char *key)
{
    duk_context *ctx = serv->ctx;
    const char *ret=NULL;
    duk_idx_t stash_idx, top=duk_get_top(ctx);

    duk_get_prop_string(ctx, req_idx, DUK_HIDDEN_SYMBOL("rp_serv_stash")); 
    stash_idx=duk_get_top_index(ctx);

    if(!duk_get_prop_string(ctx, req_idx, key))
    {
        duk_set_top(ctx,top);
        return ret;
    }

    /*
        postData: {
          "Content-Type": some_ct_string,
          "content":  (if array then multipart_form, else form or json)
        }
    */

    if(strcmp(key,"postData")==0 && duk_is_object(ctx, -1) && !duk_is_array(ctx, -1))
    {
        if(!duk_get_prop_string(ctx, -1, "content"))
        {
            duk_set_top(ctx, top);
            return ret;
        }
    }

    if(!duk_get_prop_string(ctx, -1, name))
    {
        duk_set_top(ctx, top);
        return ret;
        
    }

    if(duk_is_string(ctx, -1))
    {
        ret=duk_get_string(ctx, -1);
    }
    else
    {
        duk_size_t len;

        //we have to stash the json somewhere so it isn't gc'ed
        // push into rp_serv_stash array
        len = duk_get_length(ctx, stash_idx);
        duk_dup(ctx, -1);
        ret=duk_json_encode(ctx, -1);
        duk_put_prop_index(ctx, stash_idx, (duk_uarridx_t)len);
    }

    /* A leftover second lookup of `name` used to run here, on the value
       itself: for a string value and a name like "0" it returned a
       one-character temporary that duk_set_top below then released, and
       for "length" it returned NULL. */

    duk_set_top(ctx,top);

    return ret;
}

const char * rp_server_get_param(rpserv *serv, const char *name)
{
    return _get_(serv, 0, name, "params");
}

const char * rp_server_get_header(rpserv *serv, const char *name)
{
    return _get_(serv, 0, name, "headers");
}


const char * rp_server_get_query(rpserv *serv, const char *name)
{
    return _get_(serv, 0, name, "query");
}

const char * rp_server_get_path(rpserv *serv, const char *name)
{
    return _get_(serv, 0, name, "path");
}

const char * rp_server_get_cookie(rpserv *serv, const char *name)
{
    return _get_(serv, 0, name, "cookies");
}

const char * rp_server_get_post(rpserv *serv, const char *name)
{
    return _get_(serv, 0, name, "postData");
}

void * rp_server_get_body(rpserv *serv, size_t *sz)
{
    void *ret=NULL;
    duk_size_t dsz=0;
    duk_context *ctx = serv->ctx;

    if(duk_get_prop_string(ctx, 0, "body"))
    {
        if(duk_is_buffer_data(ctx, -1))
            ret=duk_get_buffer_data(ctx, -1, &dsz);
    }
    *sz = (size_t)dsz;
    duk_pop(ctx);
    return ret;
}

int rp_server_get_multipart_length(rpserv *serv)
{
    duk_context *ctx = serv->ctx;
    int ret=0;
    duk_idx_t top=duk_get_top(ctx);

    if(!duk_get_prop_string(ctx, 0, "postData"))
        goto end;

    if(!duk_get_prop_string(ctx, -1, "Content-Type"))
        goto end;

    if(strcmp( "multipart/form-data", duk_get_string(ctx, -1)))
        goto end;

    if(!duk_get_prop_string(ctx, -2, "content"))
        goto end;

    if(!duk_is_array(ctx, -1))
        goto end;

    ret=(int)duk_get_length(ctx, -1);

    end:
    duk_set_top(ctx, top);
    return ret;
}

multipart_postvar rp_server_get_multipart_postitem(rpserv *serv, int index)
{
    duk_context *ctx = serv->ctx;
    multipart_postvar ret={0};
    duk_idx_t top=duk_get_top(ctx);
    duk_size_t sz;

    if(!duk_get_prop_string(ctx, 0, "postData"))
        goto end;

    if(!duk_get_prop_string(ctx, -1, "Content-Type"))
        goto end;
    
    if(strcmp( "multipart/form-data", duk_get_string(ctx, -1)))
        goto end;

    if(!duk_get_prop_string(ctx, -2, "content"))
        goto end;

    if( !duk_is_array(ctx, -1))
        goto end;

    if(!duk_get_prop_index(ctx, -1, (duk_uarridx_t)index))
        goto end;

    if(!duk_get_prop_string(ctx, -1, "content"))
        goto end;

    ret.value = duk_get_buffer_data(ctx, -1, &sz);
    ret.length = (size_t)sz;
    duk_pop(ctx);

    if(duk_get_prop_string(ctx, -1, "Content-Disposition"))
    {
        ret.content_disposition=duk_get_string(ctx, -1);
    }
    duk_pop(ctx);

    if(duk_get_prop_string(ctx, -1, "Content-Type"))
    {
        ret.content_type=duk_get_string(ctx, -1);
    }
    duk_pop(ctx);

    if(duk_get_prop_string(ctx, -1, "name"))
    {
        ret.name=duk_get_string(ctx, -1);
    }
    duk_pop(ctx);
    
    if(duk_get_prop_string(ctx, -1, "filename"))
    {
        ret.file_name=duk_get_string(ctx, -1);
    }
    duk_pop(ctx);

    end:
    duk_set_top(ctx, top);
    return ret;
    
}

static const char ** _get_keys(rpserv *serv, char *key, const char ***values)
{
    duk_context *ctx = serv->ctx;
    const char **ret = NULL, **vals=NULL;
    size_t i=0;
    duk_idx_t stash_idx=-1, top=duk_get_top(ctx);

    // if returning values, get stash in case we need to convert
    // objects to json
    if (values)
    {
        duk_get_prop_string(ctx, 0, DUK_HIDDEN_SYMBOL("rp_serv_stash")); 
        stash_idx=duk_get_top_index(ctx);
    }

    if(!duk_get_prop_string(ctx, 0, key))
    {
        goto end_no_data;
    }

    if(strcmp(key,"postData")==0 && duk_is_object(ctx, -1) && !duk_is_array(ctx, -1))
    {
        if(!duk_get_prop_string(ctx, -1, "content"))
        {
            goto end_no_data;
        }
    }

    // first get a count
    duk_enum(ctx, -1, 0);
    while(duk_next(ctx, -1, 0))
    {
        i++;
        duk_pop(ctx);
    }
    duk_pop(ctx); //enum

    if(!i)
    {
        goto end_no_data;
    }

    REMALLOC(ret, sizeof(char*) * (i + 1) );

    if (values)
        REMALLOC(vals, sizeof(char*) * (i + 1) );

    i=0;

    duk_enum(ctx, -1, 0);
    while(duk_next(ctx, -1, 1))        
    {
        ret[i]=duk_get_string(ctx, -2);

        if(values)
        {
            if(duk_is_string(ctx, -1))
            {
                vals[i]=duk_get_string(ctx, -1);
            }
            else
            {
                duk_size_t len=duk_get_length(ctx, stash_idx);

                //we have to stash the json somewhere so it isn't gc'ed
                // push into rp_serv_stash array
                duk_dup(ctx, -1);
                vals[i]=duk_json_encode(ctx, -1);
                duk_put_prop_index(ctx, stash_idx, (duk_uarridx_t)len);
            }
        }
        i++;
        duk_pop_2(ctx);
    }

    ret[i]=NULL;
    if(values)
    {
        vals[i]=NULL;
        *values=vals;
    }

    duk_set_top(ctx,top);
    return ret;

    end_no_data:
    duk_set_top(ctx,top);
    if(values)
        *values=NULL;
    return NULL;
}

const char ** rp_server_get_params(rpserv *serv, const char ***values)
{
    return _get_keys(serv, "params", values);
}

const char ** rp_server_get_headers(rpserv *serv, const char ***values)
{
    return _get_keys(serv, "headers", values);
}

const char ** rp_server_get_paths(rpserv *serv, const char ***values)
{
    return _get_keys(serv, "path", values);
}

const char ** rp_server_get_cookies(rpserv *serv, const char ***values)
{
    return _get_keys(serv, "cookies", values);
}

const char ** rp_server_get_queries(rpserv *serv, const char ***values)
{
    return _get_keys(serv, "query", values);
}

const char ** rp_server_get_posts(rpserv *serv, const char ***values)
{
    return _get_keys(serv, "postData", values);
}

const char * rp_server_get_req_json(rpserv *serv, int indent)
{
    duk_context *ctx = serv->ctx;
    const char *ret = NULL;
    duk_idx_t stash_idx;
    duk_size_t len;

    duk_get_prop_string(ctx, 0, DUK_HIDDEN_SYMBOL("rp_serv_stash")); 
    stash_idx=duk_get_top_index(ctx);

    duk_eval_string(ctx, "rampart.utils.sprintf");
    if(indent > 0)
        duk_push_sprintf(ctx, "%%%dJ", indent);
    else
        duk_push_string(ctx, "%J");
    duk_dup(ctx, 0);
    duk_call(ctx, 2);
    ret = duk_get_string(ctx, -1);

    len=duk_get_length(ctx, stash_idx);

    //we have to stash the json somewhere so it isn't gc'ed
    // push into rp_serv_stash array
    duk_put_prop_index(ctx, stash_idx, (duk_uarridx_t)len);

    duk_remove(ctx, stash_idx);
    return ret;
}

void rp_server_put(rpserv *serv, void *buf, size_t bufsz)
{
    DHS *dhs= (DHS*)serv->dhs;

    if(buf && bufsz)
        evbuffer_add(dhs->req->buffer_out, buf, bufsz);
}

int rp_server_printf(rpserv *serv, const char *format, ...)
{
    va_list args;
    int result;
    DHS *dhs= (DHS*)serv->dhs;

    va_start(args, format);
    result = evbuffer_add_vprintf(dhs->req->buffer_out, format, args);
    va_end(args);

    return result;
}

void rp_server_put_string(rpserv *serv, const char *s)
{
    if(!s)
        return;

    rp_server_put(serv, (void*)s, strlen(s) );

}

void rp_server_add_header(rpserv *serv, char *key, char *val)
{
    DHS *dhs= (DHS*)serv->dhs;
    evhtp_headers_add_header(dhs->req->headers_out, evhtp_header_new(key, val, 1, 1));
}

void rp_server_put_and_free(rpserv *serv, void *buf, size_t bufsz)
{
    DHS *dhs= (DHS*)serv->dhs;

    if(buf && bufsz)
        evbuffer_add_reference(dhs->req->buffer_out, buf, bufsz, frefcb, NULL);
}

void rp_server_put_string_and_free(rpserv *serv, char *s)
{
    if(!s)
        return;

    rp_server_put_and_free(serv, (void*)s, strlen(s) );
}

void inline _check_code(duk_context *ctx, int code)
{
    if(code > -1 && code !=200)
    {
        duk_push_int(ctx, code);
        duk_put_prop_string(ctx, -2, "status");
    }
}

duk_ret_t rp_server_put_reply(rpserv *serv, int code, char *ext, void *buf, size_t bufsz)
{
    duk_context *ctx = serv->ctx;
    void *tobuf;

    duk_push_object(ctx);
    _check_code(ctx, code);

    if(buf && bufsz)
    {
        tobuf = duk_push_fixed_buffer(ctx, (duk_size_t)bufsz);
        memcpy(tobuf, buf, bufsz);
    }
    else
        duk_push_null(ctx);

    duk_put_prop_string(ctx, -2, ext);

    return 1;
}

duk_ret_t rp_server_put_reply_string(rpserv *serv, int code, char *ext, const char *s)
{
    duk_context *ctx = serv->ctx;

    duk_push_object(ctx);
    _check_code(ctx, code);

    if(s)
        duk_push_string(ctx, s);
    else
        duk_push_null(ctx);

    duk_put_prop_string(ctx, -2, ext);

    return 1;
}

duk_ret_t rp_server_put_reply_and_free(rpserv *serv, int code, char *ext, void *buf, size_t bufsz)
{
    duk_context *ctx = serv->ctx;

    if(buf && bufsz)
    {
        DHS *dhs= (DHS*)serv->dhs;
        evbuffer_add_reference(dhs->req->buffer_out, buf, bufsz, frefcb, NULL);
    }

    duk_push_object(ctx);
    _check_code(ctx, code);

    duk_push_null(ctx);
    duk_put_prop_string(ctx, -2, ext);

    return 1;
}

duk_ret_t rp_server_put_reply_string_and_free(rpserv *serv, int code, char *ext, char *s)
{
    size_t bufsz = 0;

    if(s) bufsz = strlen(s);

    return rp_server_put_reply_and_free(serv, code, ext, (void*)s, bufsz);
}

void * rp_get_dhs(duk_context *ctx)
{
    return (void*)get_dhs(ctx);
}

duk_ret_t rp_server_export_map(duk_context *ctx,  rp_server_map *map)
{
    duk_push_object(ctx);

    while(map && map->relpath && map->func)
    {
        duk_push_c_function(ctx, map->func, 1);
        duk_put_prop_string(ctx, -2, map->relpath);
        map++;
    }
    return 1;
}


/* end functions for c modules via server */

static const duk_function_list_entry utils_funcs[] = {
    {"start", duk_server_start, 1 /*nargs*/},
    {"getMime", duk_server_getmime, 1},
    {NULL, NULL, 0}};

static const duk_number_list_entry utils_consts[] = {
    {NULL, 0.0}};

duk_ret_t duk_open_module(duk_context *ctx)
{
    /* Read RAMPART_SENDFILE_THRESHOLD once at module load. Cached in
       the sendfile_threshold file-static. See rp_evbuffer_add_file. */
    {
        const char *e = getenv("RAMPART_SENDFILE_THRESHOLD");
        if (e) {
            int v = atoi(e);
            if (v >= 0) sendfile_threshold = v;
        }
    }

    duk_push_object(ctx);
    duk_put_function_list(ctx, -1, utils_funcs);
    duk_put_number_list(ctx, -1, utils_consts);

    return 1;
}
