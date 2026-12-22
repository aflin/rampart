/* Copyright (C) 2026  Aaron Flin - All Rights Reserved
 * You may use, distribute this code under the
 * terms of the Rampart Open Source License.
 * see rsal.txt for details
 */
#include <limits.h>
#include <stdlib.h>
#include <pthread.h>
#include <ctype.h>
#include <float.h>
#include <sys/types.h>
#include <unistd.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include "rampart.h"

/* this module's version; bump it when the module changes (see rampart.h) */
RP_MODULE_VERSION("0.8.0");
#include "../../extern/lmdb/lmdb.h"

#define GROW_ON_PUT 1

/* a database handle opened and committed in this environment */
typedef struct dbi_node {
    struct dbi_node *next;
    char *name;                 /* NULL: LMDB's unnamed database */
    MDB_dbi dbi;
    unsigned long serial;       /* new each time a handle is opened */
} DBI_NODE;

#define LMDB_ENV struct lmdb_env_s
LMDB_ENV {
    char                        *dbpath;
    pid_t                       pid;
    unsigned int                openflags;
    unsigned int                rp_flags;  //currently only for growOnPut
    size_t                      mapsize;
    int                         convtype;
    int                         maxdbs;
    MDB_env                     *env;
//    RPTHR_LOCK			*rp_lock;
//    pthread_mutex_t             lock;

    /* the gate: see gate_enter() */
    pthread_mutex_t             gate;
    pthread_cond_t              gate_cv;
    int                         active;     /* transactions, all threads */
    int                         exclusive;  /* resizing, dropping or closing */
    pthread_t                   owner;      /* the thread doing that */
    struct held_node            *held;      /* open transactions by thread */
    pid_t                       gate_pid;

    /* handles by name, shared by all threads */
    pthread_mutex_t             open_lock;  /* one open at a time */
    pthread_mutex_t             dbi_lock;   /* the list */
    DBI_NODE                    *dbis;
    unsigned long               dbi_serial;
};

/* LMDB lets threads share an environment, but its map may only be resized,
   a handle closed, or the environment closed while no transaction is open
   in the process.  Every transaction is counted through this gate, and
   those operations wait for the count to reach zero. */

#define GATE_WAIT_SECONDS 30

#define RP_MDB_CLOSED (-31000)      /* outside LMDB's and errno's ranges */
#define RP_MDB_NESTED (-31001)

#define RP_NESTED_TEXT "this thread has a transaction open on this database environment; " \
                       "commit or abort it first"

/* Counts are kept by rampart thread number, not by OS thread: the server
   runs a handler on a helper thread and its timers on the server thread
   itself, and both are one rampart thread. */
typedef struct held_node {
    struct held_node *next;
    int thr;
    int n;
} HELD_NODE;

/* the count for rampart thread `thr'; call with lenv->gate locked */
static HELD_NODE *gate_held(LMDB_ENV *lenv, int thr)
{
    HELD_NODE *h;
    for (h = lenv->held; h; h = h->next)
        if (h->thr == thr) return h;
    h = NULL;
    REMALLOC(h, sizeof(HELD_NODE));
    h->thr = thr;
    h->n = 0;
    h->next = lenv->held;
    lenv->held = h;
    return h;
}

static const char *rp_mdb_strerror(int rc)
{
    if (rc == RP_MDB_CLOSED) return "database was previously closed";
    if (rc == RP_MDB_NESTED) return RP_NESTED_TEXT;
    /* only seen when adopt_mapsize() could not run */
    if (rc == MDB_MAP_RESIZED)
        return "another process has grown the database, and other threads did not "
               "finish their transactions in time";
    return mdb_strerror(rc);
}

static void gate_init(LMDB_ENV *lenv)
{
    pthread_mutex_init(&lenv->gate, NULL);
    pthread_cond_init(&lenv->gate_cv, NULL);
    pthread_mutex_init(&lenv->dbi_lock, NULL);
    pthread_mutex_init(&lenv->open_lock, NULL);
    lenv->active = 0;
    lenv->exclusive = 0;
    lenv->gate_pid = getpid();
    while (lenv->held)
    {
        struct held_node *h = lenv->held;
        lenv->held = h->next;
        free(h);
    }
}

/* a forked child starts with the parent's counts and maybe locked mutexes */
static void gate_check_fork(LMDB_ENV *lenv)
{
    if (lenv->gate_pid != getpid())
        gate_init(lenv);
}

/* does the calling thread have a transaction open on this environment? */
static int own_txn(LMDB_ENV *lenv)
{
    gate_check_fork(lenv);
    pthread_mutex_lock(&lenv->gate);
    int n = gate_held(lenv, get_thread_num())->n;
    pthread_mutex_unlock(&lenv->gate);
    return n > 0;
}

static void gate_enter(LMDB_ENV *lenv)
{
    gate_check_fork(lenv);
    pthread_mutex_lock(&lenv->gate);
    HELD_NODE *h = gate_held(lenv, get_thread_num());
    /* a thread that already holds a transaction must not wait here, or the
       one waiting for it to finish would never be satisfied */
    while (lenv->exclusive && !h->n && !pthread_equal(lenv->owner, pthread_self()))
        pthread_cond_wait(&lenv->gate_cv, &lenv->gate);
    lenv->active++;
    h->n++;
    pthread_mutex_unlock(&lenv->gate);
}

/* leave for rampart thread `thr' */
static void gate_leave_for(LMDB_ENV *lenv, int thr)
{
    pthread_mutex_lock(&lenv->gate);
    HELD_NODE *h = gate_held(lenv, thr);
    if (lenv->active > 0) lenv->active--;
    if (h->n > 0) h->n--;
    pthread_cond_broadcast(&lenv->gate_cv);
    pthread_mutex_unlock(&lenv->gate);
}

static void gate_leave(LMDB_ENV *lenv)
{
    gate_leave_for(lenv, get_thread_num());
}

#define GATE_OK       0
#define GATE_OWN_TXN  1     /* this thread has a transaction open */
#define GATE_TIMEOUT  2

/* wait until no transaction is open, and keep new ones out */
static int gate_exclusive_begin(LMDB_ENV *lenv)
{
    struct timespec until;
    int rc = 0;

    if (own_txn(lenv)) return GATE_OWN_TXN;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_sec += GATE_WAIT_SECONDS;

    pthread_mutex_lock(&lenv->gate);
    while (lenv->exclusive && !rc)
        rc = pthread_cond_timedwait(&lenv->gate_cv, &lenv->gate, &until);
    if (!rc)
    {
        lenv->exclusive = 1;
        lenv->owner = pthread_self();
        while (lenv->active && !rc)
            rc = pthread_cond_timedwait(&lenv->gate_cv, &lenv->gate, &until);
        if (rc)
        {
            lenv->exclusive = 0;
            pthread_cond_broadcast(&lenv->gate_cv);
        }
    }
    pthread_mutex_unlock(&lenv->gate);
    return rc ? GATE_TIMEOUT : GATE_OK;
}

static void gate_exclusive_end(LMDB_ENV *lenv)
{
    pthread_mutex_lock(&lenv->gate);
    lenv->exclusive = 0;
    pthread_cond_broadcast(&lenv->gate_cv);
    pthread_mutex_unlock(&lenv->gate);
}

static const char *gate_error(int why)
{
    return why == GATE_OWN_TXN
        ? "this thread has a transaction open on the database; commit or abort it first"
        : "timed out waiting for other threads to finish their transactions";
}

/* Another process has grown the database past our map: take on its size.
   Like any resize this needs every transaction here to be finished. */
static int adopt_mapsize(LMDB_ENV *lenv)
{
    int rc = 0;
    int alone = lenv->exclusive && pthread_equal(lenv->owner, pthread_self());

    if (!alone && gate_exclusive_begin(lenv)) return MDB_MAP_RESIZED;
    if (lenv->env && !(rc = mdb_env_set_mapsize(lenv->env, 0)))
    {
        MDB_envinfo info;
        if (!mdb_env_info(lenv->env, &info)) lenv->mapsize = info.me_mapsize;
    }
    if (!alone) gate_exclusive_end(lenv);
    return rc;
}

/* transactions, counted */
static int rp_txn_begin(LMDB_ENV *lenv, unsigned int flags, MDB_txn **txn)
{
    int rc, tries;

    /* one transaction per thread and environment */
    if (own_txn(lenv)) return RP_MDB_NESTED;

    /* LMDB compares the database's size with the map as each transaction
       begins, so nothing needs checking until it says so */
    for (tries = 0; ; tries++)
    {
        gate_enter(lenv);
        if (!lenv->env)
        {
            gate_leave(lenv);
            return RP_MDB_CLOSED;   /* closed while we waited */
        }
        rc = mdb_txn_begin(lenv->env, NULL, flags, txn);
        if (rc) gate_leave(lenv);
        if (rc != MDB_MAP_RESIZED || tries == 10) return rc;
        if ((rc = adopt_mapsize(lenv))) return rc;
    }
}

static int rp_txn_commit(LMDB_ENV *lenv, MDB_txn *txn)
{
    int rc = mdb_txn_commit(txn);      /* frees txn, even on failure */
    gate_leave(lenv);
    return rc;
}

static void rp_txn_abort(LMDB_ENV *lenv, MDB_txn *txn)
{
    mdb_txn_abort(txn);
    gate_leave(lenv);
}

static void dbi_forget(LMDB_ENV *lenv, const char *name)
{
    pthread_mutex_lock(&lenv->dbi_lock);
    DBI_NODE **p = &lenv->dbis;
    while (*p)
    {
        DBI_NODE *d = *p;
        int same = name ? (d->name && !strcmp(d->name, name)) : !d->name;
        if (same)
        {
            *p = d->next;
            free(d->name);
            free(d);
        }
        else
            p = &d->next;
    }
    pthread_mutex_unlock(&lenv->dbi_lock);
}

static void dbi_forget_all(LMDB_ENV *lenv)
{
    pthread_mutex_lock(&lenv->dbi_lock);
    while (lenv->dbis)
    {
        DBI_NODE *d = lenv->dbis;
        lenv->dbis = d->next;
        free(d->name);
        free(d);
    }
    pthread_mutex_unlock(&lenv->dbi_lock);
}

/* the cached handle and its serial number, or 0 */
static unsigned long dbi_cached(LMDB_ENV *lenv, const char *name, MDB_dbi *dbi)
{
    for (DBI_NODE *d = lenv->dbis; d; d = d->next)
        if (name ? (d->name && !strcmp(d->name, name)) : !d->name)
        {
            *dbi = d->dbi;
            return d->serial;
        }
    return 0;
}

/* The handle of a database, opening it if need be.  `name' NULL is the
   unnamed db.

   mdb_dbi_open() gives a new database the first slot its transaction sees as
   free, and the handle lasts only if that transaction commits.  So an open
   has to be alone from before its transaction begins until it has ended:
   one that began earlier does not see the slot just taken, and takes it too.
   A handle is opened here, in a transaction of its own, and remembered. */
static int dbi_resolve(LMDB_ENV *lenv, const char *name, int create, MDB_dbi *dbi)
{
    MDB_txn *txn = NULL;
    int rc = 0, found, writing, alone;

    gate_check_fork(lenv);
    pthread_mutex_lock(&lenv->dbi_lock);
    found = dbi_cached(lenv, name, dbi) != 0;
    pthread_mutex_unlock(&lenv->dbi_lock);
    if (found) return 0;

    /* before open_lock: a thread with a transaction must never wait for it */
    if (own_txn(lenv)) return RP_MDB_NESTED;

    /* whoever excludes all transactions excludes all opens too, and must not
       wait for a thread that is waiting for it to finish */
    alone = lenv->exclusive && pthread_equal(lenv->owner, pthread_self());
    if (!alone) pthread_mutex_lock(&lenv->open_lock);

    /* Read first: a database that exists is opened without LMDB's writer
       lock, which another process may hold for as long as it likes. */
    for (writing = 0; ; writing = 1)
    {
        pthread_mutex_lock(&lenv->dbi_lock);
        found = dbi_cached(lenv, name, dbi) != 0;
        pthread_mutex_unlock(&lenv->dbi_lock);
        if (found) { rc = 0; break; }

        if ((rc = rp_txn_begin(lenv, writing ? 0 : MDB_RDONLY, &txn))) break;
        if ((rc = mdb_dbi_open(txn, name, writing ? MDB_CREATE : 0, dbi)))
            rp_txn_abort(lenv, txn);
        else if (!(rc = rp_txn_commit(lenv, txn)))
        {
            DBI_NODE *d = NULL;
            REMALLOC(d, sizeof(DBI_NODE));
            d->name = name ? strdup(name) : NULL;
            d->dbi = *dbi;
            pthread_mutex_lock(&lenv->dbi_lock);
            d->serial = ++lenv->dbi_serial;
            d->next = lenv->dbis;
            lenv->dbis = d;
            pthread_mutex_unlock(&lenv->dbi_lock);
        }
        if (rc != MDB_NOTFOUND || !create || writing) break;
    }

    if (!alone) pthread_mutex_unlock(&lenv->open_lock);
    return rc;
}


pthread_mutex_t lmdblock;
RPTHR_LOCK *rp_lmdblock;

#define mdb_lock RP_MLOCK(rp_lmdblock)

#define mdb_unlock RP_MUNLOCK(rp_lmdblock)

//#define write_lock RP_MLOCK(lenv->rp_lock)
#define write_lock /*nada*/
// we are not consistent about write lock/unlock pairing.  Might want to fix.
//#define write_unlock if(RPTHR_TEST(lenv->rp_lock, RPTHR_LOCK_FLAG_LOCKED) ) RP_MUNLOCK(lenv->rp_lock)
#define write_unlock /*nada*/
// conversion types
#define RP_LMDB_BUFFER 0
#define RP_LMDB_STRING 1
#define RP_LMDB_JSON   2
#define RP_LMDB_CBOR   3

static MDB_dbi open_dbi(duk_context *ctx, LMDB_ENV *lenv, const char *name, unsigned int flag, int *rc_p);

/* Every environment this process has open.  LMDB allows one MDB_env per
   database per process, so Lmdb.init() on any thread must find the one that
   is already there.  (A thread's own globals will not show an environment
   opened after the thread was set up, as in the server's threads.) */
typedef struct env_node {
    LMDB_ENV *lenv;
    struct env_node *next;
} ENV_NODE;

static ENV_NODE *env_list = NULL;
static pthread_mutex_t env_open_lock = PTHREAD_MUTEX_INITIALIZER;
static __thread int env_open_held = 0;

static void env_open_unlock(void)
{
    if (env_open_held)
    {
        env_open_held = 0;
        pthread_mutex_unlock(&env_open_lock);
    }
}

/* Every environment this process has opened, for the clean-up at exit.
 *
 * This list used to be an object in main_ctx (global "lmdbenvs"), and the
 * clean-up a JS function pushed onto main_ctx's "exitfuncs".  A thread that
 * opened an environment therefore pushed and popped values on the MAIN
 * thread's value stack.  It did so under CTXLOCK, but the main thread does
 * not take that lock to run JS, so the two could use the stack at the same
 * moment: with several threads opening an environment while the main thread
 * was still creating threads, about one start in a hundred failed in
 * `new rampart.thread()` ("cannot write property ... of undefined") or
 * crashed.  The list is plain C now, with its own lock, and no thread
 * touches another thread's context. */
static pthread_mutex_t lmdb_reg_lock = PTHREAD_MUTEX_INITIALIZER;
static LMDB_ENV **lmdb_reg = NULL;
static int lmdb_nreg = 0;
static int lmdb_exit_registered = 0;
static int lmdb_destroyed = 0;

static void lmdb_reg_add(LMDB_ENV *lenv)
{
    int i;

    pthread_mutex_lock(&lmdb_reg_lock);
    for (i = 0; i < lmdb_nreg; i++)
    {
        /* one entry per path, as the object keyed by path had: the latest wins */
        if (lmdb_reg[i] == lenv ||
            (lmdb_reg[i]->dbpath && lenv->dbpath && !strcmp(lmdb_reg[i]->dbpath, lenv->dbpath)))
        {
            lmdb_reg[i] = lenv;
            pthread_mutex_unlock(&lmdb_reg_lock);
            return;
        }
    }
    REMALLOC(lmdb_reg, (lmdb_nreg + 1) * sizeof(LMDB_ENV *));
    lmdb_reg[lmdb_nreg++] = lenv;
    pthread_mutex_unlock(&lmdb_reg_lock);
}

/* Runs once at exit, after the worker threads have ended and before the
   main heap is destroyed.  Open environments are synced, closed and freed.
   The finalizers of the main heap run after this and must do nothing. */
static void lmdb_exit(void *arg)
{
    int i;
    LMDB_ENV *lenv;

    (void)arg;
    pthread_mutex_lock(&lmdb_reg_lock);
    for (i = 0; i < lmdb_nreg; i++)
        if (lmdb_reg[i]->env)
            mdb_env_sync(lmdb_reg[i]->env, 1);
    lmdb_destroyed = 1;
    for (i = 0; i < lmdb_nreg; i++)
    {
        lenv = lmdb_reg[i];
        if (!lenv->env)
            continue;          /* closed by the script: its object may still be looked at */
        mdb_env_close(lenv->env);
        if (lenv->dbpath)
            free(lenv->dbpath);
        free(lenv);
    }
    free(lmdb_reg);
    lmdb_reg = NULL;
    lmdb_nreg = 0;
    pthread_mutex_unlock(&lmdb_reg_lock);
}

static void lmdb_exit_register(void)
{
    pthread_mutex_lock(&lmdb_reg_lock);
    if (!lmdb_exit_registered)
    {
        lmdb_exit_registered = 1;
        add_exit_func(lmdb_exit, NULL);
    }
    pthread_mutex_unlock(&lmdb_reg_lock);
}

/* 'this' must be on top of the stack */
static LMDB_ENV *redo_env(duk_context *ctx, LMDB_ENV *lenv) {
    int rc;

    if((rc = gate_exclusive_begin(lenv)))
    {
        env_open_unlock();
        RP_THROW(ctx, "lmdb.reinit - %s", gate_error(rc));
    }
    dbi_forget_all(lenv);
    if(lenv->env)
    {
        mdb_env_close(lenv->env);
        lenv->env=NULL;
    }

    if(mdb_env_create(&lenv->env))
    {
        lenv->env=NULL;
        gate_exclusive_end(lenv);
        env_open_unlock();
        RP_THROW(ctx, "lmdb.reinit - failed to create environment");
    }

    lenv->pid = getpid();
    mdb_env_set_mapsize(lenv->env, lenv->mapsize);
    mdb_env_set_maxdbs(lenv->env, lenv->maxdbs);

    if((rc=mdb_env_open(lenv->env, lenv->dbpath, lenv->openflags|MDB_NOTLS, 0644)))
    {
        mdb_env_close(lenv->env);
        /* NULL it: !lenv->env is the "closed/unusable" sentinel every caller
           tests (reopen at get_env, throw in lmdb.transaction).  Leaving the
           freed pointer set made those checks pass and handed a dead env to
           LMDB -- a reinit that failed after fork (e.g. the server dropping to
           an unprivileged user that cannot open the db) then segfaulted in
           mdb_txn_renew0 on the next get(). */
        lenv->env=NULL;
        gate_exclusive_end(lenv);
        env_open_unlock();
        RP_THROW(ctx, "lmdb.reinit - failed to open %s %s", lenv->dbpath, rp_mdb_strerror(rc));
    }
    gate_exclusive_end(lenv);
    lmdb_reg_add(lenv);

    duk_push_pointer(ctx, (void *) lenv);
    duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("lenv")); // into 'this'

    return lenv;
}


/* get an opened environment.  open/reopen as necessary  *
 *    'this' must be on top of the stack                 */
static LMDB_ENV * get_env(duk_context *ctx)
{
    LMDB_ENV *lenv;

    // it would appear that duktape runs finalizers in some sort of
    // try/cancel manner.  Upon doing the get_prop_string below, it stops
    // and jumps to the next JS instruction without doing anything else here
    // if the finalizer has already been run manually (txn.commit()|txn.abort()).
    // So we need to lock as late as possible.  At least after the next duk_* call
    // I'm still not sure exactly what is going on.

    // mdb_lock;

    if(!duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("lenv")))
    {
        //mdb_unlock;
        RP_THROW(ctx, "lmdb: database was previously closed");
    }

    mdb_lock;  //lock here!

    lenv = (LMDB_ENV *)duk_get_pointer(ctx, -1);
    duk_pop(ctx);

    if(!lenv || !lenv->env)
    {
        mdb_unlock;
        RP_THROW(ctx, "lmdb: database was previously closed");
    }
    if( lenv->pid == getpid() )
    {
        mdb_unlock;
        return lenv;
    }
    else
    {
        int rc;

        lenv = redo_env(ctx, lenv);
        //RP_PTINIT(&lenv->lock);
        /* must sync or some stuff done before a fork
           (like creating a db) may not be available
           to the child                               */
        rc=mdb_env_sync(lenv->env, 1);
        if(rc)
        {
            RP_THROW(ctx, "lmdb.sync - error: %s", rp_mdb_strerror(rc));
        }

        mdb_unlock;
        return lenv;
    }
}


/* refuse early, before an operation has had any effect */
static inline void check_no_txn(duk_context *ctx, LMDB_ENV *lenv, const char *fname)
{
    if(own_txn(lenv))
        RP_THROW(ctx, "%s - %s", fname, RP_NESTED_TEXT);
}
/* Begin a transaction on the database `name' with its handle.  The handle is
   looked up first (opening one needs its own transaction), then confirmed
   once ours is open: from then on nothing can be closed or dropped.  If
   another thread got in between, look it up again. */
static int rp_txn_begin_db(LMDB_ENV *lenv, unsigned int flags, const char *name,
    int create, MDB_dbi *dbi, MDB_txn **txn)
{
    int rc, tries;

    if (!strcmp(name, "lmdb default")) name = NULL;
    for (tries = 0; tries < 100; tries++)
    {
        if ((rc = dbi_resolve(lenv, name, create, dbi))) return rc;
        pthread_mutex_lock(&lenv->dbi_lock);
        unsigned long before = dbi_cached(lenv, name, dbi);
        pthread_mutex_unlock(&lenv->dbi_lock);
        if (!before) continue;          /* dropped or closed already */
        if ((rc = rp_txn_begin(lenv, flags, txn))) return rc;
        pthread_mutex_lock(&lenv->dbi_lock);
        unsigned long after = dbi_cached(lenv, name, dbi);
        pthread_mutex_unlock(&lenv->dbi_lock);
        if (after == before) return 0;
        rp_txn_abort(lenv, *txn);
    }
    return RP_MDB_CLOSED;
}

/* The handle for the database named at `dbi_idx': null, a name, or a dbi
   object.  MDB_CREATE in flags creates it.  Call with no transaction open. */
static int get_dbi_idx(duk_context *ctx, LMDB_ENV *lenv, MDB_dbi *dbi, int flags,
    duk_idx_t dbi_idx, const char *fname, const char **dbname)
{
    const char *db;

    if(duk_is_object(ctx, dbi_idx) && duk_has_prop_string(ctx, dbi_idx, DUK_HIDDEN_SYMBOL("dbi")) )
    {
        duk_get_prop_string(ctx, dbi_idx, DUK_HIDDEN_SYMBOL("db"));
        db = duk_rp_utf8_string(ctx, -1);
        duk_pop(ctx);           /* the object still refers to the string */
    }
    else if(duk_is_null(ctx, dbi_idx))
        db="default";
    else
        db = REQUIRE_UTF8(ctx, dbi_idx, "%s: parameter %d must be a null (for 'default'), string or dbi object", fname, (int)dbi_idx +1);

    if(*db=='\0')
        db="default";

    if(dbname)
        *dbname=db;

    if(!strcmp(db, "lmdb default"))
        db=NULL;

    return dbi_resolve(lenv, db, (flags & MDB_CREATE) != 0, dbi);
}

duk_ret_t duk_rp_lmdb_sync(duk_context *ctx)
{
    int rc;
    LMDB_ENV *lenv;

    duk_push_this(ctx);

    /* 'this' must be on top of stack */
    lenv = get_env(ctx);
    gate_enter(lenv);
    rc = lenv->env ? mdb_env_sync(lenv->env, 1) : RP_MDB_CLOSED;
    gate_leave(lenv);
    if(rc)
    {
        RP_THROW(ctx, "lmdb.sync - error: %s", rp_mdb_strerror(rc));
    }

    return 0;
}

duk_ret_t duk_rp_lmdb_drop(duk_context *ctx)
{
    int rc;
    LMDB_ENV *lenv;
    MDB_txn *txn;
    MDB_dbi dbi;
    const char *dbname;

    duk_push_this(ctx);
    /* 'this' must be on top of stack */
    lenv = get_env(ctx);
    duk_pop(ctx);//this

    check_no_txn(ctx, lenv, "lmdb.drop");

    rc = get_dbi_idx(ctx, lenv, &dbi, MDB_CREATE, 0, "lmdb.drop", &dbname);
    if(rc)
        RP_THROW(ctx, "lmdb.drop - error opening %s - %s", dbname, rp_mdb_strerror(rc));

    /* no other thread may be using the handle while it is dropped */
    if((rc = gate_exclusive_begin(lenv)))
        RP_THROW(ctx, "lmdb.drop - %s", gate_error(rc));
    /* from here to gate_exclusive_end(), nothing may throw */
    const char *failed = NULL;

    rc = rp_txn_begin_db(lenv, 0, dbname, 1, &dbi, &txn);
    if(rc)
    {
        gate_exclusive_end(lenv);
        RP_THROW(ctx, "lmdb.drop - error beginning transaction - %s", rp_mdb_strerror(rc));
    }
    if(dbi != 1) // skip if lmdb default
    {
        /* occassionally getting MDB_PROBLEM return rc from mdb_txn_commit
           when doing mdb_drop(txn, dbi, 1);
           But if we do mdb_drop(txn, dbi, 0); first, then mdb_drop(txn, dbi, 1);
           it seems to work.  No idea why.
        */

        rc = mdb_drop(txn, dbi, 0);
        if(rc)
        {
            rp_txn_abort(lenv, txn);
            failed = "dropping";
        }
        else if((rc = rp_txn_commit(lenv, txn)))
            failed = "emptying";
        else if((rc = rp_txn_begin(lenv, 0, &txn)))
            failed = "beginning a transaction to drop";
        else if((rc = mdb_drop(txn, dbi, 1)))
        {
            rp_txn_abort(lenv, txn);
            failed = "removing";
        }
        else if((rc = rp_txn_commit(lenv, txn)))
            failed = "committing the removal of";
        dbi_forget(lenv, strcmp(dbname, "lmdb default") ? dbname : NULL);
    }
    else
        rp_txn_abort(lenv, txn);

    gate_exclusive_end(lenv);

    if(failed)
        RP_THROW(ctx, "lmdb.drop - error %s %s: (%d) %s", failed, dbname, rc, rp_mdb_strerror(rc));

    if(strcmp(dbname, "default")==0) // if "default"
        // recreate it.
        open_dbi(ctx, lenv, "default", MDB_CREATE, NULL);

    return 0;
}

/* the size of the map now */
static size_t map_size(LMDB_ENV *lenv)
{
    MDB_envinfo info;
    memset(&info, 0, sizeof(info));
    gate_enter(lenv);
    if (lenv->env) mdb_env_info(lenv->env, &info);
    gate_leave(lenv);
    return info.me_mapsize;
}

/* A write filled the map of size `was': make it half as big again, unless
   another thread already has.  The environment stays open, so handles stay
   good; it only needs every transaction to be finished. */
static void grow_map(duk_context *ctx, LMDB_ENV *lenv, size_t was)
{
    int rc = gate_exclusive_begin(lenv);
    if (rc)
        RP_THROW(ctx, "lmdb.put - the database is full and cannot grow now: %s", gate_error(rc));
    if (!lenv->env)
    {
        gate_exclusive_end(lenv);
        RP_THROW(ctx, "lmdb.put - the database was closed");
    }
    MDB_envinfo info;
    mdb_env_info(lenv->env, &info);
    rc = 0;
    if (info.me_mapsize <= was)
    {
        lenv->mapsize = (was * 15) / 10;
        rc = mdb_env_set_mapsize(lenv->env, lenv->mapsize);
    }
    gate_exclusive_end(lenv);
    if (rc)
        RP_THROW(ctx, "lmdb.put - cannot grow the database: %s", rp_mdb_strerror(rc));
}

/* Replace the value at `idx' with the String or Buffer to be stored.  Throws
   if it has none, so call this before opening a transaction: a throw would
   leave a write transaction open, and every later write waiting on it. */
static void put_convert(duk_context *ctx, duk_idx_t idx, int convtype)
{
    idx = duk_normalize_index(ctx, idx);

    if(duk_is_undefined(ctx, idx))
    {
        duk_push_null(ctx);
        duk_replace(ctx, idx);
    }

    if(convtype == RP_LMDB_JSON)
    {
        duk_json_encode(ctx, idx);
        /* a function, for one, has no JSON form */
        if(!duk_is_string(ctx, idx))
            RP_THROW(ctx, "lmdb.put - value cannot be converted to JSON");
    }
    else if(convtype == RP_LMDB_CBOR)
        duk_cbor_encode(ctx, idx, 0);
    else if(!duk_is_string(ctx, idx) && !duk_is_buffer_data(ctx, idx))
        RP_THROW(ctx, "lmdb.put - Value to store must be a Buffer or String (unless conversion is set to JSON or CBOR in Lmdb.init)");
}

/* point `val' at a value put_convert() has prepared */
static void put_val(duk_context *ctx, duk_idx_t idx, MDB_val *val)
{
    duk_size_t sz = 0;
    if(duk_is_string(ctx, idx))
        val->mv_data = (void*)duk_rp_utf8_lstring(ctx, idx, &sz);
    else
        val->mv_data = duk_get_buffer_data(ctx, idx, &sz);
    val->mv_size = (size_t)sz;
}

duk_ret_t duk_rp_lmdb_put(duk_context *ctx)
{
    int rc, convtype, multi;
    LMDB_ENV *lenv;
    MDB_txn *txn;
    MDB_dbi dbi;
    MDB_val key, val;
    const char *s=NULL, *dbname;
    duk_size_t sz;
    duk_idx_t pairs=0;
    duk_uarridx_t i, count=0;
    size_t map_at_begin;

    duk_push_this(ctx);

    /* 'this' must be on top of stack */
    lenv = get_env(ctx);

    convtype=lenv->convtype;

    duk_pop(ctx);//this

    check_no_txn(ctx, lenv, "lmdb.put");

    /* Everything that can run JavaScript or throw over the data happens
       here, before there is a transaction. */
    multi = duk_is_object(ctx,1);
    if(!multi)
    {
        key.mv_data = (void *) REQUIRE_STR_OR_BUF(ctx, 1, &sz, "lmdb.put - second parameter must be an object (key:value pairs) or a string or buffer (key)");
        key.mv_size=(size_t)sz;

        put_convert(ctx, 2, convtype);
        put_val(ctx, 2, &val);
    }
    else
    {
        /* [key, value, key, value, ...] */
        pairs = duk_push_array(ctx);
        duk_enum(ctx, 1, 0);
        while (duk_next(ctx, -1, 1))
        {
            put_convert(ctx, -1, convtype);
            duk_put_prop_index(ctx, pairs, count + 1);
            duk_put_prop_index(ctx, pairs, count);
            count += 2;
        }
        duk_pop(ctx);   /* enum */
    }

    rc = get_dbi_idx(ctx, lenv, &dbi, MDB_CREATE, 0, "lmdb.put", &dbname);
    if(rc)
        RP_THROW(ctx, "lmdb.put - error opening %s - %s", dbname, rp_mdb_strerror(rc));

    /* again from here after growing a full map */
    redo_txn:

    write_lock;
    map_at_begin = map_size(lenv);
    rc = rp_txn_begin_db(lenv, 0, dbname, 1, &dbi, &txn);
    if(rc)
    {
        write_unlock;
        RP_THROW(ctx, "lmdb.put - error beginning transaction - %s", rp_mdb_strerror(rc));
    }

    if(!multi)
        rc = mdb_put(txn, dbi, &key, &val, 0);
    else
    {
        /* the array holds the strings and buffers, so pointers stay good */
        for(i = 0; i < count && !rc; i += 2)
        {
            duk_get_prop_index(ctx, pairs, i);
            s = duk_rp_utf8_string(ctx, -1);
            key.mv_data=(void*)s;
            key.mv_size=strlen(s);
            duk_get_prop_index(ctx, pairs, i + 1);
            put_val(ctx, -1, &val);
            rc = mdb_put(txn, dbi, &key, &val, 0);
            duk_pop_2(ctx);
        }
    }

    if(rc)
        rp_txn_abort(lenv, txn);
    else
        rc = rp_txn_commit(lenv, txn);  /* frees txn even on failure */
    write_unlock;

    if(rc)
    {
        /* a large value can fill the map at put time or at commit */
        if(rc == MDB_MAP_FULL && lenv->rp_flags & GROW_ON_PUT)
        {
            grow_map(ctx, lenv, map_at_begin);
            goto redo_txn;
        }
        RP_THROW(ctx, "lmdb.put failed - %s", rp_mdb_strerror(rc));
    }

    return 0;
}

/* list databases */
duk_ret_t duk_rp_lmdb_list_dbs(duk_context *ctx)
{
    int rc;
    LMDB_ENV *lenv;
    MDB_txn *txn;
    MDB_dbi dbi;
    MDB_val key={0}, val={0};
    MDB_cursor *cursor;
    const char *fname = "lmdb.listDbs";
    duk_uarridx_t i=0;
    duk_push_this(ctx);

    /* 'this' must be on top of stack */
    lenv = get_env(ctx);

    rc = rp_txn_begin(lenv, MDB_RDONLY, &txn);

    if(rc)
    {
        RP_THROW(ctx, "%s - error beginning transaction - %s", fname, rp_mdb_strerror(rc));
    }

    //database names are in the lmdb default db. Data should be 48 bytes
    dbi = 1;        /* MAIN_DBI, always open */

    rc = mdb_cursor_open(txn, dbi, &cursor);

    if(rc)
    {
        rp_txn_abort(lenv, txn);
        RP_THROW(ctx, "%s - error opening database cursor - %s", fname, rp_mdb_strerror(rc));
    }

    duk_push_array(ctx);
    while(1) {
        rc = mdb_cursor_get(cursor, &key, &val, MDB_NEXT);
        /* names of dbs end in '\0' */
        if(rc)
            break;

        if( val.mv_size == 48)
        {
            /* F-low: LMDB keys are length-delimited, not guaranteed NUL-terminated.
               Use mv_size; strip a single trailing NUL if the name includes one. */
            size_t klen = key.mv_size;
            if(klen && ((char *)key.mv_data)[klen-1] == '\0') klen--;
            duk_push_lstring(ctx, (char *)key.mv_data, klen);
            duk_put_prop_index(ctx, -2, i++);
        }
    }

    if(rc != MDB_NOTFOUND)
    {
        rp_txn_abort(lenv, txn);
        RP_THROW(ctx, "%s - error retrieving database names - %s", fname, rp_mdb_strerror(rc));
    }

    mdb_cursor_close(cursor);
    rp_txn_commit(lenv, txn);

    return 1;
}

/* get count from MDB_stat */
duk_ret_t duk_rp_lmdb_get_count(duk_context *ctx)
{
    int rc;
    LMDB_ENV *lenv;
    MDB_txn *txn;
    MDB_dbi dbi;
    MDB_stat stat;
    const char *fname = "lmdb.getCount", *dbname;

    duk_push_this(ctx);

    /* 'this' must be on top of stack */
    lenv = get_env(ctx);

    rc = get_dbi_idx(ctx, lenv, &dbi, 0, 0, fname, &dbname);
    if(rc == MDB_NOTFOUND)
        RP_THROW(ctx, "%s - error opening database '%s' - database does not exist", fname, dbname);
    else if(rc)
        RP_THROW(ctx, "%s - error opening database '%s' - %s", fname, dbname, rp_mdb_strerror(rc));

    rc = rp_txn_begin_db(lenv, MDB_RDONLY, dbname, 0, &dbi, &txn);

    if(rc)
    {
        RP_THROW(ctx, "%s - error beginning transaction - %s", fname, rp_mdb_strerror(rc));
    }

    rc = mdb_stat(txn, dbi, &stat);

    if(rc)
    {
        rp_txn_abort(lenv, txn);
        RP_THROW(ctx, "%s - error getting database '%s' item count - %s", fname, dbname, rp_mdb_strerror(rc));
    }

    rp_txn_commit(lenv, txn);
    duk_push_int(ctx, (int) stat.ms_entries);
    return 1;
}

#define pushkey do{\
    duk_push_lstring(ctx, key.mv_data, (duk_size_t)key.mv_size);\
} while(0)

#define pushval do{\
    switch(convtype)\
    {\
            case RP_LMDB_BUFFER:\
            {\
                void *b = duk_push_fixed_buffer(ctx, (duk_size_t)data.mv_size);\
                memcpy(b, data.mv_data, data.mv_size);\
                break;\
            }\
            case RP_LMDB_JSON:\
                duk_get_global_string(ctx,"JSON");\
                duk_get_prop_string(ctx, -1, "parse");\
                duk_remove(ctx, -2);\
                duk_push_lstring(ctx, data.mv_data, (duk_size_t)data.mv_size);\
                if(duk_pcall(ctx, 1) == DUK_EXEC_ERROR)\
                {\
                    if(del) write_unlock;\
                    mdb_cursor_close(cursor);\
                    rp_txn_abort(lenv, txn);\
                    RP_THROW(ctx, "%s - error parsing JSON value", fname);\
                }\
                break;\
            case RP_LMDB_CBOR:\
            {\
                void *b = duk_push_fixed_buffer(ctx, (duk_size_t)data.mv_size);\
                memcpy(b, data.mv_data, data.mv_size);\
                duk_cbor_decode(ctx, -1, 0);\
                break;\
            }\
            case RP_LMDB_STRING:\
                duk_push_lstring(ctx, data.mv_data, (duk_size_t)data.mv_size);\
                break;\
    }\
} while(0)


/* Lexicographic comparison of a NUL-terminated string against a raw LMDB
   key, matching LMDB's default byte ordering: memcmp over the common
   length, then the shorter key sorts first.

   strncmp(s, key.mv_data, key.mv_size) is NOT equivalent -- it truncates
   the comparison to the key's length, so a key that is a proper prefix of
   s compares equal to it.  LMDB keys are not NUL terminated, so plain
   strcmp() is not available either. */
static int rp_lmdb_keycmp(const char *s, MDB_val *key)
{
    size_t slen = strlen(s);
    size_t clen = slen < key->mv_size ? slen : key->mv_size;
    int rc = clen ? memcmp(s, key->mv_data, clen) : 0;

    if(rc)
        return rc;
    if(slen < key->mv_size)
        return -1;
    if(slen > key->mv_size)
        return 1;
    return 0;
}

/* Have we walked past endstr and out of the requested range?

   `direction` is strcmp(endstr, startkey): >0 walks forward with
   MDB_NEXT, <0 walks backward with MDB_PREV, and ==0 means the range is
   the single start key, which the forward test terminates immediately. */
static int rp_lmdb_past_end(const char *endstr, MDB_val *key, int direction)
{
    int cmp = rp_lmdb_keycmp(endstr, key);

    if(direction < 0)
        return cmp > 0;   /* reverse: stop once the key sorts before endstr */
    return cmp < 0;       /* forward: stop once the key sorts after endstr */
}

static duk_ret_t get_del(duk_context *ctx, int del, int retvals)
{
    int rc, max=-1, convtype;
    LMDB_ENV *lenv;
    MDB_txn *txn;
    MDB_dbi dbi;
    MDB_cursor *cursor;
    MDB_val key, data;
    int items=0, glob=0;
    const char *s=NULL;
    const char *endstr=NULL;
    const char *fname = "lmdb.get", *dbname;

#define errexit do {\
    mdb_cursor_close(cursor);\
    rp_txn_abort(lenv, txn);\
    if(del) write_unlock;\
    RP_THROW(ctx, "%s - %s\n", fname, rp_mdb_strerror(rc));\
} while(0)

    if (!duk_is_string(ctx, 1))
        RP_THROW(ctx, "%s - second parameter must be a string (keys to retrieve)", fname);

    if (duk_is_number(ctx,2))
    {
        items=duk_get_int(ctx, 2);
    }
    else if (duk_is_string(ctx, 2))
    {
        endstr=duk_rp_utf8_string(ctx, 2);
        if(!strcmp(endstr,"*"))
            glob=1;
    }

    if (endstr && duk_is_number(ctx,3))
    {
        max=duk_get_int(ctx, 3);
        if(max <1) RP_THROW(ctx, "%s - fourth parameter must be a number greater than 0 (maximum number of items to retrieve)", fname);
    }
    duk_push_this(ctx);

    /* 'this' must be on top of stack */
    lenv = get_env(ctx);

    if(del)
    {
        fname="lmdb.del";
        check_no_txn(ctx, lenv, fname);
    }

    convtype = lenv->convtype;
    duk_pop(ctx);

    duk_pop(ctx); //this

    s = duk_rp_utf8_string(ctx, 1);
    key.mv_data=(void*)s;
    key.mv_size=strlen(s);

    rc = get_dbi_idx(ctx, lenv, &dbi, del ? MDB_CREATE : 0, 0, fname, &dbname);
    if(rc == MDB_NOTFOUND && !del)
        RP_THROW(ctx, "%s - error opening database - database '%s' does not exist", fname, dbname);
    if(rc)
        RP_THROW(ctx, "%s - error opening database '%s' - %s", fname, dbname, rp_mdb_strerror(rc));

    if(del)
    {
        write_lock;
        rc = rp_txn_begin_db(lenv, 0, dbname, 1, &dbi, &txn);
    }
    else
        rc = rp_txn_begin_db(lenv, MDB_RDONLY, dbname, 0, &dbi, &txn);

    if(rc)
    {
        if(del)
            write_unlock;
        RP_THROW(ctx, "%s - error beginning transaction - %s", fname, rp_mdb_strerror(rc));
    }

    rc = mdb_cursor_open(txn, dbi, &cursor);
    if(rc)
    {
        rp_txn_abort(lenv, txn);
        if(del)
            write_unlock;
        RP_THROW(ctx, "%s - error opening cursor for database '%s' - %s", fname, dbname, rp_mdb_strerror(rc));
    }

    /* handle glob case */
    if(glob)
    {
        int len=strlen(s);

        if(key.mv_size)
            rc = mdb_cursor_get(cursor, &key, &data, MDB_SET_RANGE);
        else
            rc = mdb_cursor_get(cursor, &key, &data, MDB_FIRST);

        /* MDB_SET_RANGE lands on the first key >= s, which need not carry
           the prefix.  The strncmp() below only guards keys reached by
           MDB_NEXT, so without this the first key is returned -- and on
           the del path deleted -- whenever nothing matches the prefix.
           Treat a non-matching first key as no match at all. */
        if(rc == MDB_SUCCESS && len &&
           ( key.mv_size < (size_t)len || strncmp(s, key.mv_data, len) )
          )
            rc = MDB_NOTFOUND;

        if(rc == MDB_NOTFOUND)
        {
            mdb_cursor_close(cursor);
            rp_txn_abort(lenv, txn);
            if(del)
                write_unlock;
            duk_push_object(ctx);
            return 1;
        }
        else if (rc)
            errexit;

        /* When not returning values there is nothing to preserve, so delete
           straight away.  When returning them, the delete must wait until
           after pushkey/pushval below -- see the comment there. */
        if(del && !retvals)
        {
            rc = mdb_cursor_del(cursor, 0);
            if(rc)
                errexit;
        }

        if(!retvals)
        {
            while(1)
            {
                if(max>0)
                {
                    max--;
                    if(!max)
                        break;
                }
                rc = mdb_cursor_get(cursor, &key, &data, MDB_NEXT);
                if(rc == MDB_NOTFOUND)
                    break;
                else if(rc)
                    errexit;
                if(strncmp(s, key.mv_data, len))
                    break;
                //if(del) currently always true if retvals is 0
                //{
                    rc = mdb_cursor_del(cursor, 0);
                    if(rc)
                        errexit;
                //}
            }
            mdb_cursor_close(cursor);
            rp_txn_commit(lenv, txn);
            if(del)
                write_unlock;
            return 0;
        }

        // implicit if (retvals)
        duk_push_object(ctx);
        /* pushkey/pushval dereference key.mv_data / data.mv_data, which point
           into the b-tree page.  mdb_cursor_del() rewrites that page and
           repositions the cursor, so both must be copied onto the duktape
           stack (which takes its own copy) BEFORE the record is deleted. */
        pushkey;
        pushval;
        if(del)
        {
            rc = mdb_cursor_del(cursor, 0);
            if(rc)
                errexit;
        }
        duk_put_prop(ctx, -3);

        while(1)
        {
            if(max>0)
            {
                max--;
                if(!max)
                    break;
            }
            rc = mdb_cursor_get(cursor, &key, &data, MDB_NEXT);
            if(rc == MDB_NOTFOUND)
                break;
            else if(rc)
                errexit;
            if(strncmp(s, key.mv_data, len))
                break;
            /* copy before deleting -- mdb_cursor_del() invalidates key/data */
            pushkey;
            pushval;
            if(del)
            {
                rc = mdb_cursor_del(cursor, 0);
                if(rc)
                    errexit;
            }
            duk_put_prop(ctx, -3);
        }

        mdb_cursor_close(cursor);
        rp_txn_commit(lenv, txn);
        if(del)
            write_unlock;
        return 1;
    }

    /* non glob cases - start by retrieving the key as given */

    /* An empty key means "from the start" only with a count or an end key.
       Alone it names no record: it must not hand back, or delete, the first
       one to a caller whose key happened to be empty. */
    if(!key.mv_size && !items && !endstr)
    {
        mdb_cursor_close(cursor);
        rp_txn_abort(lenv, txn);
        if(del)
            write_unlock;
        return 0;
    }

    if(key.mv_size)
        rc = mdb_cursor_get(cursor, &key, &data, MDB_SET);
    else
        rc = mdb_cursor_get(cursor, &key, &data, MDB_FIRST);

    if(rc == MDB_NOTFOUND)
    {
        mdb_cursor_close(cursor);
        rp_txn_abort(lenv, txn);
        if(del)
            write_unlock;
        /* return empty object if we asked for more than a single */
        if(items || endstr)
        {
            duk_push_object(ctx);
            return 1;
        }
        /* otherwise returned undefined */
        return 0;
    }
    else if (rc)
        errexit;

    /* Copy this record out before deleting it.  pushkey/pushval dereference
       key.mv_data / data.mv_data, which point into the b-tree page;
       mdb_cursor_del() rewrites that page and moves the cursor on, so reading
       them afterwards yields whatever record slid into the freed slot.  The
       duktape stack takes its own copy, so pushing first is the snapshot. */
    if(retvals)
    {
        pushkey;
        pushval;
        /* stack: [.., key, val] */
    }

    if(del)
    {
        /* found and delete requested, so delete */
        rc = mdb_cursor_del(cursor, 0);
        if(rc)
            errexit;
    }

    /* now check for an end string or a range number */
    if(retvals)
    {
        if(items)
        {
            int i=1, flag=MDB_NEXT;
            if(items<0)
            {
                flag = MDB_PREV;
                items *= -1;
            }
            duk_push_object(ctx);
            /* [.., key, val, obj] -> [.., obj, key, val] */
            duk_pull(ctx, -3);
            duk_pull(ctx, -3);
            duk_put_prop(ctx, -3);
            while(i<items)
            {
                rc = mdb_cursor_get(cursor, &key, &data, flag);
                if(rc == MDB_NOTFOUND)
                    break;
                else if(rc)
                    errexit;
                /* copy before deleting -- mdb_cursor_del() invalidates key/data */
                pushkey;
                pushval;
                if(del)
                {
                    rc = mdb_cursor_del(cursor, 0);
                    if(rc)
                        errexit;
                }
                duk_put_prop(ctx, -3);
                i++;
            }
        }
        else if (endstr)
        {
            int flag=MDB_NEXT, direction=0;

            duk_push_object(ctx);
            /* [.., key, val, obj] -> [.., obj, key, val] */
            duk_pull(ctx, -3);
            duk_pull(ctx, -3);
            duk_put_prop(ctx, -3);
            direction = strcmp(endstr,s);
            if (direction<0)
                flag = MDB_PREV;

            while(1)
            {
                if(max>0)
                {
                    max--;
                    if(!max)
                        break;
                }
                rc = mdb_cursor_get(cursor, &key, &data, flag);
                if(rc == MDB_NOTFOUND)
                    break;
                else if(rc)
                    errexit;

                if(rp_lmdb_past_end(endstr, &key, direction))
                    break;
                /* copy before deleting -- mdb_cursor_del() invalidates key/data */
                pushkey;
                pushval;
                if(del)
                {
                    rc = mdb_cursor_del(cursor, 0);
                    if(rc)
                        errexit;
                }
                duk_put_prop(ctx, -3);
            }
        }
        else
        {
            /* single key: only the value is returned, so drop the key copied
               above -- stack [.., key, val] -> [.., val] */
            duk_remove(ctx, -2);
        }
    }
    else
    {
        /* deleting without returning values */
        if(items)
        {
            int i=1, flag=MDB_NEXT;
            if(items<0)
            {
                flag = MDB_PREV;
                items *= -1;
            }
            while(i<items)
            {
                rc = mdb_cursor_get(cursor, &key, &data, flag);
                if(rc == MDB_NOTFOUND)
                    break;
                else if(rc)
                    errexit;
                //if(del) currently can only ask for no retval from del
                //{
                    rc = mdb_cursor_del(cursor, 0);
                    if(rc)
                        errexit;
                //}
                i++;
            }
        }
        else if (endstr)
        {
            int flag=MDB_NEXT, direction=0;

            direction = strcmp(endstr,s);
            if (direction<0)
                flag = MDB_PREV;

            while(1)
            {
                if(max>0)
                {
                    max--;
                    if(!max)
                        break;
                }
                rc = mdb_cursor_get(cursor, &key, &data, flag);
                if(rc == MDB_NOTFOUND)
                    break;
                else if(rc)
                    errexit;
                if(rp_lmdb_past_end(endstr, &key, direction))
                    break;
                if(del)
                {
                    rc = mdb_cursor_del(cursor, 0);
                    if(rc)
                        errexit;
                }
            }
        }
    }

    mdb_cursor_close(cursor);
    rp_txn_commit(lenv, txn);
    if(del)
        write_unlock;
    return (duk_ret_t)retvals;
}

duk_ret_t duk_rp_lmdb_get(duk_context *ctx)
{
    return get_del(ctx, 0, 1);
}

duk_ret_t duk_rp_lmdb_del(duk_context *ctx)
{
    duk_idx_t i=2;
    int retvals=0;
    for(;i<5;i++)
    {
        if(duk_is_boolean(ctx, i))
        {
            retvals=duk_get_boolean(ctx, i);
            duk_remove(ctx, i);
            break;
        }
    }
    return get_del(ctx, 1, retvals);
}

int rp_mkdir_parent(const char *path, mode_t mode);

duk_ret_t duk_rp_lmdb_close(duk_context *ctx)
{
    LMDB_ENV *lenv;
    int rc;

    duk_push_this(ctx);
    lenv = get_env(ctx);
    duk_pop(ctx);

    if((rc = gate_exclusive_begin(lenv)))
        RP_THROW(ctx, "lmdb.close - %s", gate_error(rc));

    if(lenv->env)
    {
        dbi_forget_all(lenv);
        mdb_env_close(lenv->env);
        lenv->env=NULL;
    }

    gate_exclusive_end(lenv);
    return 0;
}

/* Cursor Get Operations, stored in new Lmdb.init() below */

#define pushcop(name,type) do{\
    duk_push_string(ctx, (name));\
    duk_push_uint(ctx, (type));\
    duk_def_prop(ctx, -3, DUK_DEFPROP_HAVE_VALUE |DUK_DEFPROP_CLEAR_WC);\
} while(0);

/* this must be on top of stack */
static void push_cursor_ops(duk_context *ctx)
{
    pushcop("op_first",    MDB_FIRST);
    pushcop("op_current",  MDB_GET_CURRENT);
    pushcop("op_last",     MDB_LAST);
    pushcop("op_next",     MDB_NEXT);
    pushcop("op_prev",     MDB_PREV);
    pushcop("op_set",      MDB_SET);
    pushcop("op_setRange", MDB_SET_RANGE);
}

/* low level txn functions */

/* the process that began the transaction object at `idx' */
static pid_t txn_pid(duk_context *ctx, duk_idx_t idx)
{
    pid_t pid;
    duk_get_prop_string(ctx, idx, DUK_HIDDEN_SYMBOL("txn_pid"));
    pid = (pid_t)duk_get_int(ctx, -1);
    duk_pop(ctx);
    return pid;
}

static MDB_txn * txn_pointer(duk_context *ctx, duk_idx_t idx)
{
    MDB_txn *txn;
    duk_get_prop_string(ctx, idx, DUK_HIDDEN_SYMBOL("txn"));
    txn = duk_get_pointer(ctx, -1);
    duk_pop(ctx);
    return txn;
}

/* the open transaction of the object at `this_idx', for use by this thread */
static MDB_txn * get_txn(duk_context *ctx, duk_idx_t this_idx)
{
    MDB_txn * txn;
    int owner;

    this_idx = duk_normalize_index(ctx, this_idx);
    txn = txn_pointer(ctx, this_idx);
    if(txn == NULL)
        RP_THROW(ctx, "lmdb.transaction - transaction has already been closed (or other error)");

    if(txn_pid(ctx, this_idx) != getpid())
        RP_THROW(ctx, "lmdb.transaction - the transaction belongs to another process (it was begun before a fork)");

    duk_get_prop_string(ctx, this_idx, DUK_HIDDEN_SYMBOL("txn_thread"));
    owner = duk_get_int(ctx, -1);
    duk_pop(ctx);
    if(owner != get_thread_num())
        RP_THROW(ctx, "lmdb.transaction - the transaction belongs to another thread");

    return txn;
}

/*
    get_dbi must be called before getting
    any parameters, because it checks idx 0
    for the dbi object, and removes it if there.
*/

static MDB_dbi get_dbi(duk_context *ctx, duk_idx_t this_idx)
{
    MDB_dbi dbi;
    if(duk_is_object(ctx,0) && duk_has_prop_string(ctx, 0, DUK_HIDDEN_SYMBOL("dbi")) )
    {
        LMDB_ENV *lenv;
        const char *dbname;
        int rc;

        duk_push_this(ctx);
        lenv = get_env(ctx);
        duk_pop(ctx);
        /* the transaction was begun on this environment; the name finds the
           handle, wherever and whenever the object was made */
        rc = get_dbi_idx(ctx, lenv, &dbi, 0, 0, "transaction", &dbname);
        if(rc)
            RP_THROW(ctx, "transaction - error opening database '%s' - %s", dbname, rp_mdb_strerror(rc));
        duk_remove(ctx, 0);
        return dbi;
    }

    duk_get_prop_string(ctx, this_idx, DUK_HIDDEN_SYMBOL("dbi"));
    dbi = (MDB_dbi) REQUIRE_NUMBER(ctx, -1, "transaction - Error retrieving opened database");
    duk_pop(ctx);
    return dbi;
}

/* this must be on top of stack */
static void clean_txn(duk_context *ctx, MDB_txn *txn, int commit)
{
    MDB_cursor *cursor;
    int rc=0;
    LMDB_ENV *lenv;

    /* Finalizers run after the cleanup functions.
       don't do anything if we've already run duk_rp_lmdb_cleanup */

    if(lmdb_destroyed)
        return;

    if( duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("refbuffers")) )
    {
        duk_uarridx_t i=0, len = duk_get_length(ctx, -1);
        while(i<len)
        {
            duk_get_prop_index(ctx, -1, i);
            duk_config_buffer(ctx, -1, NULL, 0);
            duk_pop(ctx);
            i++;
        }
    }
    duk_pop(ctx);

    /* Free the cursors, if any.
       This MUST happen before mdb_txn_commit/abort below: for a read/write
       transaction LMDB frees the txn's cursors automatically on commit/abort,
       so closing them afterward double-frees the same pointers (heap abort).
       Closing them here, while the txn is still live, unlinks each cursor from
       the txn so commit/abort won't touch them. Safe for read-only txns too. */
    duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("cursors"));
    duk_enum(ctx, -1, 0);
    while(duk_next(ctx, -1, 1))
    {
        cursor = (MDB_cursor *)duk_get_pointer(ctx, -1);
        mdb_cursor_close(cursor);
        duk_pop_2(ctx);
    }
    duk_pop_2(ctx);

    lenv = get_env(ctx);

    /* a finalizer may run on another thread: release the owner's count */
    duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("txn_thread"));
    int owner = duk_get_int(ctx, -1);
    duk_pop(ctx);

    if(commit)
        rc = mdb_txn_commit(txn);
    else
        mdb_txn_abort(txn);
    gate_leave_for(lenv, owner);

    /* txn is complete and invalid. Mark it as such. */
    duk_push_pointer(ctx, (void*)NULL);
    duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("txn"));

    if(rc)
        RP_THROW(ctx, "transaction.commit - error committing data: (%d) %s\n", rc, rp_mdb_strerror(rc));
}


/* End the transaction of the object on top of the stack, if it still has
   one.  This is the finalizer too, so it does not complain: in a forked
   child, the parent's transaction is left alone. */
static void txn_end(duk_context *ctx, int commit)
{
    MDB_txn *txn = txn_pointer(ctx, -1);

    if(!txn || txn_pid(ctx, -1) != getpid())
        return;

    /* mark it first, so a failed commit is not ended twice */
    duk_push_pointer(ctx, (void*)NULL);
    duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("txn"));
    clean_txn(ctx, txn, commit);
}

/* the finalizers: 'this' is on top of the stack */
duk_ret_t duk_rp_lmdb_txn_abort_(duk_context *ctx)
{
    txn_end(ctx, 0);
    return 0;
}

duk_ret_t duk_rp_lmdb_txn_commit_(duk_context *ctx)
{
    txn_end(ctx, 1);
    return 0;
}

duk_ret_t duk_rp_lmdb_txn_abort(duk_context *ctx)
{
    duk_push_this(ctx);
    get_txn(ctx, -1);       /* throws unless this thread may end it */
    txn_end(ctx, 0);
    return 0;
}

duk_ret_t duk_rp_lmdb_txn_commit(duk_context *ctx)
{
    duk_push_this(ctx);
    get_txn(ctx, -1);
    txn_end(ctx, 1);
    return 0;
}

duk_ret_t duk_rp_lmdb_txn_put(duk_context *ctx)
{
    int rc;
    MDB_txn *txn;
    MDB_dbi dbi;
    MDB_val key, val;
    duk_size_t sz;

    duk_push_this(ctx);
    txn = get_txn(ctx, -1);
    dbi = get_dbi(ctx, -1);

    if(!duk_is_object(ctx,0))
    {
        if(duk_is_object(ctx, 1))
            duk_cbor_encode(ctx, 1, 0);

        key.mv_data = (void *) REQUIRE_STR_OR_BUF(ctx, 0, &sz, "transaction.put - first parameter must be a String or Buffer (key)");
        key.mv_size=(size_t)sz;

        val.mv_data = (void *) REQUIRE_STR_OR_BUF(ctx, 1, &sz, "transaction.put - second parameter must be a String, Buffer or Object (value)");
        val.mv_size=(size_t)sz;

        rc = mdb_put(txn, dbi, &key, &val, 0);
        if(rc)
        {
            RP_THROW(ctx, "transaction.put failed - %s", rp_mdb_strerror(rc));
        }
        return 0;
    }
    else
    {
        duk_enum(ctx, 0,0);
        while (duk_next(ctx, -1, 1))
        {
            const char *s=NULL;

            if(duk_is_object(ctx, -1))
                duk_cbor_encode(ctx, -1, 0);

            s = (const char *)REQUIRE_STR_OR_BUF(ctx, -1, &sz, "transaction.put - Value to store must be a Buffer, String or Object");
            val.mv_data = (void*)s;
            val.mv_size = (size_t)sz;

            s = duk_rp_utf8_string(ctx, -2);
            key.mv_data = (void*)s;
            key.mv_size = strlen(s);

            rc = mdb_put(txn, dbi, &key, &val, 0);
            if(rc)
            {
                RP_THROW(ctx, "transaction.put failed - %s", rp_mdb_strerror(rc));
            }
            duk_pop_2(ctx);
        }
    }

    return 0;
}

/* get a single value from the db */
duk_ret_t duk_rp_lmdb_txn_get(duk_context *ctx)
{
    int rc;
    MDB_txn *txn;
    MDB_dbi dbi;
    MDB_val key, val;
    duk_size_t ksz;

    duk_push_this(ctx);
    txn = get_txn(ctx, -1);
    dbi = get_dbi(ctx, -1);

    key.mv_data = (void *) REQUIRE_STR_OR_BUF(ctx, 0, &ksz, "transaction.get - first parameter must be a string or buffer (key)");
    key.mv_size=(duk_size_t)ksz;


    rc = mdb_get(txn, dbi, &key, &val);

    if(rc == MDB_NOTFOUND)
        return 0;

    if(rc)
    {
        RP_THROW(ctx, "transaction.get failed - %s", rp_mdb_strerror(rc));
    }

    if(duk_get_boolean_default(ctx, 1, 0))
    {
        duk_push_lstring(ctx, (const char*) val.mv_data, (duk_size_t)val.mv_size);
    }
    else
    {
        void *data=duk_push_fixed_buffer(ctx, (duk_size_t)val.mv_size);
        memcpy(data, val.mv_data, val.mv_size);
    }
    return 1;
}

/* get a single value from the db by reference*/
duk_ret_t duk_rp_lmdb_txn_get_ref(duk_context *ctx)
{
    int rc;
    MDB_txn *txn;
    MDB_dbi dbi;
    MDB_val key, val;
    duk_size_t ksz;
    duk_uarridx_t i=0;

    duk_push_this(ctx);

    txn = get_txn(ctx, -1);
    dbi = get_dbi(ctx, -1);

    key.mv_data = (void *) REQUIRE_STR_OR_BUF(ctx, 0, &ksz, "transaction.get - first parameter must be a string or buffer (key)");
    key.mv_size=(duk_size_t)ksz;


    rc = mdb_get(txn, dbi, &key, &val);

    if(rc == MDB_NOTFOUND)
        return 0;

    if(rc)
    {
        RP_THROW(ctx, "transaction.get failed - %s", rp_mdb_strerror(rc));
    }

    duk_push_external_buffer(ctx);
    duk_config_buffer(ctx, -1, val.mv_data, (duk_size_t)val.mv_size);
    duk_dup(ctx, -1);

    /* stash it away in 'this' so we can reconfigure to 0 after tnx closes */
    if( !duk_get_prop_string(ctx, -3, DUK_HIDDEN_SYMBOL("refbuffers")) )
    {
        duk_pop(ctx);
        duk_push_array(ctx);
        duk_dup(ctx, -1);
        duk_put_prop_string(ctx, -5, DUK_HIDDEN_SYMBOL("refbuffers"));
    }
    else
        i = duk_get_length(ctx, -1);
    // [ this, buffer, buffer, ref_array]
    duk_pull(ctx, -2); // [ this, buffer, ref_array, buffer]
    duk_put_prop_index(ctx, -2, i); //[ this, buffer, ref_array]
    duk_pop(ctx); // [ this, buffer ]

    return 1;
}

/* delete a single value from the db */
duk_ret_t duk_rp_lmdb_txn_del(duk_context *ctx)
{
    int rc;
    MDB_txn *txn;
    MDB_dbi dbi;
    MDB_val key;
    duk_size_t ksz;

    duk_push_this(ctx);
    txn = get_txn(ctx, -1);
    dbi = get_dbi(ctx, -1);

    key.mv_data = (void *) REQUIRE_STR_OR_BUF(ctx, 0, &ksz, "transaction.del - first parameter must be a string or buffer (key)");
    key.mv_size=(duk_size_t)ksz;


    rc = mdb_del(txn, dbi, &key, NULL);

    if(rc == MDB_NOTFOUND)
    {
        duk_push_false(ctx);
        return 1;
    }

    if(rc)
    {
        RP_THROW(ctx, "transaction.del failed - %s", rp_mdb_strerror(rc));
    }

    duk_push_true(ctx);
    return 1;
}

inline static MDB_cursor *get_cursor(duk_context *ctx, MDB_dbi dbi, duk_idx_t this_idx)
{
    MDB_cursor *cursor;

    this_idx = duk_normalize_index(ctx, this_idx);

    duk_get_prop_string(ctx, this_idx, DUK_HIDDEN_SYMBOL("cursors"));
    duk_push_int(ctx, (int)dbi);
    duk_get_prop(ctx, -2);

    cursor = (MDB_cursor *)duk_get_pointer(ctx, -1);
    duk_pop(ctx);

    if(!cursor)
    {
        int rc;
        MDB_txn *txn = get_txn(ctx, this_idx);

        rc = mdb_cursor_open(txn, dbi, &cursor);
        if(rc)
            RP_THROW(ctx, "transaction - error opening new cursor");

        duk_push_int(ctx, (int)dbi);
        duk_push_pointer(ctx, (void*)cursor);
        duk_put_prop(ctx, -3);
    }
    duk_pop(ctx);
    return cursor;
}

duk_ret_t duk_rp_lmdb_cursor_get(duk_context *ctx)
{
    MDB_val val={0}, key = {0};
    duk_size_t ksz;
    int op, rc, key_is_string=0, val_is_string=0;
    duk_idx_t val_idx, obj_idx, nxt_idx;
    MDB_dbi dbi;
    MDB_cursor *cursor;

    duk_push_this(ctx);
    dbi = get_dbi(ctx, -1);
    cursor = get_cursor(ctx, dbi, -1);

    op = REQUIRE_INT(ctx, 0, "transaction.cursorGet - first parameter must be a lmdb.op_* value");
    nxt_idx=1;
    if(!duk_is_undefined(ctx, nxt_idx) && !duk_is_boolean(ctx, nxt_idx))
    {
        key.mv_data = (void *) REQUIRE_STR_OR_BUF(ctx, nxt_idx, &ksz, "transaction.cursorGet - second parameter must be a String or Buffer (key)");
        key.mv_size=(duk_size_t)ksz;
        nxt_idx++;
    }

    if(!duk_is_undefined(ctx, nxt_idx))
    {
        key_is_string = REQUIRE_BOOL(ctx, nxt_idx, "transaction.cursorGet - parameter %d must be a Boolean(key_is_string)", (int)nxt_idx+1);
    }

    nxt_idx++;
    if(!duk_is_undefined(ctx, nxt_idx))
    {
        val_is_string = REQUIRE_BOOL(ctx, nxt_idx, "transaction.cursorGet - parameter %d must be a Boolean(val_is_string)", (int)nxt_idx+1);
    }

    rc = mdb_cursor_get(cursor, &key, &val, op);
    duk_push_object(ctx);

    if(rc == MDB_NOTFOUND || !key.mv_size)
        return 1; //return empty object
    else if (rc)
        RP_THROW(ctx, "transaction.cursorGet - %s", rp_mdb_strerror(rc));

    obj_idx = duk_normalize_index(ctx, -1);

    if(val_is_string)
        duk_push_lstring(ctx, (const char*)val.mv_data, (duk_size_t)val.mv_size);
    else
    {
        void *p  = duk_push_fixed_buffer(ctx, (duk_size_t)val.mv_size);
        memcpy(p, val.mv_data, val.mv_size);
    }
    val_idx = duk_normalize_index(ctx, -1);

    if(key_is_string)
    {
        duk_push_lstring(ctx, (const char*)key.mv_data, (duk_size_t)key.mv_size);
    }
    else
    {
        void *p  = duk_push_fixed_buffer(ctx, (duk_size_t)key.mv_size);
        memcpy(p, key.mv_data, key.mv_size);
    }

    duk_put_prop_string(ctx, obj_idx, "key");
    duk_pull(ctx, val_idx);
    duk_put_prop_string(ctx, obj_idx, "value");

    return 1;
}

duk_ret_t duk_rp_lmdb_cursor_next_prev(duk_context *ctx, int isprev)
{
    MDB_val val={0}, key = {0};
    int op, rc, key_is_string=0, val_is_string=0;
    duk_idx_t val_idx, obj_idx;
    MDB_dbi dbi;
    MDB_cursor *cursor;

    duk_push_this(ctx);
    dbi = get_dbi(ctx, -1);
    cursor = get_cursor(ctx, dbi, -1);

    if(isprev)
        op = MDB_PREV;
    else
        op = MDB_NEXT;

    if(!duk_is_undefined(ctx, 0))
    {
        key_is_string = REQUIRE_BOOL(ctx, 0, "transaction.cursorNext - first parameter must be a Boolean(key_is_string)");
    }

    if(!duk_is_undefined(ctx, 1))
    {
        val_is_string = REQUIRE_BOOL(ctx, 1, "transaction.cursorNext - second parameter must be a Boolean(val_is_string)");
    }

    rc = mdb_cursor_get(cursor, &key, &val, op);
    duk_push_object(ctx);

    if(rc == MDB_NOTFOUND || !key.mv_size)
        return 0; //return undefined
    else if (rc)
        RP_THROW(ctx, "transaction.cursorNext - %s", rp_mdb_strerror(rc));

    obj_idx = duk_normalize_index(ctx, -1);

    if(val_is_string)
        duk_push_lstring(ctx, (const char*)val.mv_data, (duk_size_t)val.mv_size);
    else
    {
        void *p  = duk_push_fixed_buffer(ctx, (duk_size_t)val.mv_size);
        memcpy(p, val.mv_data, val.mv_size);
    }
    val_idx = duk_normalize_index(ctx, -1);

    if(key_is_string)
    {
        duk_push_lstring(ctx, (const char*)key.mv_data, (duk_size_t)key.mv_size);
    }
    else
    {
        void *p  = duk_push_fixed_buffer(ctx, (duk_size_t)key.mv_size);
        memcpy(p, key.mv_data, key.mv_size);
    }

    duk_put_prop_string(ctx, obj_idx, "key");
    duk_pull(ctx, val_idx);
    duk_put_prop_string(ctx, obj_idx, "value");

    return 1;
}

duk_ret_t duk_rp_lmdb_cursor_next(duk_context *ctx)
{
    return duk_rp_lmdb_cursor_next_prev(ctx, 0);
}

duk_ret_t duk_rp_lmdb_cursor_prev(duk_context *ctx)
{
    return duk_rp_lmdb_cursor_next_prev(ctx, 1);
}


duk_ret_t duk_rp_lmdb_cursor_put(duk_context *ctx)
{
    MDB_val val={0}, key = {0};
    duk_size_t sz;
    int rc;
    MDB_dbi dbi;
    MDB_cursor *cursor;

    duk_push_this(ctx);
    dbi = get_dbi(ctx, -1);
    cursor = get_cursor(ctx, dbi, -1);

    key.mv_data = (void *) REQUIRE_STR_OR_BUF(ctx, 0, &sz, "transaction.cursorPut - first parameter must be a String or Buffer (key)");
    key.mv_size=(duk_size_t)sz;

    if(duk_is_object(ctx, 1))
        duk_cbor_encode(ctx, 1, 0);

    val.mv_data = (void *) REQUIRE_STR_OR_BUF(ctx, 1, &sz, "transaction.cursorPut - second parameter must be a String or Buffer (value)");
    val.mv_size=(duk_size_t)sz;

    rc = mdb_cursor_put(cursor, &key, &val, 0);

    if (rc)
        RP_THROW(ctx, "transaction.cursorPut - %s", rp_mdb_strerror(rc));

    return 0;
}

duk_ret_t duk_rp_lmdb_cursor_del(duk_context *ctx)
{
    int rc;
    MDB_dbi dbi;
    MDB_cursor *cursor;

    duk_push_this(ctx);
    dbi = get_dbi(ctx, -1);
    cursor = get_cursor(ctx, dbi, -1);

    rc = mdb_cursor_del(cursor, 0);

    if (rc)
        RP_THROW(ctx, "transaction.cursorDel - %s", rp_mdb_strerror(rc));

    return 0;
}

/* open each database in its own transaction. */
/* if the value at rc_p is not NULL, set rc, return 0 instead of throwing error */
static MDB_dbi open_dbi(duk_context *ctx, LMDB_ENV *lenv, const char *name, unsigned int flag, int *rc_p)
{
    int rc;
    MDB_dbi dbi = 0;

    // the default db in rampart is "default"
    // the lmdb default/null db is reserved for db names, since that is where
    // they are stored and there is no easy way to distinguish a key=dbname
    // vs key=datat
    if(!name || *name=='\0')
        name="default";
    else if(!strcmp(name,"lmdb default"))
        name=NULL;

    rc = dbi_resolve(lenv, name, flag == MDB_CREATE, &dbi);
    if(rc_p)
        *rc_p = rc;
    if(rc)
    {
        if(rc_p)
            return 0;
        RP_THROW(ctx, "lmdb.openDb - error opening \"%s\" - %s", name, rp_mdb_strerror(rc));
    }
    return dbi;
}

duk_ret_t duk_rp_lmdb_open_db(duk_context *ctx)
{
    LMDB_ENV *lenv;
    MDB_dbi dbi;
    const char *db;
    unsigned int flag = 0;

    duk_push_this(ctx);
    lenv = get_env(ctx);

    if(duk_is_undefined(ctx,0) || duk_is_null(ctx,0))
        db = "default";
    else
        db = REQUIRE_UTF8(ctx, 0, "lmdb.open_db - parameter must be a string (database name)");

    if( db && !strlen(db))
        db="default";

    if(duk_get_boolean_default(ctx, 1, 0))
        flag = MDB_CREATE;

    dbi = open_dbi(ctx, lenv, db, flag, NULL);

    duk_push_object(ctx);
    duk_push_uint(ctx, dbi);
    duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("dbi"));

    duk_push_string(ctx, db);
    duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("db"));

    duk_push_int(ctx, (int)getpid());
    duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("pid"));

    return 1;
}


/* new txn */
duk_ret_t duk_rp_lmdb_new_txn(duk_context *ctx)
{
    LMDB_ENV *lenv=NULL;
    MDB_txn *txn=NULL;
    MDB_dbi dbi;
    const char *db=NULL;
    int rw=0, rc;

    /* allow call to transaction() with "new lmdb.transaction()" only */
    if (!duk_is_constructor_call(ctx))
    {
        return DUK_RET_TYPE_ERROR;
    }

    //allow a boolean as the sole parameter for default db
    if(duk_is_boolean(ctx, 0) && ( duk_is_undefined(ctx, 1) || duk_is_boolean(ctx, 1) ) )
    {
                          // [ bool1, [bool2|undefined], undefined ]
        duk_pull(ctx, 0); // [ [bool2|undefined], undefined, bool1 ]
        duk_pull(ctx, 0); // [ undefined, bool1, [bool2|undefined] ]
    }

    duk_push_this(ctx);

    lenv = get_env(ctx);

    if(!lenv->env)
        RP_THROW(ctx, "lmdb.transaction - cannot proceed, database was closed");

    if(lenv->pid != getpid())
        RP_THROW(ctx, "lmdb.transaction - transaction was opened in a different process and cannot be used");

    check_no_txn(ctx, lenv, "lmdb.transaction");


    if(duk_is_object(ctx,0) && duk_has_prop_string(ctx, 0, DUK_HIDDEN_SYMBOL("dbi")) )
    {
        duk_get_prop_string(ctx, 0, DUK_HIDDEN_SYMBOL("db"));
        db = duk_rp_utf8_string(ctx, -1);
        duk_pop(ctx);

        dbi = open_dbi(ctx, lenv, db, 0, NULL); //we assume it exists.
    }
    else if (duk_is_undefined(ctx, 0) || duk_is_null(ctx, 0) )
    {
        db="default";
        dbi = open_dbi(ctx, lenv, db, 0, &rc);
    }
    else
    {
        db = REQUIRE_UTF8(ctx, 0, "lmdb.transaction - first parameter must be a string or dbi object (the database from the current database environment to use)");

        if(*db =='\0')
            db="default";

        dbi = open_dbi(ctx, lenv, db, 0, &rc);
        if(rc == MDB_NOTFOUND)
            dbi = open_dbi(ctx, lenv, db, MDB_CREATE, NULL);

    }
    rw = REQUIRE_BOOL(ctx, 1, "lmdb.transaction - second parameter must be a boolean (false for readonly; true for readwrite)");

    /* a place for {dbi:cursor} pairs */
    duk_push_object(ctx);
    duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("cursors"));

    if(rw)
    {
        //write_lock;
        rc = rp_txn_begin_db(lenv, 0, db, 0, &dbi, &txn);
        //write_unlock;
    }
    else
        rc = rp_txn_begin_db(lenv, MDB_RDONLY, db, 0, &dbi, &txn);

    if(rc)
    {
        RP_THROW(ctx, "lmdb.transaction - error beginning transaction - %s", rp_mdb_strerror(rc));
    }

    duk_push_pointer(ctx, (void*)txn);
    duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("txn"));
    duk_push_int(ctx, (int)getpid());
    duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("txn_pid"));
    duk_push_int(ctx, get_thread_num());
    duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("txn_thread"));

    duk_push_int(ctx, (int)dbi);
    duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("dbi"));

    /* by default, abort if not committed */
    if(duk_get_boolean_default(ctx, 2, 0))
        duk_push_c_function(ctx, duk_rp_lmdb_txn_commit_, 1);
    else
        duk_push_c_function(ctx, duk_rp_lmdb_txn_abort_, 1);
    duk_set_finalizer(ctx, -2);

    return 0;
}

/* **************************************************
   Lmdb.init("/database/path") constructor:

   var lmdb=new Lmdb.init("/database/path");
   var lmdb=new Lmdb.init("/database/path",true); //create db if not exists

   ************************************************** */
duk_ret_t duk_rp_lmdb_constructor(duk_context *ctx)
{
    const char *dbpath=NULL;
    size_t mapsize=16 * 1048576;
    unsigned int openflags=0, rp_flags=0;
    int convtype=RP_LMDB_BUFFER;
    int maxdbs=256, create=0;
    char rdbpath[PATH_MAX];
    LMDB_ENV *lenv = NULL;
    duk_idx_t obj_idx=-1, bool_idx=-1, str_idx = -1, i=0;

//    if(!main_ctx)
//        main_ctx=ctx;//WTF -- Uh, no, no, no -- a thousand times no

    /* allow call to init() with "new Lmdb.init()" only */
    if (!duk_is_constructor_call(ctx))
    {
        return DUK_RET_TYPE_ERROR;
    }
    /* a function to be run when rampart exits */
    lmdb_exit_register();
    /*
     if init("/db/path",true), we will
     create the db if it does not exist
  */

    for (i=0;i<3;i++)
    {
        if(duk_is_string(ctx, i))
        {
            if(str_idx > -1)
                RP_THROW(ctx,"Lmdb.init - only one argument can be a String");
            str_idx=i;
        }
        else if(duk_is_boolean(ctx, i))
        {
            if(bool_idx > -1)
                RP_THROW(ctx,"Lmdb.init - only one argument can be a Boolean");
            bool_idx=i;
        }
        else if (duk_is_object(ctx, i) && !duk_is_array(ctx, i) && !duk_is_function(ctx, i))
        {
            if(obj_idx > -1)
                RP_THROW(ctx,"Lmdb.init - only one argument can be an Object");
            obj_idx=i;
        }
    }

    if(str_idx > -1)
        dbpath = duk_rp_utf8_string(ctx, str_idx);
    else
        RP_THROW(ctx, "new Lmdb.init() requires a string (database environment location) for one of its arguments" );

    if (bool_idx>-1 && duk_get_boolean(ctx, 1) != 0)
    {
        create = 1;
        mode_t mode=0755;
        int ret = rp_mkdir_parent(dbpath, mode);
        if(ret==-1)
            RP_THROW(ctx, ": lmdb.init - error creating directory: %s", strerror(errno));
    }

    dbpath = realpath(dbpath, rdbpath);
    if(!dbpath)
        RP_THROW(ctx, "lmdb.init - error opening database at '%s': %s", duk_get_string(ctx, str_idx), strerror(errno));

    // if noCreate, check for db file, if dir exists.
    if(!create) {
        char fn[] = "data.mdb";
        char dbfile[strlen(dbpath) + strlen(fn) + 2];
        struct stat sb;

        strcpy(dbfile, dbpath);
        strcat(dbfile, "/");
        strcat(dbfile, fn);

        if (stat(dbfile, &sb) == -1)
            RP_THROW(ctx, "lmdb.init - error opening database file at '%s': %s", dbfile, strerror(errno));
    }

#define check_set_flag(propname, flagname) do{\
    if(duk_get_prop_string(ctx, obj_idx, propname)){\
        if(duk_is_boolean(ctx, -1)) {\
            if(duk_get_boolean(ctx, -1))\
                openflags |= flagname;\
        }\
        else RP_THROW(ctx,"lmdb.init - option %s must be a boolean", propname);\
    }\
    duk_pop(ctx);\
} while(0)

    if(obj_idx > -1)
    {

        check_set_flag("noMetaSync", MDB_NOMETASYNC);
        check_set_flag("noSync", MDB_NOSYNC);
        check_set_flag("mapAsync", MDB_MAPASYNC);
        check_set_flag("noReadAhead", MDB_NORDAHEAD);
        check_set_flag("writeMap", MDB_WRITEMAP);

        if(duk_get_prop_string(ctx, obj_idx, "growOnPut"))
        {
            if( REQUIRE_BOOL(ctx, -1, "lmdb.init - option growOnPut must be a Boolean"))
                rp_flags |= GROW_ON_PUT;
        }
        duk_pop(ctx);

        if(duk_get_prop_string(ctx, obj_idx, "mapSize"))
        {
            double ms = REQUIRE_NUMBER(ctx, -1, "lmdb.init - option mapSize must be a positive number >= 1.0 (map/db size in Mb)");
            if(ms < 1.0)
                RP_THROW(ctx, "lmdb.init - option mapSize must be a positive number >= 1.0 (map/db size in Mb)");
            mapsize = (size_t)(1048576.0 * ms);
        }
        duk_pop(ctx);

        if(duk_get_prop_string(ctx, obj_idx, "conversion"))
        {
            const char *conv = REQUIRE_STRING(ctx, -1, "lmdb.init - option conversion must be a string('JSON'|'CBOR'|'String'|'Buffer')");
            if(!strcasecmp(conv,"json"))
                convtype=RP_LMDB_JSON;
            else if(!strcasecmp(conv,"cbor"))
                convtype=RP_LMDB_CBOR;
            else if(!strcasecmp(conv,"string"))
                convtype=RP_LMDB_STRING;
            else if(!strcasecmp(conv,"buffer"))
                convtype=RP_LMDB_BUFFER;
            else
                RP_THROW(ctx, "lmdb.init - option conversion must be one of 'JSON', 'CBOR', 'String' or 'Buffer'");
        }

        if (duk_get_prop_string(ctx, obj_idx, "maxDbs"))
        {
            maxdbs=REQUIRE_POSINT(ctx, -1, "lmdb.init - option maxDbs must be a positive number (Max number of named databases)");
            maxdbs++; //apparently this included the default unnamed db, despite the docs.
            duk_pop(ctx);
        }
    }

    duk_push_this(ctx);

    //  Check if this db has been opened before, on any thread.  The lock is
    //  held until it is open, so two threads cannot both open it.
    pthread_mutex_lock(&env_open_lock);
    env_open_held = 1;
    for (ENV_NODE *n = env_list; n; n = n->next)
        if (!strcmp(n->lenv->dbpath, dbpath))
        {
            lenv = n->lenv;
            break;
        }
    if(lenv)
    {
        // we've got a live one.
        duk_push_pointer(ctx, (void *) lenv);
        duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("lenv"));
        // reopen if null/closed
        if(!lenv->env || lenv->pid != getpid())
        {
            lenv->pid       = getpid();
            lenv->openflags = openflags;
            lenv->rp_flags =  rp_flags;
            lenv->mapsize   = mapsize;
            lenv->maxdbs    = maxdbs;
            lenv->convtype  = convtype;
            lenv = redo_env(ctx, lenv);
        }
    }
    else
    {
        REMALLOC(lenv, sizeof(LMDB_ENV));
        memset(lenv, 0, sizeof(LMDB_ENV));
        gate_init(lenv);
        lenv->dbpath    = strdup(dbpath);
        lenv->pid       = getpid();
        lenv->openflags = openflags;
        lenv->rp_flags =  rp_flags;
        lenv->mapsize   = mapsize;
        lenv->maxdbs    = maxdbs;
        lenv->convtype  = convtype;
        lenv->env       = NULL;

        //lenv->rp_lock=RP_MINIT(&lenv->lock);
        //RPTHR_SET(lenv->rp_lock, RPTHR_LOCK_FLAG_JSFIN); //lock is unlocked in a finalizer

        lenv = redo_env(ctx, lenv);
        duk_push_pointer(ctx, (void *) lenv);
        duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("lenv"));

        ENV_NODE *n = NULL;
        REMALLOC(n, sizeof(ENV_NODE));
        n->lenv = lenv;
        n->next = env_list;
        env_list = n;
    }
    env_open_unlock();

    /* new txn */
    duk_push_c_function(ctx, duk_rp_lmdb_new_txn, 3);

    duk_push_object(ctx); //prototype obj

    duk_push_pointer(ctx, (void *) lenv);
    duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("lenv"));

    duk_push_c_function(ctx, duk_rp_lmdb_txn_put, 3);
    duk_put_prop_string(ctx, -2, "put");

    duk_push_c_function(ctx, duk_rp_lmdb_txn_get, 3);
    duk_put_prop_string(ctx, -2, "get");

    duk_push_c_function(ctx, duk_rp_lmdb_txn_get_ref, 2);
    duk_put_prop_string(ctx, -2, "getRef");

    duk_push_c_function(ctx, duk_rp_lmdb_txn_del, 2);
    duk_put_prop_string(ctx, -2, "del");

    duk_push_c_function(ctx, duk_rp_lmdb_cursor_get, 5);
    duk_put_prop_string(ctx, -2, "cursorGet");

    duk_push_c_function(ctx, duk_rp_lmdb_cursor_next, 3);
    duk_put_prop_string(ctx, -2, "cursorNext");

    duk_push_c_function(ctx, duk_rp_lmdb_cursor_prev, 3);
    duk_put_prop_string(ctx, -2, "cursorPrev");

    duk_push_c_function(ctx, duk_rp_lmdb_cursor_put, 3);
    duk_put_prop_string(ctx, -2, "cursorPut");

    duk_push_c_function(ctx, duk_rp_lmdb_cursor_del, 1);
    duk_put_prop_string(ctx, -2, "cursorDel");

    duk_push_c_function(ctx, duk_rp_lmdb_txn_commit, 0);
    duk_put_prop_string(ctx, -2, "commit");

    duk_push_c_function(ctx, duk_rp_lmdb_txn_abort, 0);
    duk_put_prop_string(ctx, -2, "abort");

    duk_put_prop_string(ctx, -2, "prototype");
    duk_put_prop_string(ctx, -2, "transaction");
    /* end new txn */

    //create the "default" db if not exist
    open_dbi(ctx, lenv, "default", MDB_CREATE, NULL);

    return 0;
}

/* **************************************************
   Initialize Lmdb module
   ************************************************** */
duk_ret_t duk_open_module(duk_context *ctx)
{
    static int isinit=0;

    if(!isinit)
    {
        rp_lmdblock=RP_MINIT(&lmdblock);
        isinit=1;
    }

    duk_push_object(ctx); // the return object

    duk_push_c_function(ctx, duk_rp_lmdb_constructor, 3 /*nargs*/);

    /* Push object that will be Lmdb.prototype. */
    duk_push_object(ctx); /* -> stack: [ {}, Lmdb protoObj ] */

    duk_push_c_function(ctx, duk_rp_lmdb_get, 4);
    duk_put_prop_string(ctx, -2, "get");

    duk_push_c_function(ctx, duk_rp_lmdb_get_count, 1);
    duk_put_prop_string(ctx, -2, "getCount");

    duk_push_c_function(ctx, duk_rp_lmdb_list_dbs, 1);
    duk_put_prop_string(ctx, -2, "listDbs");

    duk_push_c_function(ctx, duk_rp_lmdb_put, 3);
    duk_put_prop_string(ctx, -2, "put");

    duk_push_c_function(ctx, duk_rp_lmdb_del, 5);
    duk_put_prop_string(ctx, -2, "del");

    duk_push_c_function(ctx, duk_rp_lmdb_sync, 0);
    duk_put_prop_string(ctx, -2, "sync");

    duk_push_c_function(ctx, duk_rp_lmdb_drop, 1);
    duk_put_prop_string(ctx, -2, "drop");

    duk_push_c_function(ctx, duk_rp_lmdb_close, 0);
    duk_put_prop_string(ctx, -2, "close");

    duk_push_c_function(ctx, duk_rp_lmdb_open_db, 2);
    duk_put_prop_string(ctx, -2, "openDb");

    push_cursor_ops(ctx);


    /* Set Lmdb.prototype = protoObj */
    duk_put_prop_string(ctx, -2, "prototype"); /* -> stack: [ {}, Lmdb-->[prototype-->{exe=fn_exe,...}] ] */
    duk_put_prop_string(ctx, -2, "init");      /* [ {init()} ] */

    return 1;
}
