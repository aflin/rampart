/* Copyright (C) 2026 Aaron Flin - All Rights Reserved
 * You may use, distribute or alter this code under the
 * terms of the MIT license
 * see https://opensource.org/licenses/MIT
 */

#include <ctype.h>
#include <stdint.h>
#include <errno.h>
#include  <stdio.h>
#include  <time.h>
#include <poll.h>
#ifndef _WIN32
#include <sys/resource.h>
#endif
#include "rampart.h"
#include "event.h"
#include "event2/thread.h"
#include "../../register.h"
#include "event2/dns.h"

#ifdef __CYGWIN__
#include <dlfcn.h>
#endif

//do we really need a hard limit?
#ifndef RP_MAX_THREADS
#define RP_MAX_THREADS 4096
#endif

/* Hidden symbol for Map/Set internal storage (must match rampart-map.c) */
#define MAP_STORE  DUK_HIDDEN_SYMBOL("map_store")

/* DUK_HOBJECT_CLASS_REGEXP / DUK_HOBJECT_CLASS_ERROR — internal class
   numbers; stable across the duktape versions we ship.  Checked via
   duk_inspect_value's "class" field. */
#define RP_DUK_CLASS_ERROR  7
#define RP_DUK_CLASS_REGEXP 11

static int rp_thr_class_is(duk_context *ctx, duk_idx_t idx, int wanted_cls)
{
    int cls;
    if (!duk_is_object(ctx, idx) || duk_is_function(ctx, idx))
        return 0;
    duk_inspect_value(ctx, idx);
    duk_get_prop_string(ctx, -1, "class");
    cls = duk_get_int_default(ctx, -1, 0);
    duk_pop_2(ctx);
    return cls == wanted_cls;
}
#define rp_thr_is_regexp(c,i) rp_thr_class_is((c),(i), RP_DUK_CLASS_REGEXP)
#define rp_thr_is_error(c,i)  rp_thr_class_is((c),(i), RP_DUK_CLASS_ERROR)

RPTHR **rpthread=NULL;
uint16_t nrpthreads=0;

/* Threads other than the main one that have been set up and have not yet
   finished rp_close_thread().  The exit path waits for this to reach zero:
   mainthr->nchildren counts only threads the main thread created, and drops
   to zero while a thread created inside another thread is still destroying
   its heap -- whose finalizers may be code in a module the main thread is
   about to dlclose().  Changed with atomic builtins. */
volatile int rp_nthreads_open=0;

#ifdef __CYGWIN__
void (*rp_python_gc_callback)(void) = NULL;
#endif

// the glue that holds it all together
__thread int thread_local_thread_num=0;

pthread_mutex_t *cp_lock=NULL; //lock for copy/paste clipboard ctx
RPTHR_LOCK *rp_cp_lock;

//clipboard cond, to wait for var change
pthread_mutex_t cblock;


duk_context *cpctx=NULL; //copy/paste ctx for thread_put and thread_get

#ifdef RPTHRDEBUG

#define rp_debug_printf(...) do{\
    printf("(%d) at %d (thread %d): ", (int)getpid(),__LINE__, get_thread_num());\
    printf(__VA_ARGS__);\
    fflush(stdout);\
}while(0)
#define xxrp_debug_printf(...) /*nada*/

#else

#define rp_debug_printf(...) /*nada*/
#define xxrp_debug_printf(...) do{\
    printf("(%d) at %d (thread %d): ", (int)getpid(),__LINE__, get_thread_num());\
    printf(__VA_ARGS__);\
    fflush(stdout);\
}while(0)

#endif

/* *************************************************
              FUNCTIONS FOR LOCKS
**************************************************** */
/*
    Obviously the lock that locks the thread that creates and deletes rp_locks
    that lock when the grab a lock can't lock from the rp_lock list.

    Gosh, were you actually thinking that the lock that maintains
    rp_locks could lock with a lock inside of rp_locks?

    Dewd.., grow up.
*/

/* lock when accessing the RPTHR_LOCK *rampart_locks list */
pthread_mutex_t thr_list_lock;
#define LISTLOCK    RP_PTLOCK(&thr_list_lock)
#define LISTUNLOCK  RP_PTUNLOCK(&thr_list_lock)

/* The fork gate: held by a thread while it collects every lock for a fork,
   so that no other thread starts on a lock meanwhile.  The mutex is
   permanent.  rp_fork_lock points to it only while a fork is being set up
   and is the "gate is closed" switch; a thread that read the pointer just
   before the gate opened still locks a valid mutex. */
static pthread_mutex_t rp_fork_mutex = PTHREAD_MUTEX_INITIALIZER;
pthread_mutex_t *rp_fork_lock=NULL;

/* FORKLOCK keeps the pointer it read in a local, so FORKUNLOCK releases
   exactly what was locked (or nothing, if the gate was open).  Caller
   declares the local with DECLARE_FORKLOCK.  Used in rp_lock, _rp_trylock.
   rp_claim_all_locks closes the gate and rp_unlock_all_locks opens it. */
#define DECLARE_FORKLOCK  pthread_mutex_t *_my_forklock = NULL

#define FORKLOCK \
    do { \
        _my_forklock = __atomic_load_n(&rp_fork_lock, __ATOMIC_ACQUIRE); \
        while (_my_forklock && pthread_mutex_trylock(_my_forklock)) { \
            rp_debug_printf("TRYING to get forklock\n"); \
            usleep(1000000); \
            _my_forklock = __atomic_load_n(&rp_fork_lock, __ATOMIC_ACQUIRE); \
        } \
    } while (0)

#define FORKUNLOCK \
    do { \
        if (_my_forklock) { RP_PTUNLOCK(_my_forklock); _my_forklock = NULL; } \
    } while (0)

// locks for manipulating the individual locks in the *rampart_locks list
#ifdef RP_USE_LOCKLOCKS
#define LOCKLOCK   RP_PTLOCK(&thrlock->locklock)
#define LOCKUNLOCK RP_PTUNLOCK(&thrlock->locklock)
#else
#define LOCKLOCK   /* niente */
#define LOCKUNLOCK /* zilch  */
#endif

// set, clear and test whether the lock is marked as set.
#define SETLOCKED     RPTHR_SET   (thrlock, RPTHR_LOCK_FLAG_LOCKED)
#define SETUNLOCKED   RPTHR_CLEAR (thrlock, RPTHR_LOCK_FLAG_LOCKED)
#define ISLOCKED    ( RPTHR_TEST  (thrlock, RPTHR_LOCK_FLAG_LOCKED) )
#define ISUNLOCKED  (!RPTHR_TEST  (thrlock, RPTHR_LOCK_FLAG_LOCKED) )

//RP_MLOCK and RP_MUNLOCK are defined in rampart.h
//struct RPTHR_LOCK is defined in rampart.h
RPTHR_LOCK *rampart_locks=NULL; //the head of the list of all locks maintained in these functions

RPTHR_LOCK *rp_init_lock(pthread_mutex_t *lock)
{
    RPTHR_LOCK *thrlock=NULL, *lastlock=rampart_locks;

    LISTLOCK;

    if(lastlock)
    {
        while( lastlock->next )
            lastlock=lastlock->next;
    }
    REMALLOC(thrlock, sizeof(RPTHR_LOCK));
    RP_PTINIT(&thrlock->flaglock);
    thrlock->flags      = 0;

    if(!lock) //NULL and we make our own lock
    {
        REMALLOC(lock, sizeof(pthread_mutex_t));
        RPTHR_SET(thrlock, RPTHR_LOCK_FLAG_FREELOCK);
    }

    thrlock->lock       = lock;

    thrlock->thread_idx = -1; // this is >-1 only while holding lock
    thrlock->next       = NULL;
#ifdef RP_USE_LOCKLOCKS
    RP_PTINIT(&thrlock->locklock);
#endif

    if (pthread_mutex_init((thrlock->lock),NULL) != 0)
    {
        if(RPTHR_TEST(thrlock, RPTHR_LOCK_FLAG_FREELOCK))
            free(thrlock->lock);
        free(thrlock);
        LISTUNLOCK;
        return NULL;
    }

    if(lastlock)
        lastlock->next = thrlock;
    else
        rampart_locks = thrlock;

    LISTUNLOCK;
    return thrlock;
}



int rp_remove_lock(RPTHR_LOCK *thrlock)
{
    RPTHR_LOCK *l=rampart_locks, *prev=NULL;

    if(!l || !thrlock)
        return 0;

    LISTLOCK;
    if(l!=thrlock)
    {
        while(1)
        {
            prev=l;
            l=l->next;
            if (!l || l == thrlock)
                break;
        }
    }

    if(l)
    {
        if(prev)
            prev->next=l->next;
        else
            rampart_locks=l->next;

        {
            /* read the flag first: the test takes flaglock */
            int freelock = RPTHR_TEST(l, RPTHR_LOCK_FLAG_FREELOCK);

            /* release what the mutexes hold (kernel objects, on Windows) */
            pthread_mutex_destroy(l->lock);
            pthread_mutex_destroy(&l->flaglock);
#ifdef RP_USE_LOCKLOCKS
            pthread_mutex_destroy(&l->locklock);
#endif
            if(freelock)
                free(l->lock);
        }

        free(l);
        LISTUNLOCK;

        return 1;
    }

    LISTUNLOCK;
    return 0;
}
/* currently unused
// 1 - exists, 0 - doesn't exist
static int rp_check_lock(RPTHR_LOCK *thrlock)
{
    RPTHR_LOCK *l=rampart_locks;

    if(!l || !thrlock)
        return 0;

    LISTLOCK;
    if(l!=thrlock)
    {
        while(1)
        {
            l=l->next;
            if (!l || l == thrlock)
                break;
        }
    }

    if(l)
    {
        return 1;
    }

    LISTUNLOCK;
    return 0;
}
*/

/* How many tracked locks this thread holds now.

   The fork gate (FORKLOCK) is there so that no thread starts on a lock
   while another thread is collecting all of them for a fork.  It must
   only stop a thread that holds nothing.  A thread that already holds a
   lock and needs a second one has to be let through: the collector cannot
   finish until that thread lets go of the first, and it will not let go
   until it has had the second.  Stopping it there cost every such fork 3
   seconds (the collector's limit) and then the lock was replaced rather
   than obtained ("WARN: There are N held locks outside this thread ...
   while trying to fork").  Seen with a thread closing (THRLOCK, then the
   event lock) while the main thread started a server. */
static __thread int rp_tracked_held = 0;

int rp_lock(RPTHR_LOCK *thrlock)
{
    int ret=0;
    DECLARE_FORKLOCK;
    //printf("islocked=%d thrsame=%d\n", ISLOCKED, (thrlock->thread_idx == thread_local_thread_num));
    //if( ISLOCKED && thrlock->thread_idx == thread_local_thread_num)
    //    return -100;

    if (rp_tracked_held <= 0)
        FORKLOCK; // No new locking while setting up for fork.

    ret = pthread_mutex_lock(thrlock->lock);
    if(ret)
    {
        //LISTUNLOCK;
        FORKUNLOCK;
        return ret;
    }

    LOCKLOCK;

    SETLOCKED;
    thrlock->thread_idx = thread_local_thread_num;
    rp_tracked_held++;

    LOCKUNLOCK;
    FORKUNLOCK;

    return ret;
}

static int _rp_trylock(RPTHR_LOCK *thrlock, int skip_forklock)
{
    int ret=0;
    DECLARE_FORKLOCK;

    if (rp_tracked_held > 0)
        skip_forklock = 1; // see rp_tracked_held

    if(!skip_forklock) //we need to try for the lock in claim_all() below
        FORKLOCK; // No new locking while setting up for fork.

    ret = pthread_mutex_trylock(thrlock->lock);
    if(ret)
    {
        //LISTUNLOCK;
        if(!skip_forklock)
            FORKUNLOCK;
        return ret;
    }
    LOCKLOCK;

    SETLOCKED;
    thrlock->thread_idx = thread_local_thread_num;
    rp_tracked_held++;

    LOCKUNLOCK;
    if(!skip_forklock)
        FORKUNLOCK;
    return 0;
}

int rp_trylock(RPTHR_LOCK *thrlock)
{
    return _rp_trylock(thrlock, 0);
}

int rp_unlock(RPTHR_LOCK *thrlock)
{
    LOCKLOCK;

    if( ISUNLOCKED )
    {
        LOCKUNLOCK;
        return -100;
    }

    SETUNLOCKED;
    thrlock->thread_idx = -1;
    if (rp_tracked_held > 0)
        rp_tracked_held--;
    LOCKUNLOCK;
    return pthread_mutex_unlock(thrlock->lock);
}

int rp_get_locking_thread(RPTHR_LOCK *thrlock)
{
    LOCKLOCK;
    if(ISLOCKED)
    {
        int ret = (int) thrlock->thread_idx;
        LOCKUNLOCK;
        return ret;
    }
    LOCKUNLOCK;
    return -1;
}

void rp_unlock_all_locks(int isparent)
{
    RPTHR_LOCK *thrlock=rampart_locks;
    while(1)
    {
        if(RPTHR_TEST(thrlock, RPTHR_LOCK_FLAG_TEMP) )
        {
            rp_unlock(thrlock);
            //printf("(%d) UNLOCKING %p\n", (int)getpid(), l->lock);
            RPTHR_CLEAR(thrlock, RPTHR_LOCK_FLAG_TEMP);
        }
        else if(RPTHR_TEST(thrlock, RPTHR_LOCK_FLAG_REINIT) )
        {
            RPTHR_CLEAR(thrlock, RPTHR_LOCK_FLAG_REINIT);
            if(!isparent)
            {
                thrlock->thread_idx=-1;
                SETUNLOCKED;

                if( RPTHR_TEST(thrlock, RPTHR_LOCK_FLAG_FREELOCK) )
                    free(thrlock->lock);
                thrlock->lock=NULL;
                REMALLOC(thrlock->lock, sizeof(pthread_mutex_t));
                RPTHR_SET(thrlock, RPTHR_LOCK_FLAG_FREELOCK);
                if (pthread_mutex_init((thrlock->lock),NULL) != 0)
                {
                    fprintf(stderr, "Failed to reinitialize lock after fork\n");
                    exit(1);
                }

                if (pthread_mutex_init(&(thrlock->flaglock),NULL) != 0)
                {
                    fprintf(stderr, "Failed to reinitialize lock after fork\n");
                    exit(1);
                }

#ifdef RP_USE_LOCKLOCKS
                if (pthread_mutex_init(&(thrlock->locklock),NULL) != 0)
                {
                    fprintf(stderr, "Failed to reinitialize lock after fork\n");
                    exit(1);
                }
#endif
            }
        }

        thrlock=thrlock->next;
        if (!thrlock)
            break;
    }
    /* open the gate, then let go of it (taken in rp_claim_all_locks) */
    if (__atomic_load_n(&rp_fork_lock, __ATOMIC_ACQUIRE))
    {
        __atomic_store_n(&rp_fork_lock, NULL, __ATOMIC_RELEASE);
        pthread_mutex_unlock(&rp_fork_mutex);
    }
}

/*
    Claim as many locks as we can in this thread.
    Certain locks cannot be claimed, because
    they are released in finalizers which are in threads on duk stacks that all go away
    post fork.
*/
void rp_claim_all_locks()
{
    RPTHR_LOCK *thrlock=rampart_locks;
    int nlocked_elsewhere=0, nuser_locked_elsewhere=0, lres, nattempts=0;

    /* take the gate, then close it; opened in rp_unlock_all_locks */
    RP_PTLOCK(&rp_fork_mutex);
    __atomic_store_n(&rp_fork_lock, &rp_fork_mutex, __ATOMIC_RELEASE);
    // obtain every lock
    while(1)
    {
        if( (! RPTHR_TEST(thrlock, RPTHR_LOCK_FLAG_JSFIN) )
        	&&
            (
                (ISLOCKED && thrlock->thread_idx != thread_local_thread_num) //its from another thread
                    ||
                ISUNLOCKED //lock it just in case some other thread is about to do so.
            )
        ){
            lres = _rp_trylock(thrlock,1);
            if(lres) //didn't get lock
            {
                //printf("couldn't get LOCKED lock %p of rplock %p from thread %d\n", thrlock->lock, thrlock, (int)thread_local_thread_num);
                nlocked_elsewhere++;
                if( RPTHR_TEST(thrlock, RPTHR_LOCK_FLAG_JSLOCK) )
                    nuser_locked_elsewhere++;
            }
            else
            {
                //printf("LOCKING %p, was from another thread\n", thrlock->lock);
                RPTHR_SET(thrlock, RPTHR_LOCK_FLAG_TEMP);//mark that we need to unlock this.
            }
        }

        thrlock=thrlock->next;

        if (!thrlock && !nlocked_elsewhere)
            break;

        if (!thrlock)
        {
            thrlock=rampart_locks;
            //printf("trying again with %d locks to get\n", nlocked_elsewhere);
            nattempts++;
            if( !(nattempts % 300 ) )
            {
                fprintf(stderr, "WARN: There are %d held locks outside this thread (%d rampart.lock() locks) while trying to fork.\n",
                    nlocked_elsewhere, nuser_locked_elsewhere);
                goto mark_stubborn_locks;
            }
            /* Some are still held elsewhere.  Let go of the ones taken in
               this pass before waiting: a thread that holds one of the
               missing locks may need one of ours to finish and release it
               (see rp_tracked_held). */
            {
                RPTHR_LOCK *l;
                for (l = rampart_locks; l; l = l->next)
                {
                    if (RPTHR_TEST(l, RPTHR_LOCK_FLAG_TEMP))
                    {
                        RPTHR_CLEAR(l, RPTHR_LOCK_FLAG_TEMP);
                        rp_unlock(l);
                    }
                }
            }
            usleep(10000);
            nlocked_elsewhere=0;
            nuser_locked_elsewhere=0;
        }
    }
    return;

    // Either because of a mistake somewhere, or more likely because a user left a JS based lock locked
    // in a thread, we need to do something about it.  Accessing a locked mutex from a non-surviving thread
    // after a fork is begging for a segfault.  So we need to be a little creative and just make a new one.
    // the rationale: Any function in a thread other than this one that holds a lock wil not be able
    //                to unlock it after the fork.  So in this process, we merely mark it and clear it later.
    //		      But in the child process we mark it, then discard it and make a new one, which for our
    //                purposes is the same as having it unlocked in the thread that doesn't survive the
    //                fork anyway.
    mark_stubborn_locks:

    thrlock=rampart_locks;
    while(thrlock)
    {
        if( (! RPTHR_TEST(thrlock, RPTHR_LOCK_FLAG_JSFIN) )
        	&&
            (
                (ISLOCKED && thrlock->thread_idx != thread_local_thread_num) //its from another thread
                    ||
                ISUNLOCKED
            )
        ){
            lres = _rp_trylock(thrlock,1);
            if(lres) //didn't get lock
            {
                /* say which one: the warning above is of little use without it */
                extern RPTHR_LOCK *rp_ev_var_lock;
                const char *nm = thrlock == rp_ctxlock     ? "ctxlock" :
                                 thrlock == rp_thr_lock    ? "thr_lock" :
                                 thrlock == rp_slistlock   ? "slistlock" :
                                 thrlock == rp_cp_lock     ? "cp_lock (thread.put/get)" :
                                 thrlock == rp_ev_var_lock ? "ev_var_lock (rampart.event)" :
                                 RPTHR_TEST(thrlock, RPTHR_LOCK_FLAG_JSLOCK) ? "a rampart.lock()" : "a module lock";
                fprintf(stderr, "WARN:   held lock: %s, taken by thread %d (this is thread %d)\n",
                        nm, (int)thrlock->thread_idx, (int)thread_local_thread_num);
                RPTHR_SET(thrlock, RPTHR_LOCK_FLAG_REINIT);
            }
            else
                RPTHR_SET(thrlock, RPTHR_LOCK_FLAG_TEMP);//mark that we need to unlock this.
        }

        thrlock=thrlock->next;
    }
}

// user locking

#define check_lock_success(rval) do{\
    int r=(rval);\
    if(r==-100) RP_THROW(ctx,"Locking error: trying to unlock a lock was never locked");\
    else if(r) RP_THROW(ctx,"Locking error: %s", strerror(r));\
}while(0)

static duk_ret_t user_lock_finalizer(duk_context *ctx)
{
    RPTHR_LOCK *rp_user_lock=NULL;

    duk_get_prop_string(ctx, 0, DUK_HIDDEN_SYMBOL("RP_USER_LOCK"));
    rp_user_lock=(RPTHR_LOCK *)duk_get_pointer(ctx, -1);
    duk_pop(ctx);

    if(rp_user_lock)
        rp_remove_lock(rp_user_lock);

    duk_del_prop_string(ctx, 0, DUK_HIDDEN_SYMBOL("RP_USER_LOCK"));

    return 0;
}


static duk_ret_t user_lock_lock(duk_context *ctx)
{
    RPTHR_LOCK *rp_user_lock=NULL;

    duk_push_this(ctx);
    duk_get_prop_string(ctx, 0, DUK_HIDDEN_SYMBOL("RP_USER_LOCK"));
    rp_user_lock = (RPTHR_LOCK *)duk_get_pointer(ctx, -1);
    duk_pop_2(ctx);

    check_lock_success(rp_lock(rp_user_lock));
    return 0;
}

static duk_ret_t user_lock_unlock(duk_context *ctx)
{
    RPTHR_LOCK *rp_user_lock=NULL;

    duk_push_this(ctx);
    duk_get_prop_string(ctx, 0, DUK_HIDDEN_SYMBOL("RP_USER_LOCK"));
    rp_user_lock = (RPTHR_LOCK *)duk_get_pointer(ctx, -1);
    duk_pop_2(ctx);

    check_lock_success(rp_unlock(rp_user_lock));
    return 0;
}

static duk_ret_t user_lock_trylock(duk_context *ctx)
{
    RPTHR_LOCK *rp_user_lock=NULL;
    int ret;

    duk_push_this(ctx);
    duk_get_prop_string(ctx, 0, DUK_HIDDEN_SYMBOL("RP_USER_LOCK"));
    rp_user_lock = (RPTHR_LOCK *)duk_get_pointer(ctx, -1);
    duk_pop_2(ctx);

    ret = rp_trylock(rp_user_lock);

    if(ret==EBUSY)
        duk_push_false(ctx);
    else if(ret)
        check_lock_success(ret);
    else
        duk_push_true(ctx);

    return 1;
}

static duk_ret_t user_lock_get_thread(duk_context *ctx)
{
    RPTHR_LOCK *rp_user_lock=NULL;

    duk_push_this(ctx);
    duk_get_prop_string(ctx, 0, DUK_HIDDEN_SYMBOL("RP_USER_LOCK"));
    rp_user_lock = (RPTHR_LOCK *)duk_get_pointer(ctx, -1);
    duk_pop_2(ctx);

    duk_push_int(ctx, rp_get_locking_thread(rp_user_lock));

    return 1;
}

static duk_ret_t new_user_lock(duk_context *ctx)
{
    RPTHR_LOCK *rp_user_lock=NULL;

    if (!duk_is_constructor_call(ctx))
    {
        return DUK_RET_TYPE_ERROR;
    }

    duk_push_this(ctx);

    rp_user_lock=RP_MINIT(NULL); // this calls rp_init_lock()
    RPTHR_SET(rp_user_lock, RPTHR_LOCK_FLAG_JSLOCK);

    duk_push_pointer(ctx, rp_user_lock);
    duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("RP_USER_LOCK"));

    duk_push_c_function(ctx, user_lock_lock, 0);
    duk_put_prop_string(ctx, -2, "lock");

    duk_push_c_function(ctx, user_lock_trylock, 0);
    duk_put_prop_string(ctx, -2, "trylock");

    duk_push_c_function(ctx, user_lock_unlock, 0);
    duk_put_prop_string(ctx, -2, "unlock");

    duk_push_c_function(ctx, user_lock_get_thread, 0);
    duk_put_prop_string(ctx, -2, "getLockingThread");

    duk_push_c_function(ctx, user_lock_finalizer, 1);
    duk_set_finalizer(ctx, -2);

    return 1;
}


/* *************************************************
            END FUNCTIONS FOR LOCKS
**************************************************** */


/* *************************************************
    FUNCTIONS FOR COPYING BETWEEN DUK HEAPS/STACKS
**************************************************** */



/* get bytecode from self and execute it with
   js arguments to this function                */
duk_ret_t duk_rp_bytefunc(duk_context *ctx)
{
    duk_push_current_function(ctx);

    duk_get_prop_string(ctx, -1, "func"); //we stored function here

    duk_insert(ctx, 0);                   //put the bytecode compiled function at beginning
    duk_pop(ctx);                         //pop object "rp_global_function_stash"
    duk_push_this(ctx);                   // 'this' binding
    duk_insert(ctx, 1);                   // move 'this' to proper position
    duk_call_method(ctx, duk_get_top_index(ctx) - 1); //do it

    return 1;
}

/* Copy function compiled bytecode to stash of new stack.
   Create a function with the proper name that will
   call duk_rp_bytefunc() to execute that bytecode.

   duktape does not allow bytecode compiled function
   to be pushed to global object afaik
*/
void copy_bc_func(duk_context *ctx, duk_context *tctx)
{
    void *buf, *bc_ptr;
    duk_size_t bc_len;
    const char *name = duk_get_string(ctx, -2);


    /* get function bytecode from ctx, put it in a buffer in tctx */
    duk_dup_top(ctx);
    duk_dump_function(ctx);                             //dump function to bytecode
    bc_ptr = duk_get_buffer_data(ctx, -1, &bc_len); //get pointer to bytecode
    buf = duk_push_fixed_buffer(tctx, bc_len);          //make a buffer in thread ctx
    memcpy(buf, (const void *)bc_ptr, bc_len);          //copy bytecode to new buffer
    duk_pop(ctx);                                       //pop bytecode from ctx

    /* convert bytecode to a function in tctx */
    duk_dup(tctx, -1);
    duk_load_function(tctx);

    /* use wrapper c_func, store name and converted function in its properties */
    duk_push_c_function(tctx, duk_rp_bytefunc, DUK_VARARGS); //put our wrapper function on stack
    duk_push_string(tctx, name);                             // add desired function name (as set in global stash above)
    duk_put_prop_string(tctx, -2, "fname");
    duk_pull(tctx, -2);                                      // add actual function.
    duk_put_prop_string(tctx, -2, "func");
    duk_pull(tctx, -2);                                      // add actual function bytecode, for grandchildren.
    duk_put_prop_string(tctx, -2, DUK_HIDDEN_SYMBOL("bcfunc"));
    // it will be stored under global function name after return
}

static void copy_prim(duk_context *ctx, duk_context *tctx)
{

    /* this makes no sense and not sure why it is here
    if (strcmp(name, "NaN") == 0)
        return;
    if (strcmp(name, "Infinity") == 0)
        return;
    if (strcmp(name, "undefined") == 0)
        return;
    */

    switch (duk_get_type(ctx, -1))
    {
    case DUK_TYPE_NULL:
        duk_push_null(tctx);
        break;
    case DUK_TYPE_BOOLEAN:
        duk_push_boolean(tctx, duk_get_boolean(ctx, -1));
        break;
    case DUK_TYPE_NUMBER:
        duk_push_number(tctx, duk_get_number(ctx, -1));
        break;
    case DUK_TYPE_STRING:
        duk_push_string(tctx, duk_get_string(ctx, -1));
        break;
    default:
        duk_push_undefined(tctx);
    }
}

/* Forward decl - defined below near rpthr_copy_obj. */
static duk_ret_t rp_thread_safe_get_prop(duk_context *ctx, void *udata);

void rpthr_clean_obj(duk_context *ctx, duk_context *tctx)
{
    duk_require_stack(ctx, 16);
    const char *prev = duk_get_string(ctx, -2);

    /* Check for our OWN cycle marker - NOT inherited.  duk_get_prop_string
       walks the prototype chain, which is wrong here: rpthr_copy_obj marks
       every object it visits, and when one marked object inherits from
       another (e.g. http shim: EventEmitter and EventEmitter.prototype
       are both marked, every function inherits from Function.prototype
       which is itself marked), the get_prop on a cleaned-but-still-
       inheriting object would re-find the inherited marker.  duk_del
       only removes own, so the marker effectively "stuck" via inheritance,
       and any self-referential property (e.g. events.EventEmitter ===
       events) recursed forever.  Use duk_get_prop_attrs which reports
       own properties only.                                            */
    duk_push_string(ctx, DUK_HIDDEN_SYMBOL("objRefId"));
    int has_marker = duk_get_prop_attrs(ctx, -2, NULL);
    /* duk_get_prop_attrs pops the key, so stack is unchanged from entry. */

    if (has_marker || (prev && !strcmp(prev, "prototype")))
    {
        duk_del_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("objRefId"));
        /* Inspect properties without invoking accessor getters.  An accessor
           getter on the source object can throw (e.g. Express's req.protocol
           when this.connection is missing during the copy traversal); we
           don't need the value here anyway -- only its type, to decide
           whether to recurse for objRefId cleanup.                       */
        duk_idx_t obj_idx = duk_normalize_index(ctx, -1);
        duk_enum(ctx, obj_idx, DUK_ENUM_INCLUDE_HIDDEN|DUK_ENUM_INCLUDE_SYMBOLS);
        while (duk_next(ctx, -1, 0))   /* key only */
        {
            /* Lightweight check: own property and accessor flag, no
               descriptor allocation.  Stack effect: pops key dup,
               leaves original key on stack.                           */
            duk_uint_t attrs = 0;
            duk_dup(ctx, -1);
            int is_own = duk_get_prop_attrs(ctx, obj_idx, &attrs);
            if (is_own && (attrs & DUK_PROPATTR_ACCESSOR)) {
                /* own accessor: don't fetch value, don't recurse */
                duk_pop(ctx);   /* key */
                continue;
            }

            if (is_own) {
                /* Own data: duk_get_prop cannot invoke any getter; skip
                   duk_safe_call overhead.                               */
                duk_dup(ctx, obj_idx);
                duk_dup(ctx, -2);
                duk_get_prop(ctx, -2);
                duk_remove(ctx, -2);
            } else {
                /* Inherited: might be a prototype-accessor that throws;
                   use safe_call.                                        */
                duk_dup(ctx, obj_idx);
                duk_dup(ctx, -2);
                if (duk_safe_call(ctx, rp_thread_safe_get_prop, NULL, 2, 1) != 0) {
                    duk_pop_2(ctx);   /* error, key */
                    continue;
                }
            }
            if (duk_is_object(ctx, -1) || duk_is_c_function(ctx, -1))
                rpthr_clean_obj(ctx, NULL);
            duk_pop_2(ctx);   /* value, key */
        }
        duk_pop(ctx);   /* enum */
    }
    if (tctx)
    {
        duk_push_global_stash(tctx);
        duk_del_prop_string(tctx, -1, "objById");
        duk_pop(tctx);
    }
}

typedef duk_ret_t (*duk_func)(duk_context *);

//#define cprintf(...)  printf(__VA_ARGS__);
#define cprintf(...) /* nada */
//#define cprintf xxrp_debug_printf

// wants [ ..., object_idx, ..., empty_array ]

static void values_to_array(duk_context *ctx, duk_idx_t idx)
{
    duk_uarridx_t i=0;

    idx = duk_normalize_index(ctx, idx);

    duk_enum(ctx, idx, DUK_ENUM_OWN_PROPERTIES_ONLY|DUK_ENUM_NO_PROXY_BEHAVIOR);
    // [ ..., object_idx, ..., empty_array, enum ]
    while (duk_next(ctx, -1 , 1 ))
    {
        // [ ..., object_idx, ..., empty_array, enum, key, value ]
        duk_put_prop_index(ctx, -4, i);
        // [ ..., object_idx, ..., array[value], enum, key]
        i++;
        duk_pop(ctx);
        // [ ..., object_idx, ..., array, enum ]
    }
    duk_pop(ctx);//enum
    // [ object_idx, ..., array ]
}

static int copy_any(duk_context *ctx, duk_context *tctx, duk_idx_t idx, int objid, int is_global_func)
{
    idx = duk_normalize_index(ctx, idx);

    //special case where we are grandchild thread and this function was already wrapped with duk_rp_bytefunc().
    if (duk_is_function(ctx, idx) && duk_has_prop_string(ctx, idx, DUK_HIDDEN_SYMBOL("bcfunc")))
    {
        const char *name;
        void *buf, *bc_ptr;
        duk_size_t bc_len;

        duk_get_prop_string(ctx, idx, "fname");
        name=duk_get_string(ctx, -1);
        duk_pop(ctx);

        duk_get_prop_string(ctx, idx, DUK_HIDDEN_SYMBOL("bcfunc"));
        bc_ptr = duk_get_buffer_data(ctx, -1, &bc_len);     //get pointer to bytecode
        buf = duk_push_fixed_buffer(tctx, bc_len);          //make a buffer in thread ctx
        memcpy(buf, (const void *)bc_ptr, bc_len);          //copy bytecode to new buffer
        duk_pop(ctx);                                       //pop bytecode from ctx

        /* convert bytecode to a function in tctx */
        duk_load_function(tctx);

        /* use wrapper c_func, store name and converted function in its properties */
        duk_push_c_function(tctx, duk_rp_bytefunc, DUK_VARARGS); //put our wrapper function on stack
        duk_push_string(tctx, name);                             // add desired function name (as set in global stash above)
        duk_put_prop_string(tctx, -2, "fname");
        duk_pull(tctx, -2);                                      // add actual function.
        duk_put_prop_string(tctx, -2, "func");

        //TODO: need to recurse and copy other properties, if any.  But cannot copy func, fname, and bcfunc again
    }
    else
    if (duk_is_ecmascript_function(ctx, idx))
    {
        /* turn ecmascript into bytecode and copy */
        copy_bc_func(ctx, tctx);

        /* recurse and copy JS properties attached to this duktape (but really c) function */
        if( idx == duk_get_top_index(ctx) )
            objid = rpthr_copy_obj(ctx, tctx, objid, 0);
        else
        {
            duk_dup(ctx, idx);
            objid = rpthr_copy_obj(ctx, tctx, objid, 0);
            duk_pop(ctx);
        }

        if (is_global_func)
        {
            /* mark functions that are global as such to copy
               by reference when named in a server.start({map:{}}) callback */
            duk_push_true(ctx);
            duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("is_global"));
            duk_push_true(tctx);
            duk_put_prop_string(tctx, -2, DUK_HIDDEN_SYMBOL("is_global"));
        }
    }

    else if (duk_check_type_mask(ctx, idx, DUK_TYPE_MASK_STRING | DUK_TYPE_MASK_NUMBER | DUK_TYPE_MASK_BOOLEAN | DUK_TYPE_MASK_NULL | DUK_TYPE_MASK_UNDEFINED))
    {
        /* simple copy of primitives */
        copy_prim(ctx, tctx);
    }

    else if (duk_is_c_function(ctx, idx)) // don't think we need this && !duk_has_prop_string(tctx, -1, propname))
    {
        /* copy pointers to c functions */
        duk_idx_t length;
        duk_func copyfunc = (duk_func)duk_get_c_function(ctx, idx);

        if (duk_get_prop_string(ctx, idx, "length"))
        {
            length = (duk_idx_t)duk_get_int(ctx, -1);
            if(!length) length = DUK_VARARGS;
        }
        else
            length = DUK_VARARGS;
        duk_pop(ctx);

        duk_push_c_function(tctx, copyfunc, length);

        /* recurse and copy JS properties attached to this c function */
        if( idx == duk_get_top_index(ctx) )
            objid = rpthr_copy_obj(ctx, tctx, objid, 0);
        else
        {
            duk_dup(ctx, idx);
            objid = rpthr_copy_obj(ctx, tctx, objid, 0);
            duk_pop(ctx);
        }
    }
    else if (duk_is_buffer_data(ctx, idx))
    {
        //no check for buffer type, just copy data into a plain buffer.
        duk_size_t sz;
        int variant=0;
        void *frombuf = duk_get_buffer_data(ctx, idx, &sz);
        void *tobuf;

        duk_inspect_value(ctx, idx);
        duk_get_prop_string(ctx, idx, "variant");
        variant = duk_get_int_default(ctx, -1, 0);
        duk_pop_2(ctx);
        if (variant == 2) // unlikely
            variant=0; //copy to fixed buffer

         tobuf = duk_push_buffer(tctx, sz, variant);
         memcpy(tobuf, frombuf, sz);
    }
    else if (duk_is_object(ctx, idx) && !duk_is_function(ctx, idx) && !duk_is_c_function(ctx, idx))
    {
        /* check for date */
        if(duk_has_prop_string(ctx, idx, "getMilliseconds") && duk_has_prop_string(ctx, idx, "getUTCDay") )
        {
            duk_dup(ctx, idx);
            duk_push_string(ctx, "getTime");
            //not a lot of error checking here.
            if(duk_pcall_prop(ctx, -2, 0)==DUK_EXEC_SUCCESS)
            {
                duk_get_global_string(tctx, "Date");
                duk_push_number(tctx, duk_get_number_default(ctx, -1, 0));
                duk_new(tctx, 1);
            }
            else
                duk_push_undefined(tctx);

            duk_pop_2(ctx); //res of pcall and the dup of the date object
        }
        /* check for Map or Set — rebuild by iterating entries so
           object-key pointer strings are regenerated for the new heap */
        else if (duk_has_prop_string(ctx, idx, MAP_STORE))
        {
            /* Determine if it's a Set (has "add") or Map (has "set") */
            int is_set = duk_has_prop_string(ctx, idx, "add");
            const char *ctor_name = is_set ? "Set" : "Map";

            /* Create new Map/Set in target context */
            duk_get_global_string(tctx, ctor_name);
            duk_new(tctx, 0); /* new Map() or new Set() */

            /* Iterate entries from source store (order-preserving enum) */
            duk_get_prop_string(ctx, idx, MAP_STORE);
            duk_idx_t store_idx = duk_normalize_index(ctx, -1);

            duk_enum(ctx, store_idx, DUK_ENUM_OWN_PROPERTIES_ONLY);
            while (duk_next(ctx, -1, 1)) {
                /* stack: [store, enum, keystr, entry] */

                /* Copy the key to tctx */
                duk_get_prop_string(ctx, -1, "k");
                rpthr_copy(ctx, tctx, duk_get_top_index(ctx));
                duk_pop(ctx); /* key */

                if (is_set) {
                    /* set.add(value) */
                    duk_get_prop_string(tctx, -2, "add");
                    duk_dup(tctx, -3);   /* this = set */
                    duk_pull(tctx, -3);  /* copied value */
                    duk_call_method(tctx, 1);
                    duk_pop(tctx); /* result of add */
                } else {
                    /* map.set(key, value) */
                    duk_get_prop_string(ctx, -1, "v");
                    rpthr_copy(ctx, tctx, duk_get_top_index(ctx));
                    duk_pop(ctx); /* value */

                    duk_get_prop_string(tctx, -3, "set");
                    duk_dup(tctx, -4);   /* this = map */
                    duk_pull(tctx, -4);  /* copied key */
                    duk_pull(tctx, -4);  /* copied value */
                    duk_call_method(tctx, 2);
                    duk_pop(tctx); /* result of set */
                }

                duk_pop_2(ctx); /* entry, keystr */
            }
            duk_pop(ctx); /* enum */
            duk_pop(ctx); /* store */

            /* Copy any other own properties on the source Map/Set
               (e.g. plain assignments like `m.foo = 1` that bypass
               .set/.add).  The internal map_store is already
               rebuilt above; objRefId is an internal cycle marker. */
            duk_enum(ctx, idx, DUK_ENUM_OWN_PROPERTIES_ONLY |
                                DUK_ENUM_INCLUDE_HIDDEN |
                                DUK_ENUM_INCLUDE_SYMBOLS |
                                DUK_ENUM_NO_PROXY_BEHAVIOR);
            while (duk_next(ctx, -1, 1)) {
                const char *s = duk_get_string(ctx, -2);
                if (s && (strcmp(s, MAP_STORE) == 0 ||
                          strcmp(s, DUK_HIDDEN_SYMBOL("objRefId")) == 0))
                {
                    duk_pop_2(ctx);
                    continue;
                }
                rpthr_copy(ctx, tctx, duk_get_top_index(ctx));
                /* tctx: [..., new_map, copied_val] */
                duk_put_prop_string(tctx, -2, s);
                duk_pop_2(ctx); /* key, val */
            }
            duk_pop(ctx); /* enum */
        }
        /* check for RegExp — rebuild via `new RegExp(source, flags)` in
           the target context so the prototype/internal state is correct */
        else if (rp_thr_is_regexp(ctx, idx))
        {
            const char *src_str, *flags_str;

            duk_get_prop_string(ctx, idx, "source");
            src_str = duk_get_string(ctx, -1);
            duk_get_prop_string(ctx, idx, "flags");
            flags_str = duk_get_string(ctx, -1);

            duk_get_global_string(tctx, "RegExp");
            duk_push_string(tctx, src_str ? src_str : "");
            duk_push_string(tctx, flags_str ? flags_str : "");
            duk_new(tctx, 2);

            duk_pop_2(ctx); /* source, flags */

            /* lastIndex is a non-enumerable own prop — copy explicitly. */
            duk_get_prop_string(ctx, idx, "lastIndex");
            duk_push_number(tctx, duk_get_number_default(ctx, -1, 0));
            duk_put_prop_string(tctx, -2, "lastIndex");
            duk_pop(ctx);

            /* Copy any user-added own enumerable props (e.g. r.tag = "x"). */
            duk_enum(ctx, idx, DUK_ENUM_OWN_PROPERTIES_ONLY |
                                DUK_ENUM_NO_PROXY_BEHAVIOR);
            while (duk_next(ctx, -1, 1)) {
                const char *s = duk_get_string(ctx, -2);
                if (s && (strcmp(s, "lastIndex") == 0 ||
                          strcmp(s, DUK_HIDDEN_SYMBOL("objRefId")) == 0))
                {
                    duk_pop_2(ctx);
                    continue;
                }
                rpthr_copy(ctx, tctx, duk_get_top_index(ctx));
                duk_put_prop_string(tctx, -2, s);
                duk_pop_2(ctx);
            }
            duk_pop(ctx); /* enum */
        }
        /* check for Error (or one of its built-in subclasses) — rebuild
           via `new <Name>(message)` in the target context, preserving the
           subclass when the name maps to a global constructor (TypeError,
           RangeError, etc.).  Stack and user-added props propagate. */
        else if (rp_thr_is_error(ctx, idx))
        {
            const char *name, *msg;

            duk_get_prop_string(ctx, idx, "name");
            name = duk_get_string(ctx, -1);

            if (!name || !duk_get_global_string(tctx, name) ||
                !duk_is_function(tctx, -1))
            {
                duk_pop(tctx);
                duk_get_global_string(tctx, "Error");
            }
            duk_pop(ctx); /* name string from ctx */

            duk_get_prop_string(ctx, idx, "message");
            msg = duk_get_string(ctx, -1);
            duk_push_string(tctx, msg ? msg : "");
            duk_new(tctx, 1);
            duk_pop(ctx); /* message */

            /* Copy stack and any user-added own enumerable props. */
            duk_enum(ctx, idx, DUK_ENUM_OWN_PROPERTIES_ONLY |
                                DUK_ENUM_NO_PROXY_BEHAVIOR);
            while (duk_next(ctx, -1, 1)) {
                const char *s = duk_get_string(ctx, -2);
                if (s && (strcmp(s, "message") == 0 ||
                          strcmp(s, "duktape_stack") == 0 ||
                          strcmp(s, DUK_HIDDEN_SYMBOL("objRefId")) == 0))
                {
                    duk_pop_2(ctx);
                    continue;
                }
                rpthr_copy(ctx, tctx, duk_get_top_index(ctx));
                duk_put_prop_string(tctx, -2, s);
                duk_pop_2(ctx);
            }
            duk_pop(ctx); /* enum */
        }
        // check if it is an array, and if we've seen it before.
        // if not, get its pointer from the main stack, copy the array, store the array indexed by that pointer
        // if so, retrieve it by the pointer from the main stack
        // TODO: check if we want to use this ref tracking method for all objects. Might be cleaner.
        else if (duk_is_array(ctx, idx))
        {
            char ptr_str[32]; //plenty of room for hex of 64 bit ptr (17 chars with null)
            void *p = duk_get_heapptr(ctx, idx);

            snprintf(ptr_str,32,"%p", p); //the key to store/retrieve the array in thread_stack
            cprintf("copy %s[%p] - top:%d\n", s,p, (int)duk_get_top(tctx));
            // get the object holding the key->array in threadctx, create if necessary
            if(!duk_get_global_string(tctx, DUK_HIDDEN_SYMBOL("arrRefPtr")))
            {
                duk_pop(tctx); // pop undefined from failed retrieval of arrRefPtr
                duk_push_object(tctx); // new arrRefPtr object
                duk_push_global_object(tctx); // global object
                duk_dup(tctx, -2); //copy ref to new arrRefPtr object
                duk_put_prop_string(tctx, -2, DUK_HIDDEN_SYMBOL("arrRefPtr")); //store the copy ref
                duk_pop(tctx); //pop global object, left with ref to new arrRefPtr
            } // else we got arrRefPtr on top of stack

            // check if we've seen this array before
            if(duk_get_prop_string(tctx, -1, ptr_str))
            {
                //we found our array, but need to remove arrRefPtr
                cprintf("copy array, found ref\n");
                duk_remove(tctx, -2);
            }
            else
            {
                // tctx -> [ ..., arrRefPtr, undefined ]
                cprintf("copy array, NO ref\n");
                duk_pop(tctx); //undefined

                /* recurse and begin again with this ctx object (at idx:-1)
                   and a new empty object for tctx (pushed to idx:-1)              */
                // tctx -> [ ..., arrRefPtr ]
                duk_push_array(tctx); // in order to avoid endless loop in rpthr_copy_obj below, need to store this now
                duk_dup(tctx, -1);
                // tctx -> [ ..., arrRefPtr, array, dup_array ]
                duk_put_prop_string(tctx, -3, ptr_str); //[ ..., arrRefPtr, array ]

                duk_push_object(tctx);
                duk_dup(ctx, idx); //put a ref of obj at idx on top of stack for rpthr_copy_obj
                objid = rpthr_copy_obj(ctx, tctx, objid, 0);
                // tctx -> [ ..., arrRefPtr, array, copied_object ]
                duk_pop(ctx); //remove ref of obj at idx
                duk_pull(tctx, -2);
                // tctx -> [ ..., arrRefPtr, copied_object, array ]
                values_to_array(tctx, -2);

                duk_remove(tctx, -2);
                // tctx -> [ ... arrRefPtr, copied_array ]

                duk_remove(tctx, -2);
                // tctx -> [ ..., copied_array ]
            }
        }
        /* copy normal {} objects */
        else
        {
            /* recurse and begin again with this ctx object (at idx:-1)
               and a new empty object for tctx (pushed to idx:-1)              */
            duk_push_object(tctx);

            if( idx == duk_get_top_index(ctx) )
                objid = rpthr_copy_obj(ctx, tctx, objid, 0);
            else
            {
                duk_dup(ctx, idx);
                objid = rpthr_copy_obj(ctx, tctx, objid, 0);
                duk_pop(ctx);
            }
        }
    }
    else if (duk_is_pointer(ctx, idx) )
        duk_push_pointer(tctx, duk_get_pointer(ctx, -1) );
    else
        duk_push_undefined(tctx);

    return objid;
}

void rpthr_copy(duk_context *ctx, duk_context *tctx, duk_idx_t idx)
{
    copy_any(ctx, tctx, idx, 0, 0);
}

/* ctx object and tctx object should be at top of respective stacks */
/* duk_safe_call body: fetch property value safely.
   Stack on entry:  [..., obj, key]
   Stack on success: [value]
   Stack on error:   [error]
   Used by rpthr_copy_obj to tolerate a prototype-chain accessor's
   getter that throws (e.g. Express's `req.protocol` whose getter
   inspects `this.connection.encrypted`).                          */
static duk_ret_t rp_thread_safe_get_prop(duk_context *ctx, void *udata)
{
    (void)udata;
    duk_get_prop(ctx, -2);   /* invokes getter for accessor; may throw */
    return 1;                /* return the value */
}

int rpthr_copy_obj(duk_context *ctx, duk_context *tctx, int objid, int skiprefcnt)
{
    const char *s;
    int is_global=0, has_ref=0, do_finalizer=0;
    duk_idx_t src_obj_idx;
    /* for debugging *
    const char *lastvar="global";
    if(duk_is_string(ctx, -2) )
        lastvar=duk_get_string(ctx, -2);
    printf("rpthr_copy_obj %s top=%d\n",lastvar, (int)duk_get_top(ctx));
    * end for debugging */


    objid++;
    const char *prev = duk_get_string(ctx, -2);

    is_global = !prev;

    /************** dealing with circular/duplicate references ******************************/
    /* don't copy prototypes, they will match the return from "new object();" and not be new anymore */
    if (prev && !strcmp(prev, "prototype"))
        goto enum_object;

    cprintf("IN COPYOBJ %d\n", objid);
    /* check if we've seen this object before */
    if (duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("objRefId")))
    { // [ [par obj], [ref_objid] ]
        /* get previously seen object (as previously copied to tctx, and return its reference */
        int ref_objid = duk_get_int(ctx, -1);
        has_ref=1;
        cprintf("looking for cached object #%d\n", ref_objid);
        duk_pop(ctx); // [ [par obj] ]
        cprintf("Circular/Duplicate Reference to %s Detected\n", duk_get_string(ctx, -2));
        // replace the copied object on top of tctx stack with the reference
        duk_push_global_stash(tctx);                   // [ [par obj], [global stash] ]
        if (!duk_get_prop_string(tctx, -1, "objById")) // [ [par obj], [global stash], [object|undef] ]
        {
            fprintf(stderr, "big time error: this should never happen\n");
            // well, it did.  Unrelated memory corruption.  However we should exit
            exit(1);
            duk_pop_2(tctx); // [ [par obj] ]
            return (objid);  // leave empty object there
        }
        duk_push_sprintf(tctx, "%d", ref_objid); //[ [par obj], [global stash], [stash_obj], [objid] ]
        if( !duk_get_prop(tctx, -2) )                  //[ [par obj], [global stash], [stash_obj], [obj_ref] ]
        {
            // this really shouldn't happen either. If it does, we may infinitely recurse.
            duk_pop_3(tctx);
            cprintf("ref object not found in stash, going to enum_object\n");
            goto enum_object;
        }
        //printenum(tctx,-1);
        duk_insert(tctx, -4); //[ [obj_ref], [par obj], [global stash], [stash_obj] ]
        duk_pop_3(tctx);      //[ [obj_ref] ]

        cprintf("copied ref\n");
        return (objid); // stop recursion here.
    }
    duk_pop(ctx);

    /* if we get here, we haven't seen this object before so
       we label this object with unique number
       If it is an array, we need to deal with it on the tctx stack only */
    if(!duk_is_array(ctx, -1))
    {
        /* Use duk_def_prop with DUK_DEFPROP_FORCE so the tag write
           succeeds even when the source is Object.freeze()d (or
           Object.preventExtensions()'d).  Frozen sources are reachable
           from globals via e.g. tough-cookie's `exports.PrefixSecurityEnum
           = Object.freeze({...})`, and the plain put_prop_string used to
           throw "not extensible" mid-copy and abort `new rampart.thread`.
           The tag is a hidden symbol (filtered out unless callers pass
           DUK_ENUM_INCLUDE_HIDDEN), and rpthr_clean_obj removes it at the
           end of the copy, so adding it temporarily to a frozen source is
           invisible to user code. */
        duk_push_string(ctx, DUK_HIDDEN_SYMBOL("objRefId"));
        duk_push_int(ctx, objid);
        duk_def_prop(ctx, -3,
            DUK_DEFPROP_HAVE_VALUE
          | DUK_DEFPROP_HAVE_WRITABLE     | DUK_DEFPROP_WRITABLE
          | DUK_DEFPROP_HAVE_CONFIGURABLE | DUK_DEFPROP_CONFIGURABLE
          | DUK_DEFPROP_HAVE_ENUMERABLE   /* not enumerable */
          | DUK_DEFPROP_FORCE);
    }

    /* in tctx, put it where we can find it later */
    //[ [par obj] ]
    duk_push_global_stash(tctx);                   //[ [par obj], [global stash] ]
    if (!duk_get_prop_string(tctx, -1, "objById")) //[ [par obj], [global stash], [object|undef] ]
    {                                              //[ [par obj], [global stash], [undefined] ]
        duk_pop(tctx);                             //[ [par obj], [global stash] ]
        duk_push_object(tctx);                     //[ [par obj], [global stash], [new_stash_obj] ]
    }
    /* copy the object on the top of stack to objById object */
    cprintf("assigning object id=%d\n", objid);
    duk_push_sprintf(tctx, "%d", objid);      //[ [par obj], [global stash], [stash_obj], [objid] ]
    duk_dup(tctx, -4);                        //[ [par obj], [global stash], [stash_obj], [objid], [copy of par obj] ]
    duk_put_prop(tctx, -3);                   //[ [par obj], [global stash], [stash_obj->{objid:copy of par obj} ]
    duk_put_prop_string(tctx, -2, "objById"); //[ [par obj], [global stash->{"objById":[stash_obj]} ]
    duk_pop(tctx);                            //[ [par obj] ]
    /************** END dealing with circular references ***************************/

    //    cprintf("%s type %d (obj=%d) cfunc=%d, func=%d, obj=%d, obj already in tctx=%d\n",((prev)?prev:"null"),duk_get_type(ctx,-1), DUK_TYPE_OBJECT,
    //            duk_is_c_function(ctx,-1), duk_is_function(ctx,-1), duk_is_object(ctx,-1), duk_has_prop_string( tctx,-1,s ));

    enum_object:

    /*  get keys,vals inside ctx object on top of the stack
        and copy to the tctx object on top of the stack     */

    src_obj_idx = duk_normalize_index(ctx, -1);

    duk_enum(ctx, src_obj_idx, DUK_ENUM_INCLUDE_HIDDEN|DUK_ENUM_INCLUDE_SYMBOLS|DUK_ENUM_SORT_ARRAY_INDICES);
    while (duk_next(ctx, -1, 0))   /* key only - value fetched explicitly below */
    {
        s = duk_get_string(ctx, -1);
        /* this is an internal flag and should not be copied to threads */
        if(!strcmp(s, "\xffobjRefId") )
        {
            duk_pop(ctx);
            continue;
        }

        /* Lightweight check: is this an own property and what are its
           attribute flags?  Uses duk_get_prop_attrs (rampart-added
           duktape API) which reads duk_propdesc directly without
           allocating a descriptor object every property -- significantly
           faster than the duk_get_prop_desc + JS-level inspection path
           on the hot copy loop.                                       */
        duk_uint_t prop_attrs = 0;
        duk_dup(ctx, -1);                                  /* dup key (consumed) */
        int is_own = duk_get_prop_attrs(ctx, src_obj_idx, &prop_attrs);
        int is_accessor = is_own && (prop_attrs & DUK_PROPATTR_ACCESSOR);

        if (is_accessor)
        {
            /* === OWN ACCESSOR ===
               Preserve getter/setter as an accessor on the target rather
               than invoking the getter and storing the snapshot as data.
               Avoids `this`-dependent or throwing getters breaking the
               copy (e.g. Express's `req.protocol` whose getter inspects
               `this.connection.encrypted`).                            */
            /* Attribute flags came from the lightweight check above. */
            int prop_enum_flag = (prop_attrs & DUK_PROPATTR_ENUMERABLE) != 0;
            int prop_conf_flag = (prop_attrs & DUK_PROPATTR_CONFIGURABLE) != 0;

            /* For an accessor we still need the get/set functions, so
               fall back to duk_get_prop_desc here -- only for accessors,
               which are rare on cross-thread-copied objects.            */
            duk_dup(ctx, -1);   /* dup key */
            duk_get_prop_desc(ctx, src_obj_idx, 0);
            /* stack: [..., src_obj, enum, key, desc] */

            /* Determine whether to overwrite an existing target property.
               Same logic as the data path: skip clobber unless target's
               existing property is a configurable accessor (WHATWG
               lazy-load placeholders).                                 */
            int can_overwrite = 0;
            if (duk_has_prop_string(tctx, -1, s)) {
                duk_push_global_object(tctx);
                duk_get_prop_string(tctx, -1, "Object");
                duk_get_prop_string(tctx, -1, "getOwnPropertyDescriptor");
                duk_dup(tctx, -5);
                duk_push_string(tctx, s);
                if (duk_pcall(tctx, 2) == 0 && duk_is_object(tctx, -1)) {
                    int t_is_accessor = duk_has_prop_string(tctx, -1, "get")
                                     || duk_has_prop_string(tctx, -1, "set");
                    duk_get_prop_string(tctx, -1, "configurable");
                    int t_is_configurable = duk_to_boolean(tctx, -1);
                    duk_pop(tctx);
                    if (t_is_accessor && t_is_configurable) can_overwrite = 1;
                }
                duk_pop_3(tctx);
            }

            if ((!duk_has_prop_string(tctx, -1, s) || can_overwrite) &&
                (!is_global || (strcmp(s, "console") != 0 && strcmp(s, "performance") != 0)))
            {
                duk_idx_t tobj_idx_before = duk_get_top_index(tctx);
                duk_uint_t defflags = 0;

                /* push the key on tctx for duk_def_prop */
                duk_push_string(tctx, s);

                /* getter: copy if present and callable */
                int have_get = 0;
                if (duk_get_prop_string(ctx, -1, "get") && !duk_is_undefined(ctx, -1)) {
                    if (duk_is_callable(ctx, -1)) {
                        objid = copy_any(ctx, tctx, -1, objid, 0);
                        defflags |= DUK_DEFPROP_HAVE_GETTER;
                        have_get = 1;
                    }
                }
                duk_pop(ctx);

                /* setter: copy if present and callable */
                int have_set = 0;
                if (duk_get_prop_string(ctx, -1, "set") && !duk_is_undefined(ctx, -1)) {
                    if (duk_is_callable(ctx, -1)) {
                        objid = copy_any(ctx, tctx, -1, objid, 0);
                        defflags |= DUK_DEFPROP_HAVE_SETTER;
                        have_set = 1;
                    }
                }
                duk_pop(ctx);

                if (have_get || have_set) {
                    defflags |= DUK_DEFPROP_HAVE_ENUMERABLE;
                    if (prop_enum_flag) defflags |= DUK_DEFPROP_ENUMERABLE;
                    defflags |= DUK_DEFPROP_HAVE_CONFIGURABLE;
                    if (prop_conf_flag) defflags |= DUK_DEFPROP_CONFIGURABLE;
                    if (can_overwrite) defflags |= DUK_DEFPROP_FORCE;
                    duk_def_prop(tctx, tobj_idx_before, defflags);
                } else {
                    /* Neither get nor set was copyable (e.g. native c_fn
                       with state we can't recreate).  Drop the key we
                       pushed and skip silently.                        */
                    duk_set_top(tctx, tobj_idx_before + 1);
                }
            }

            duk_pop(ctx);   /* descriptor */
            duk_pop(ctx);   /* key */
            continue;
        }

        /* === DATA PROPERTY (own or inherited) ===
           Stack here is [..., src_obj, enum, key].  duk_get_prop_attrs
           above consumed its key dup and returned via out param, so
           there is no descriptor object to pop.                      */
        if (is_own) {
            /* Own data property: duk_get_prop cannot invoke any getter,
               so skip the duk_safe_call overhead.  This is the common
               case (most properties on most copied objects).            */
            duk_dup(ctx, src_obj_idx);
            duk_dup(ctx, -2);   /* key */
            duk_get_prop(ctx, -2);   /* value */
            duk_remove(ctx, -2);     /* drop src_obj dup */
            /* stack: [..., src_obj, enum, key, value] */
        } else {
            /* Inherited: the property could be data OR an accessor
               defined up the prototype chain.  Use duk_safe_call so a
               throwing prototype-accessor (Express's req.protocol case)
               is contained.                                             */
            duk_dup(ctx, src_obj_idx);
            duk_dup(ctx, -2);   /* key */
            if (duk_safe_call(ctx, rp_thread_safe_get_prop, NULL, 2, 1) != 0) {
                /* prototype accessor threw at copy time - skip silently
                   (worker likely re-sets up the property via re-required
                   modules).  Log to aid diagnosis.                      */
                const char *errmsg = duk_safe_to_string(ctx, -1);
                fprintf(stderr,
                    "rpthr_copy_obj: getter for '%s' threw during copy (%s); property dropped\n",
                    s ? s : "?", errmsg ? errmsg : "?");
                duk_pop(ctx);   /* error */
                duk_pop(ctx);   /* key */
                continue;
            }
            /* stack: [..., src_obj, enum, key, value] */
        }

        /* If this property exists, run specified function */
        if(!has_ref && !strcmp(s, "\xffobjOnCopyCallback") )
        {
            duk_dup(ctx, -1); // the callback
            duk_dup(ctx, src_obj_idx);  // the object
            duk_call(ctx, 1); // call callback(object)
            duk_pop(ctx);     //discard return, and proceed as usual
            do_finalizer=1;
        }

        cprintf("copying %s\n",s);

        /* can_overwrite check (same as before) */
        int can_overwrite = 0;
        if (duk_has_prop_string(tctx, -1, s)) {
            duk_push_global_object(tctx);
            duk_get_prop_string(tctx, -1, "Object");
            duk_get_prop_string(tctx, -1, "getOwnPropertyDescriptor");
            duk_dup(tctx, -5);
            duk_push_string(tctx, s);
            if (duk_pcall(tctx, 2) == 0 && duk_is_object(tctx, -1)) {
                int t_is_accessor = duk_has_prop_string(tctx, -1, "get")
                                 || duk_has_prop_string(tctx, -1, "set");
                duk_get_prop_string(tctx, -1, "configurable");
                int t_is_configurable = duk_to_boolean(tctx, -1);
                duk_pop(tctx);
                if (t_is_accessor && t_is_configurable) can_overwrite = 1;
            }
            duk_pop_3(tctx);
        }

        if ( (!duk_has_prop_string(tctx, -1, s) || can_overwrite) &&
            (!is_global || (strcmp(s, "console") != 0 && strcmp(s, "performance") != 0))
        ){
            objid=copy_any(ctx, tctx, -1, objid, is_global);
            duk_put_prop_string(tctx, -2, s);
        }

        duk_pop(ctx);   /* value */
        duk_pop(ctx);   /* key */
    }

    /* remove enum from stack */
    duk_pop(ctx);

    // there are many functions that aren't ready for this yet and will
    // barf if the finalizer is called several times.  For now, only use with
    // objects that have a objOnCopyCallback callback.
    if(do_finalizer) {
        /* add finalizers back in */
        duk_get_finalizer(ctx, -1);
        if(!duk_is_undefined(ctx, -1))
        {
            objid=copy_any(ctx, tctx, -1, objid, 0);
            duk_set_finalizer(tctx, -2);
        }
        duk_pop(ctx);
    }

    // flag object as copied, in case needed by some function in the future (currently used in redis module)
    duk_push_true(tctx);
    duk_put_prop_string(tctx, -2, DUK_HIDDEN_SYMBOL("thread_copied"));

    // also used in redis module
    if (duk_has_prop_string(tctx, -1, DUK_HIDDEN_SYMBOL("proxy_obj")) )
    {
        //printenum(tctx, -1);
        duk_get_prop_string(tctx, -1, DUK_HIDDEN_SYMBOL("proxy_obj"));
        duk_push_proxy(tctx, -1);
        //printf("--------------------------------------------\n");
        //printenum(tctx, -1);
    }

    /* keep count */
    return objid;
}

void rpthr_copy_global(duk_context *ctx, duk_context *tctx)
{
    duk_push_global_object(ctx);
    duk_push_global_object(tctx);
    /* rpthr_copy_obj expects objects on top of both stacks */
    rpthr_copy_obj(ctx, tctx, 0, 0);
    /* remove hidden symbols and stash-cache used for reference tracking */

    rpthr_clean_obj(ctx, tctx);
    /* remove global object from both stacks */
    duk_pop(ctx);
    duk_del_prop_string(tctx, -1, DUK_HIDDEN_SYMBOL("arrRefPtr") );
    duk_pop(tctx);
//    rpthr_copy_stash(ctx, tctx); // copy stash too
}

/* ******************************************
  END FUNCTIONS FOR COPYING BETWEEN DUK HEAPS
********************************************* */

/* *******************************************
START FUNCTIONS FOR COPY/PASTE PUT AND GET
 ********************************************* */

// copy locking
#define CPLOCK RP_MLOCK(rp_cp_lock)
#define CPUNLOCK RP_MUNLOCK(rp_cp_lock)
//#define CPLOCK do { printf("%d - %d - CP Locking, last=%d\n",thread_local_thread_num,__LINE__,cplastlock); RP_MLOCK(rp_cp_lock); printf("%d - %d - CP Locked\n",thread_local_thread_num,__LINE__); cplastlock=thread_local_thread_num;} while(0)
//#define CPUNLOCK do { printf("%d - %d - CP Unlocking\n",thread_local_thread_num,__LINE__); RP_MUNLOCK(rp_cp_lock); cplastlock=-thread_local_thread_num;printf("%d - %d - CP Unlocked\n",thread_local_thread_num,__LINE__);} while(0)

//clipboard locking
//_Atomic volatile int lastlock = 0, cplastlock=0;
//#define CBLOCKLOCK do { printf("%d - %d - Locking, %s last=%d\n",thread_local_thread_num,__LINE__, lastlock>-1 ?"LOCKED":"",lastlock); fflush(stdout);RP_PTLOCK(&cblock); printf("%d - %d - Locked\n",thread_local_thread_num,__LINE__); fflush(stdout);lastlock=thread_local_thread_num;} while(0)
//#define CBLOCKUNLOCK do { printf("%d - %d - Unlocking\n",thread_local_thread_num,__LINE__);fflush(stdout); RP_PTUNLOCK(&cblock); lastlock=-thread_local_thread_num;printf("%d - %d - Unlocked\n",thread_local_thread_num,__LINE__);fflush(stdout);} while(0)
#define CBLOCKLOCK RP_PTLOCK(&cblock)
#define CBLOCKUNLOCK RP_PTUNLOCK(&cblock)

#define pipe_err do{\
    fprintf(stderr,"pipe error in rampart.thread %s:%d\n", __FILE__, __LINE__);\
}while(0)

/* Notification-pipe I/O macros.  EPIPE / EBADF on the notification
   pipe is normal during teardown races (peer's read end closed, or
   pipe fd closed by another teardown path).  In those cases just
   return -1 silently; the caller deals with the failure.  For other
   errors print a diagnostic but still don't exit -- aborting the
   whole process for one stale thread's pipe state is unjustified
   and can cascade into segfaults if other threads are mid-teardown.  */
#define thrwrite(b,c) ({\
    int r=0;\
    if(thr->writer>-1) {\
        r=write(thr->writer, (b),(c));\
        if(r==-1 && errno != EPIPE && errno != EBADF) {\
            fprintf(stderr, "thread write failed: '%s' at %d, fd:%d\n",strerror(errno),__LINE__,thr->writer);\
        }\
    }\
    r;\
})

#define thrread(b,c) ({\
    int r=0;\
    if(thr->reader>-1) {\
        r= read(thr->reader,(b),(c));\
        if(r==-1 && errno != EPIPE && errno != EBADF) {\
            fprintf(stderr, "thread read failed: '%s' at %d\n",strerror(errno),__LINE__);\
        }\
    }\
    r;\
})

void put_to_clipboard(duk_context *ctx, duk_idx_t val_idx, char *key)
{
    val_idx = duk_normalize_index(ctx, val_idx);

    duk_push_object(ctx);
    duk_dup(ctx, val_idx);
    duk_put_prop_string(ctx, -2, "val");

    CPLOCK;
    if(cpctx==NULL)
        cpctx=duk_create_heap(NULL, NULL, NULL, NULL, duk_rp_fatal);

    duk_push_global_stash(cpctx);

    //cpctx: [ cpctx_global_stash ]

    duk_push_object(cpctx);
    //cpctx: [ cpctx_global_stash, holder_object ]

    //copy object with key "val" to new cpctx object
    // do not increment refcnt on way in.
    rpthr_copy_obj(ctx, cpctx, 0, 1);
    rpthr_clean_obj(ctx, cpctx);
    //cpctx: [ cpctx_global_stash, holder_object_filled ]

    duk_put_prop_string(cpctx, -2, key);
    //cpctx: [ cpctx_global_stash(with-holder) ]

    /* Clear the ptr->copied-array cache */
    duk_push_global_object(cpctx);
    duk_del_prop_string(cpctx, -1, DUK_HIDDEN_SYMBOL("arrRefPtr"));
    duk_pop(cpctx);

    RP_EMPTY_STACK(cpctx);
    //cpctx: []

    CPUNLOCK;
    duk_pop(ctx);
}


duk_ret_t rp_thread_put(duk_context *ctx)
{
    duk_size_t len;
    const char *key = REQUIRE_LSTRING(ctx, 0, &len, "thread.put: First argument must be a string (key)");
    int i=0;

    if(duk_is_undefined(ctx, 1))
        RP_THROW(ctx, "thread.put: Second argument is a variable to store and must be defined");

    /* Put value (at index 1) to clipboard while key (at index 0)
       is still on the stack, keeping the key pointer valid.  Do NOT
       duk_remove the key before the thrwrite loop below or Duktape
       may GC the interned string while we're still reading from it. */
    put_to_clipboard(ctx, 1, (char *)key);

    CBLOCKLOCK;

    len++; //include \0

    for (i=0;i<nrpthreads;i++)
    {
        RPTHR *thr=__atomic_load_n(&rpthread[i], __ATOMIC_ACQUIRE);
        if( !thr )
            continue;   /* being created by another thread */
        if( RPTHR_TEST(thr, RPTHR_FLAG_WAITING) )
        {
            thrwrite(&len, sizeof(duk_size_t));
            thrwrite(key, len);
        }
    }
    CBLOCKUNLOCK;

    duk_remove(ctx, 0);   /* key no longer needed; safe to remove now */
    return 0;
}

static duk_ret_t _thread_get_del(duk_context *ctx, char *key, int del)
{
    if(cpctx==NULL)
        return 0;

    CPLOCK;

    duk_push_global_stash(cpctx);
    //cpctx: [ cpctx_global_stash ]
    if( !duk_get_prop_string(cpctx, -1, key) )
    {
        RP_EMPTY_STACK(cpctx);
        CPUNLOCK;
        return 0;
    }
    //cpctx: [ cpctx_global_stash, holder_object_filled ]

    //copy object with key "val" to ctx object
    duk_push_object(ctx);
    rpthr_copy_obj(cpctx, ctx, 0, 0);
    rpthr_clean_obj(cpctx, ctx);

    /* Clear the ptr->copied-array cache */
    duk_push_global_object(ctx);
    duk_del_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("arrRefPtr"));
    duk_pop(ctx);

    if(del)
    {
        duk_pop(cpctx);
        //cpctx: [ cpctx_global_stash ]
        duk_del_prop_string(cpctx, -1, key); //the delete
        duk_pop(cpctx);
        //cpctx: []
    }
    RP_EMPTY_STACK(cpctx);

    //cpctx: []

    CPUNLOCK;

    duk_get_prop_string(ctx, -1, "val");
    duk_remove(ctx, -2);

    return 1;
}

#define LATE_LOCK   0
#define EARLY_LOCK  1
#define GET_NODEL   0
#define GET_DEL     1

duk_ret_t get_from_clipboard(duk_context *ctx, char *key)
{
    if(!_thread_get_del(ctx, key, GET_NODEL))
        duk_push_undefined(ctx); //we need to push onto the stack when called internally
    return 1;
}

duk_ret_t del_from_clipboard(duk_context *ctx, char *key)
{
    if(!_thread_get_del(ctx, key, GET_DEL))
        duk_push_undefined(ctx); //we need to push onto the stack when called internally
    return 1;
}


#define closepipes do{\
    CBLOCKLOCK;\
    RPTHR_CLEAR(thr, RPTHR_FLAG_WAITING);\
    close(thr->reader);\
    close(thr->writer);\
    thr->reader=-1;\
    thr->writer=-1;\
    CBLOCKUNLOCK;\
}while(0)

/* Close the pipe only if onGet is not using it.  waitfor() borrows the
   same per-thread pipe; tearing it down on exit would clear
   RPTHR_FLAG_WAITING and leave every onGet subscriber permanently deaf
   (rp_thread_put only notifies threads with that flag set).
   onget_remove() uses the bare closepipes: it owns the teardown. */
#define closepipes_unless_onget do{ if(!getev) closepipes; }while(0)

#define openpipes(_thr, _locked) ({\
    int _fd[2];\
    int _ret=0;\
    if(!_locked)CBLOCKLOCK;\
    if ((_thr)->reader > -1 && (_thr)->writer > -1) {\
        /* Already open.  onGet holds a long-lived pipe and created its\
           event on that exact fd; replacing it here (from waitfor) would\
           orphan the event and send every later put to a pipe nobody\
           reads.  Reuse it instead. */\
        RPTHR_SET((_thr), RPTHR_FLAG_WAITING);\
        _ret=1;\
    } else if (rp_pipe(_fd) == -1){\
        fprintf(stderr, "thread pipe creation failed\n");\
        _ret=0;\
    } else {\
        (_thr)->reader=_fd[0];\
        (_thr)->writer=_fd[1];\
        RPTHR_SET((_thr), RPTHR_FLAG_WAITING);\
        _ret=1;\
    }\
    CBLOCKUNLOCK;\
    _ret;\
})

#define KEYLIST struct onget_keylist_s
KEYLIST {
    char          *key;
    KEYLIST       *next;
    KEYLIST       *prev;

    /* UAF guard.  A JS onGet callback may call sub.remove() -- e.g.
       BroadcastChannel.close() from its own onmessage -- which unlinks
       and frees entries that the onget_event walk still holds pointers
       to, including the `prev` it captured before the call.  While a
       walk is active, onget_remove unlinks and marks `dead` instead of
       freeing, chaining onto onget_dead_list; the walk drains it on the
       way out.  Deferring also keeps the address reserved, so the "%p"
       stash keys cannot collide with a newly allocated entry. */
    int            dead;
    KEYLIST       *dnext;
};

#define GETEV struct onget_ev_s
GETEV {
    struct event *e;
    KEYLIST *keys;
};

__thread GETEV *getev=NULL;

/* >0 while onget_event() is walking getev->keys.  See KEYLIST.dead. */
__thread int      onget_walk_depth = 0;
__thread KEYLIST *onget_dead_list  = NULL;

/* Free entries onget_remove() deferred while a walk was in progress. */
static void onget_drain_dead(void)
{
    KEYLIST *k = onget_dead_list;

    onget_dead_list = NULL;
    while(k)
    {
        KEYLIST *next = k->dnext;
        free(k->key);
        free(k);
        k = next;
    }
}

/* Read exactly n bytes from the notification pipe.  Returns 1 on success,
   0 if nothing was pending, -1 on error or a truncated record.  Callers
   hold CBLOCK, and rp_thread_put() writes each record under the same lock,
   so a record is never split across a lock boundary; the loop is here for
   EINTR and for short reads on a full pipe. */
static int onget_read_full(RPTHR *thr, void *buf, size_t n)
{
    unsigned char *p = (unsigned char *)buf;
    size_t got = 0;

    while(got < n)
    {
        int r;

        if(thr->reader < 0)
            return got ? -1 : 0;

        r = read(thr->reader, p + got, n - got);
        if(r > 0)
        {
            got += (size_t)r;
            continue;
        }
        if(r == 0)                       /* EOF */
            return got ? -1 : 0;
        if(errno == EINTR)
            continue;
        return got ? -1 : 0;
    }
    return 1;
}

/* True if the notification pipe has data ready, without blocking. */
static int onget_pipe_ready(RPTHR *thr)
{
    struct pollfd pfd;

    if(thr->reader < 0)
        return 0;
    pfd.fd      = thr->reader;
    pfd.events  = POLLIN;
    pfd.revents = 0;
    return poll(&pfd, 1, 0) > 0 && (pfd.revents & POLLIN);
}

static void onget_event(evutil_socket_t fd, short events, void* arg)
{
    RPTHR *thr=get_current_thread();
    duk_context *ctx = thr->ctx;
    char *waitkey=NULL;
    KEYLIST *entry;
    duk_idx_t cb_idx;
    duk_size_t len=0;

    /* Drain every queued notification, not just one.  The pipe is shared
       by all onGet keys in this thread, so consuming a single record per
       wakeup lets an unrelated backlog (e.g. notifications whose
       subscribers have since been removed) delay delivery arbitrarily --
       messages sat behind it and appeared to be lost.  Held across the
       whole drain so deferred entry frees are released once at the end. */
    onget_walk_depth++;

    for(;;)
    {
    CBLOCKLOCK;

    /* Nothing left: done draining. */
    if(!onget_pipe_ready(thr))
    {
        CBLOCKUNLOCK;
        break;
    }

    /* On read failure (EPIPE/EBADF during shutdown), abandon this
       wakeup -- pipe was closed underneath us by a teardown race.  */
    if (onget_read_full(thr, &len, sizeof(duk_size_t)) <= 0)
    {
        CBLOCKUNLOCK;
        break;
    }

    REMALLOC(waitkey, len);

    if (onget_read_full(thr, waitkey, len) <= 0)
    {
        CBLOCKUNLOCK;
        free(waitkey);
        waitkey = NULL;
        break;
    }

    CBLOCKUNLOCK;

    entry  = getev ? getev->keys : NULL;
    cb_idx = -1;

    while(entry)
    {
        char *matchkey;

        /* Unlinked by a callback earlier in this same walk; kept alive
           only so our pointers stay valid.  Skip it. */
        if(entry->dead)
        {
            entry = entry->next;
            continue;
        }
        matchkey = entry->key;
        duk_size_t mlen = strlen(matchkey);

        if(mlen>0 && matchkey[mlen-1]=='*')
            mlen-=1;
        else if(len>mlen)
            mlen=len;

        if(!mlen || strncmp(matchkey, waitkey, mlen)==0)
        {
            if(cb_idx==-1)
            {
                duk_push_global_stash(ctx);
                if(!duk_get_prop_string(ctx, -1, "waitfor_cbs"))
                {
                    fprintf(stderr, "internal error getting onGet callback");
                    duk_set_top(ctx, 0);
                    free(waitkey);
                    waitkey = NULL;
                    goto drained;
                }
                duk_remove(ctx, -2);//stash
                cb_idx=duk_get_top_index(ctx);
            }
            duk_push_sprintf(ctx, "%p", entry);
            if(duk_get_prop(ctx, cb_idx))
            {
                // when callback is called, entry might get removed and freed
                // and wpev might get nulled and freed
                KEYLIST *prev=entry->prev;

                //this
                duk_push_sprintf(ctx, "this_%p", entry);
                duk_get_prop(ctx, cb_idx);

                //key
                duk_push_string(ctx, waitkey);

                // val
                if(!_thread_get_del(ctx, waitkey, GET_NODEL))
                    duk_push_undefined(ctx);

                // match (different from key if glob or empty)
                duk_push_string(ctx, entry->key);

                if(duk_pcall_method(ctx, 3))
                {
                    const char *errmsg = rp_push_error(ctx, -1, "onGet - error in callback:", rp_print_error_lines);
                    fprintf(stderr, "%s\n", errmsg);
                }
                duk_pop(ctx);//TODO: check for false
                //check if list altered
                if(!getev) //if no entries at all
                {
                    free(waitkey);
                    waitkey = NULL;
                    goto drained;
                }
                if(!prev && getev->keys != entry)//if we were the first, and now the first changed
                {
                    entry=getev->keys;
                    continue;
                }
                else if (prev && prev->next != entry) //if in list, but we were removed
                {
                    entry=prev->next;
                    continue;
                }
            }
        }
        entry=entry->next;
    }
    duk_set_top(ctx, 0);
    free(waitkey);
    waitkey = NULL;

    /* A callback may have torn everything down (stopwait_async, or the
       last subscriber removed); nothing left to drain into. */
    if(!getev)
        break;
    }

drained:

    free(waitkey);
    duk_set_top(ctx, 0);

    /* Re-arm on every path.  The event is EV_READ without EV_PERSIST, so
       any return that skips this permanently deafens the thread to onGet
       notifications.  getev is NULL only when it was already torn down. */
    if(getev)
        event_add(getev->e,NULL);

    if(!--onget_walk_depth) onget_drain_dead();
}

static duk_ret_t onget_remove(duk_context *ctx)
{
    if(!getev)
    {
        duk_push_false(ctx);
        return 1;
    }

    KEYLIST *entry=getev->keys, *rementry;

    duk_push_this(ctx);
    if(! duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("entry")))
    {
        duk_push_false(ctx);
        return 1;
    }
    rementry = duk_get_pointer(ctx, -1);
    duk_pop(ctx);

    while(entry)
    {
        if(entry == rementry)
        {
            if(entry == getev->keys)
            {
                getev->keys=entry->next;
                if(getev->keys)
                    getev->keys->prev=NULL;
            }
            else
            {
                entry->prev->next = entry->next;
                if(entry->next)
                    entry->next->prev = entry->prev;
            }
            duk_del_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("entry"));
            break;
        }
        entry=entry->next;
    }

    if(!entry)
    {
        duk_push_false(ctx);
        return 1;
    }

    if(!getev->keys)
    {
        RPTHR *thr=get_current_thread();
        closepipes;
        event_del(getev->e);
        event_free(getev->e);
        free(getev);
        getev=NULL;
    }

    duk_push_global_stash(ctx);
    duk_get_prop_string(ctx, -1, "waitfor_cbs");
    duk_push_sprintf(ctx, "%p", entry);
    duk_del_prop(ctx, -2);

    duk_push_sprintf(ctx, "this_%p", entry);
    duk_del_prop(ctx, -2);

    if(onget_walk_depth)
    {
        /* onget_event is mid-walk and may still hold this entry, or hold
           it as another entry's captured `prev`.  It is unlinked above,
           so it will not be dispatched again; defer the free until the
           walk unwinds. */
        entry->dead  = 1;
        entry->dnext = onget_dead_list;
        onget_dead_list = entry;
    }
    else
    {
        free(entry->key);
        free(entry);
    }

    duk_push_true(ctx);
    return 1;
}

static duk_ret_t rp_onget(duk_context *ctx)
{
    RPTHR *thr=get_current_thread();
    const char *key=REQUIRE_UTF8(ctx, 0, "thread.onGet: first argument must be a String (key)");
    REQUIRE_FUNCTION(ctx, 1, "thread.onGet: second argument must be a function (callback)");

    KEYLIST *entry=NULL;

    duk_idx_t retidx = duk_push_object(ctx);

    duk_push_global_stash(ctx);

    if(!getev)
    {
        CALLOC(entry, sizeof(KEYLIST));
        entry->key=strdup(key);
        duk_push_object(ctx);
        duk_dup(ctx, -1);
        duk_put_prop_string(ctx, -3, "waitfor_cbs");

        duk_push_sprintf(ctx, "%p", entry);
        duk_dup(ctx, 1);
        duk_put_prop(ctx, -3);

        duk_push_sprintf(ctx, "this_%p", entry);
        duk_dup(ctx, retidx);
        duk_put_prop(ctx, -3);

        openpipes(thr, LATE_LOCK);

        CALLOC(getev,sizeof(GETEV));
        getev->e = event_new(thr->base, thr->reader, EV_READ, onget_event, getev);
        getev->keys=entry;
        event_add(getev->e,NULL);
    }
    else
    {
        duk_get_prop_string(ctx, -1, "waitfor_cbs");

        CALLOC(entry, sizeof(KEYLIST));
        entry->key=strdup(key);

        duk_push_sprintf(ctx, "%p", entry);
        duk_dup(ctx, 1);
        duk_put_prop(ctx, -3);

        duk_push_sprintf(ctx, "this_%p", entry);
        duk_dup(ctx, retidx);
        duk_put_prop(ctx, -3);

        entry->next=getev->keys;
        getev->keys->prev=entry;
        getev->keys=entry;
    }

    duk_push_pointer(ctx, entry);
    duk_put_prop_string(ctx, retidx, DUK_HIDDEN_SYMBOL("entry"));
    duk_push_c_function(ctx, onget_remove, 0);
    duk_put_prop_string(ctx, retidx, "remove");

    duk_pull(ctx, retidx);
    return 1;
}

/* Notifications waitfor() reads that are not the key it is waiting on.
   They belong to onGet subscribers, and onget_event() cannot run while
   waitfor blocks the loop, so dropping them loses the message for good.
   Collect them and put them back on the pipe on the way out -- collected
   rather than rewritten immediately, so waitfor does not re-read its own
   requeued records and spin. */
typedef struct { char *key; duk_size_t len; } ONGET_STASH;

static void onget_stash_add(ONGET_STASH **a, int *n, int *cap,
                            const char *key, duk_size_t len)
{
    char *copy;

    if(*n == *cap)
    {
        *cap = *cap ? *cap * 2 : 8;
        REMALLOC(*a, (size_t)*cap * sizeof(ONGET_STASH));
    }
    copy = malloc(len);
    if(!copy)
        return;
    memcpy(copy, key, len);
    (*a)[*n].key = copy;
    (*a)[*n].len = len;
    (*n)++;
}

/* Requeue and release.  Caller must not hold CBLOCK. */
static void onget_stash_flush(RPTHR *thr, ONGET_STASH *a, int n)
{
    int i;

    if(!a)
        return;
    CBLOCKLOCK;
    for(i = 0; i < n; i++)
    {
        if(getev && thr->writer > -1)
        {
            thrwrite(&a[i].len, sizeof(duk_size_t));
            thrwrite(a[i].key, a[i].len);
        }
        free(a[i].key);
    }
    CBLOCKUNLOCK;
    free(a);
}

static duk_ret_t _thread_waitfor(duk_context *ctx, const char *key, const char *funcname, int del, int locked)
{
    char *waitkey=NULL;
    duk_size_t len, lastlen=64;
    RPTHR *thr = get_current_thread();
    //int fd[2];
    int to=-1; // indefinite/forever
    uint64_t timemarker, tmcur;
    struct pollfd ufds[1];
    struct timespec ts;
    int pret;
    ONGET_STASH *stash=NULL;
    int nstash=0, capstash=0;

    if(!duk_is_undefined(ctx, 1))
        to=REQUIRE_POSINT(ctx, 1, "thread.%s: second argument, if provided, must be a positive number (milliseconds)", funcname);

    if(!openpipes(thr, locked))
        return 0;
    
    if(!to) /* return immediately if to==0 */
        return _thread_get_del(ctx, (char *)key, del);

    ufds[0].fd = thr->reader;
    ufds[0].events = POLLIN;

    REMALLOC(waitkey, lastlen);
    clock_gettime(CLOCK_REALTIME, &ts);
    //timespec_get(&ts, TIME_UTC);
    timemarker = ts.tv_sec *1000 + ts.tv_nsec/1000000;

    //wait for a message from any other thread that a var has been updated
    while(1)
    {
        if((pret = poll(ufds, 1, to)) == -1)
            pipe_err;

        // timeout
        if(pret==0)
        {
            free(waitkey);
            onget_stash_flush(thr, stash, nstash);
            closepipes_unless_onget;
            return 0;
        }

        CBLOCKLOCK;

        /* On read failure (EPIPE/EBADF during shutdown), treat as a
           clean timeout: bail out of the waitfor loop instead of
           reading garbage `len` and over-allocating.                  */
        if (thrread(&len, sizeof(duk_size_t)) <= 0)
        {
            CBLOCKUNLOCK;
            free(waitkey);
            onget_stash_flush(thr, stash, nstash);
            closepipes_unless_onget;
            return 0;
        }

        if(lastlen<len)
            REMALLOC(waitkey, len);

        if (thrread(waitkey, len) <= 0)
        {
            CBLOCKUNLOCK;
            free(waitkey);
            onget_stash_flush(thr, stash, nstash);
            closepipes_unless_onget;
            return 0;
        }

        CBLOCKUNLOCK;

        if(strcmp(key, waitkey)==0)
        {
            onget_stash_flush(thr, stash, nstash);
            closepipes_unless_onget;
            free(waitkey);
            return _thread_get_del(ctx, (char *)key, del);
        }

        /* Not ours -- hand it back to onGet rather than dropping it. */
        onget_stash_add(&stash, &nstash, &capstash, waitkey, len);

        clock_gettime(CLOCK_REALTIME, &ts);
        //timespec_get(&ts, TIME_UTC);
        tmcur = ts.tv_sec *1000 + ts.tv_nsec/1000000;
        if(to > -1)
        {
            /* out of time; a negative value would make poll() wait forever */
            if(tmcur > timemarker && tmcur - timemarker >= (uint64_t)to)
            {
                free(waitkey);
                onget_stash_flush(thr, stash, nstash);
                closepipes_unless_onget;
                return 0;
            }
            if(tmcur > timemarker)
                to -= (int)( tmcur - timemarker );
        }
        timemarker = tmcur;
    }
}

duk_ret_t rp_thread_get(duk_context *ctx)
{
    const char *key = REQUIRE_UTF8(ctx, 0, "thread.get: First argument must be a string (key)");
    duk_ret_t ret;

    // lock early so we don't get a message in pipe before we set it up
    if(!duk_is_undefined(ctx,1))
        CBLOCKLOCK;

    ret = _thread_get_del(ctx, (char*)key, GET_NODEL);
    if(!ret && !duk_is_undefined(ctx,1))
        ret = _thread_waitfor(ctx, key, "get", GET_NODEL, EARLY_LOCK);
    else if (!duk_is_undefined(ctx,1)) // if ret && defined
        CBLOCKUNLOCK;

    return ret;
}

duk_ret_t rp_thread_del(duk_context *ctx)
{
    const char *key = REQUIRE_UTF8(ctx, 0, "thread.del: First argument must be a string (key)");

    duk_ret_t ret;

    if(!duk_is_undefined(ctx,1))
        CBLOCKLOCK;;

    ret = _thread_get_del(ctx, (char *)key, GET_DEL);
    if(!ret && !duk_is_undefined(ctx,1))
        ret = _thread_waitfor(ctx, key, "del", GET_DEL, EARLY_LOCK);
    else if (!duk_is_undefined(ctx,1)) // if ret && defined
        CBLOCKUNLOCK;;

    return ret;
}


static duk_ret_t rp_thread_waitfor(duk_context *ctx)
{
    duk_size_t len;
    const char *key = REQUIRE_LSTRING(ctx, 0, &len, "thread.waitfor: First argument must be a string (key)");

    return _thread_waitfor(ctx, key, "waitfor", GET_NODEL, LATE_LOCK);
}

static duk_ret_t rp_thread_getwait(duk_context *ctx)
{
    duk_ret_t ret;
    duk_size_t len;
    const char *key = REQUIRE_LSTRING(ctx, 0, &len, "thread.getwait: First argument must be a string (key)");

    ret = _thread_get_del(ctx, (char *)key, GET_NODEL);
    if(ret)
        return ret;

    return _thread_waitfor(ctx, key, "getwait", GET_NODEL, LATE_LOCK);
}

/* ******************************************
  END FUNCTIONS FOR COPY/PASTE PUT AND GET
********************************************* */

/* ******************************************
  START FUNCTIONS FOR CREATING NEW THREADS
********************************************* */

static RPTHR* get_first_unused()
{
    int i=0;

    for (i=0;i<nrpthreads;i++)
    {
        if( ! RPTHR_TEST(rpthread[i], RPTHR_FLAG_IN_USE) )
            return rpthread[i];
    }

    return NULL;
}

// get number of threads that are active
// if **alist is not NULL, make a list of active thread numbers (needs free)
int get_thread_count(int **alist)
{
    int i=0, ret=0;

    for (i=0;i<nrpthreads;i++)
    {
        if( RPTHR_TEST(rpthread[i], RPTHR_FLAG_IN_USE) )
            ret++;
    }

    if(alist)
    {
        int *list = NULL, li=0;

        if(!ret) //won't happen, should always have the main thread
        {
            *alist=NULL;
            return ret;
        }

        REMALLOC(list, sizeof(int) * ret);
        for (i=0;i<nrpthreads;i++)
        {
            if( RPTHR_TEST(rpthread[i], RPTHR_FLAG_IN_USE) )
                list[li++]=i;
        }
        // bug fix: changed alist=&list to *alist = list to correctly return list to caller - 2026-02-27
        *alist = list;
    }

    return ret;
    
}

static duk_context *new_context(RPTHR *thr)
{
    duk_context *pctx=NULL, *tctx = duk_create_heap(NULL, NULL, NULL, NULL, duk_rp_fatal);
    int thrno = get_thread_num();
    int bare = RPTHR_TEST(thr, RPTHR_FLAG_BARE);

    if (bare)
        duk_init_context_bare(tctx);
    else
        duk_init_context(tctx);  //fresh copy of all the rampart extra goodies

    //creating a thread inside another thread that is not the main thread.  proceed with caution.
    // we definitely don't want to use main_ctx, cuz no amount of locking will help.
    if(thrno)
        pctx = rpthread[thrno]->ctx;
    // main_ctx is created first. If main_ctx is NULL, we are right now creating it.
    // so don't copy to self
    else if (main_ctx)
        pctx=main_ctx;

    if(pctx && !bare)
    {
        /* No lock is taken for this copy, and none must be: this runs with
           THRLOCK held (rp_new_thread), and a second tracked lock taken
           here waits on the fork lock while a thread that is preparing a
           fork waits for THRLOCK.  Each side then waited for the other
           until the fork gave up after 3 seconds ("WARN: There are 1 held
           locks outside this thread ... while trying to fork"), and now
           and then the process ended there (thread-test under the
           sanitizer build, about 1 run in 20).

           The copy is safe without one because pctx is only ever used by
           the thread that is running here: it is this thread's own
           context, or main_ctx when the main thread creates the thread.
           No module writes to another thread's context (rampart-lmdb used
           to write its environment list into main_ctx from any thread,
           which is what a lock here once worked around; that list is
           plain C now). */
        rpthr_copy_global(pctx, tctx);
        // we don't want copied rampart events
        duk_push_object(tctx);
        duk_put_global_string(tctx, DUK_HIDDEN_SYMBOL("jsevents"));
    }
    else if (bare)
    {
        /* Still need the jsevents hidden symbol for the events backbone. */
        duk_push_object(tctx);
        duk_put_global_string(tctx, DUK_HIDDEN_SYMBOL("jsevents"));
    }

    // add some info in each thread
    if (!duk_get_global_string(tctx, "rampart"))
    {
        fprintf(stderr, "Failed to get rampart global\n"); //this will never happen
        exit(1);
    }
    duk_push_int(tctx, (int)thr->index);
    duk_put_prop_string(tctx, -2, "thread_id");


    // check for transpile polyfills
    duk_eval_string(tctx,
        "(function(){"
            "if(global._TrN_Sp && global._TrN_Sp.load){"
                "var load=global._TrN_Sp.load;"
                "global._TrN_Sp={};"
                "load();"
            "}"
        "})();");

    RP_EMPTY_STACK(tctx);

    return tctx;
}


static void remove_from_parent(RPTHR *thr)
{
    RPTHR *pthr=thr->parent;
    int i=0, lasti=-1;

    /* The parent may already have closed (process.exit and thr.terminate()
       close an idle parent before its busy children): its list is then
       freed and its count 0.  Called under THRLOCK. */
    if(!pthr || !pthr->children || !pthr->nchildren)
        return;
    // several children could be attempting to do this at once
    rp_debug_printf("thread %d has %d children, removing %p\n", (int)pthr->index, pthr->nchildren, thr);
    for(i=0; i<pthr->nchildren; i++)
    {
        if(lasti > -1)
        {
            //copy over the entry for thr and splice the rest
            pthr->children[lasti]=pthr->children[i];
            lasti=i;
        }
        else if(pthr->children[i] == thr)
            lasti=i;  //if last loop, no matter, we leave it there and decrement count anyway.  It will be freed/realloced later
    }

    if(lasti == -1)
        return;     /* not in the list: nothing to take off the count */

    pthr->nchildren--;
    rp_debug_printf("now have %d children\n", pthr->nchildren);
}

void rp_close_thread(RPTHR *thr)
{
    int i=0;

    rp_debug_printf("CLOSE THREAD, thread=%d, base=%p\n", (int)thr->index, thr->base);
    if(! RPTHR_TEST(thr, RPTHR_FLAG_IN_USE))
        return;

    /* Drain rampart.event doevents that are queued on this thread's
     * base but haven't dispatched yet.  Must happen while ctx and base
     * are still valid so we can do the refcount accounting and
     * clipboard cleanup; skipping this would leak refcount + the
     * trigger var in the clipboard for every orphaned doevent. */
    rp_jsev_sweep_thread(thr);

    /* Sweep setTimeout/setInterval/setImmediate/setMetronome events that
     * were scheduled by this thread (or its ws-context).  Their EVARGS
     * live in the global `tohead` SLIST but their libevent `e` lives on
     * THIS thread's base; if we leave them in tohead and free the base
     * below, the final free_tos() at process exit will call event_del()
     * on a dangling pointer and abort in libevent's mutex code (the
     * base's mutex is already destroyed).                              */
    {
        extern struct slisthead tohead;
        EVARGS *ev, *evtmp;
        SLISTLOCK;
        SLIST_FOREACH_SAFE(ev, &tohead, entries, evtmp)
        {
            if (ev->ctx == thr->htctx || ev->ctx == thr->wsctx)
            {
                SLIST_REMOVE(&tohead, ev, ev_args, entries);
                event_del(ev->e);
                event_free(ev->e);
                free(ev);
            }
        }
        SLISTUNLOCK;
    }

    thr->flags=0; //reset all flags

    if(thr->htctx)
    {
        duk_destroy_heap(thr->htctx);
        thr->htctx=NULL;
    }

    if(thr->wsctx)
    {
        duk_destroy_heap(thr->wsctx);
        thr->wsctx=NULL;
    }

    thr->ctx=NULL; //it was the same as one of the above, so no free.

    if(thr->dnsbase)
        evdns_base_free(thr->dnsbase, 0);

    thr->dnsbase=NULL;
    event_base_free(thr->base);
    thr->base=NULL;

    free(thr->children);
    thr->children=NULL;
    thr->nchildren=0;
    rp_debug_printf("STILL CLOSE THREAD\n");
    if(thr->fin_cb && thr->ncb)
    {

        for (i=0;i<thr->ncb;i++)
        {
            //run callback with user arg
            (thr->fin_cb[i])(thr->fin_cb_arg[i]);
            free(thr->fin_cb_arg[i]);
        }
        free(thr->fin_cb);
        free(thr->fin_cb_arg);

        thr->fin_cb=NULL;
        thr->fin_cb_arg=NULL;
        thr->ncb=0;
    }
    rp_debug_printf("CLOSE THREAD -- remove from parent\n");
    {
        int notmain = (thr->index != 0);
        remove_from_parent(thr);
        /* last: everything this thread owned is gone (see rp_nthreads_open) */
        if (notmain) (void)__sync_fetch_and_sub(&rp_nthreads_open, 1);
    }
}

/* what to do after fork:
    - Actual pthreads are gone, clean up the mess
    - Make current thread thread 0
    - change main_ctx to thr[cur]->ctx
    - set thread_local_thread_num = 0
    - close others
*/

RPTHR **saved_threads=NULL;

void rp_post_fork_clean_threads()
{
    duk_context *ctx=NULL;

    rp_nthreads_open = 0;   /* the other pthreads did not survive the fork */

    // we cannot safely destroy the duk_contexts as that will trigger finalizers
    // which should not be run twice in two different processes, or before we are ready.
    // Best to just leave it somewhere, and make it addressable so valgrind doesn't complain

    //printf("post_fork htctx=%p, wsctx=%p, thrno=%d\n", (get_current_thread())->htctx, (get_current_thread())->wsctx, get_thread_num());

    saved_threads = rpthread;
    ctx=(get_current_thread())->htctx;
    (get_current_thread())->htctx=NULL;
    rpthread=NULL;
    nrpthreads=0;

    // Unlocking a mutex that isn't locked results in "undefined behavior"
    // Works fine on linux.
    // Unlocking a mutex which wasn't locked in this thread is not good.
    // Locking or unlocking a mutex held by a thread that has disappeared after fork
    //   will cause all kinds of bad things (linux kernel sends sigterm and reports it in syslog).
    // rp_claim_all_locks() uses pthread_mutex_trylock() and waits for locks to be held in the current thread.
    // And now that we have them and we have forked:
    rp_unlock_all_locks(0);

    //redo CPLOCK
    rp_remove_lock(rp_cp_lock);
    cp_lock=NULL;
    REMALLOC(cp_lock, sizeof(pthread_mutex_t));
    rp_cp_lock=RP_MINIT(cp_lock);
    RPTHR_SET(rp_cp_lock, RPTHR_LOCK_FLAG_FREELOCK);


    // make a new thread structure for this thread, and replace mainthr
    mainthr=rp_new_thread(RPTHR_FLAG_THR_SAFE, ctx);
    mainthr->base = event_base_new();
    mainthr->dnsbase=rp_make_dns_base(mainthr->ctx, mainthr->base);
    RPTHR_SET(mainthr, RPTHR_FLAG_BASE);
    thread_local_thread_num = 0;
    mainthr->index=0;
    main_ctx=mainthr->ctx;
    return;
}


#ifdef __CYGWIN__
/* On Cygwin/MSYS2, /etc/resolv.conf doesn't exist and the Windows DNS
   code in libevent is not compiled (needs _WIN32).
   Use dlopen to call GetNetworkParams from iphlpapi.dll to get the
   system DNS servers, then add them to the evdns base manually. */

typedef struct { char String[4*4]; } CYGWIN_IP_ADDR_STR;
typedef struct cygwin_ip_addr_string {
    struct cygwin_ip_addr_string *Next;
    CYGWIN_IP_ADDR_STR IpAddress;
    CYGWIN_IP_ADDR_STR IpMask;
    unsigned long Context;
} CYGWIN_IP_ADDR_STRING;
typedef struct {
    char HostName[128+4];
    char DomainName[128+4];
    CYGWIN_IP_ADDR_STRING *CurrentDnsServer;
    CYGWIN_IP_ADDR_STRING DnsServerList;
    unsigned int NodeType;
    char ScopeId[256+4];
    unsigned int EnableRouting;
    unsigned int EnableProxy;
    unsigned int EnableDns;
} CYGWIN_FIXED_INFO;
typedef unsigned long (*cygwin_GetNetworkParams_fn)(CYGWIN_FIXED_INFO *, unsigned long *);

int rp_cygwin_add_dns_servers(struct evdns_base *dnsbase)
{
    void *lib;
    cygwin_GetNetworkParams_fn fn;
    CYGWIN_FIXED_INFO *info = NULL;
    unsigned long size = sizeof(CYGWIN_FIXED_INFO);
    unsigned long ret;
    int added = 0;

    lib = dlopen("iphlpapi.dll", RTLD_LAZY);
    if (!lib) return -1;

    fn = (cygwin_GetNetworkParams_fn)dlsym(lib, "GetNetworkParams");
    if (!fn) { dlclose(lib); return -1; }

    info = malloc(size);
    if (!info) { dlclose(lib); return -1; }

    ret = fn(info, &size);
    if (ret == 111 /* ERROR_BUFFER_OVERFLOW */) {
        free(info);
        info = malloc(size);
        if (!info) { dlclose(lib); return -1; }
        ret = fn(info, &size);
    }

    if (ret == 0 /* ERROR_SUCCESS */) {
        CYGWIN_IP_ADDR_STRING *ns = &info->DnsServerList;
        while (ns) {
            if (ns->IpAddress.String[0]) {
                if (evdns_base_nameserver_ip_add(dnsbase, ns->IpAddress.String) == 0)
                    added++;
            }
            ns = ns->Next;
        }
    }

    free(info);
    dlclose(lib);
    return added > 0 ? 0 : -1;
}
#endif /* __CYGWIN__ */

/* give a new evdns base the system's nameservers */
void rp_dns_base_add_system_nameservers(struct evdns_base *dnsbase)
{
#if defined(__CYGWIN__)
    /* On Cygwin, /etc/resolv.conf doesn't exist and the _WIN32 path
       in libevent isn't compiled. Use the Windows DNS API directly. */
    if (rp_cygwin_add_dns_servers(dnsbase) != 0)
        evdns_base_nameserver_ip_add(dnsbase, "1.1.1.1");
#elif defined(_WIN32)
    /* native Windows: libevent reads the adapters' DNS servers itself
       (without a resolv.conf it would fall back to 127.0.0.1) */
    if (evdns_base_config_windows_nameservers(dnsbase) != 0 ||
        evdns_base_count_nameservers(dnsbase) == 0)
        evdns_base_nameserver_ip_add(dnsbase, "1.1.1.1");
#else
    evdns_base_resolv_conf_parse(dnsbase, DNS_OPTIONS_ALL, "/etc/resolv.conf");
#endif
}

struct evdns_base *rp_make_dns_base(duk_context *ctx, struct event_base *base)
{
    /* each thread can/should (but doesn't have to) have a dnsbase.
       If not provided rampart-net will make one for each dns request.
       It should be made before the event loop starts */

    struct evdns_base *dnsbase = rp_evdns_base_new(base,
        EVDNS_BASE_DISABLE_WHEN_INACTIVE );

    if(!dnsbase)
        RP_THROW(ctx, "rampart (new thread) - error creating dnsbase");

    rp_dns_base_add_system_nameservers(dnsbase);

    return dnsbase;
}


RPTHR *rp_new_thread(uint16_t flags, duk_context *ctx)
{
    THRLOCK;
    uint16_t thread_no=nrpthreads;
    RPTHR *ret=NULL;

    if( !(ret=get_first_unused()) )
    {
        if(nrpthreads == RP_MAX_THREADS)
        {
            THRUNLOCK;
            return NULL;
        }

        /* The table is allocated once, at its largest: other threads read
           rpthread[n] without THRLOCK (get_current_thread()), and growing
           it with realloc() moved it under them -- a read of the freed
           table (ASan, with 150 threads being created).  32 KB. */
        if (!rpthread)
        {
            REMALLOC(rpthread, sizeof(RPTHR*) * RP_MAX_THREADS );
            memset(rpthread, 0, sizeof(RPTHR*) * RP_MAX_THREADS);
        }
        REMALLOC(ret, sizeof(RPTHR) );
        memset(ret, 0, sizeof(RPTHR));
        ret->index=(uint16_t)thread_no;
        RP_PTINIT(&ret->flaglock);
        /* Publish the entry only when it is complete, and count it last.
           Lock-free readers loop to nrpthreads; they must still skip an
           empty slot (plain stores are not ordered between threads:
           thread.put() crashed on a NULL one). */
        __atomic_store_n(&rpthread[thread_no], ret, __ATOMIC_RELEASE);
        __atomic_store_n(&nrpthreads, (uint16_t)(thread_no + 1), __ATOMIC_RELEASE);
    }


    ret->flags=flags;

    RPTHR_SET(ret, RPTHR_FLAG_IN_USE);
    rp_debug_printf("CREATED THR %d\n", thread_no);

    if(ctx)
        ret->htctx=ctx;
    else
        ret->htctx=new_context(ret);

    ret->ctx=ret->htctx;  //start with htctx, switch temporarily if in websockets.
    ret->fin_cb=NULL;
    ret->fin_cb_arg=NULL;
    ret->ncb=0;
    ret->base=NULL;
    ret->dnsbase=NULL;
    ret->wsctx=NULL;
    ret->parent=NULL;
    ret->children=NULL;
    ret->nchildren=0;
    ret->reader=-1;
    ret->writer=-1;
    ret->pending_jsev_head=NULL;
    if(ret->index !=0 ) //if not main thread
    {
        //set our parent thread
        RPTHR *pthr = get_current_thread();

        (void)__sync_fetch_and_add(&rp_nthreads_open, 1);
        int pindex=pthr->nchildren;

        ret->parent = pthr;

        // set self as a child of parent
        pthr->nchildren++;
        REMALLOC(pthr->children, sizeof(RPTHR*) * pthr->nchildren);

        pthr->children[pindex]=ret;
        rp_debug_printf("Added child %d to %d\n", ret->index, pthr->index);
    }

    if(!ret->ctx) {
        THRUNLOCK;
        return NULL;
    }
    if( RPTHR_TEST(ret, RPTHR_FLAG_SERVER) )
        ret->wsctx=new_context(ret);

    THRUNLOCK;

    return ret;
}

/* ******************************************
  END FUNCTIONS FOR CREATING NEW THREADS
********************************************* */

/* ******************************************
  START JS FUNCTIONS FOR CREATE/EXEC THREADS
********************************************* */
static int32_t cbidx=0;
static int32_t varidx=0;
#define RPTINFO struct rp_thread_info

RPTINFO {
    void              *bytecode;        // bytecode of function executed in child thread
    size_t             bytecode_sz;     // size of above
    int32_t            index;           // growing number to make key for parent callback function in hidden object
    int32_t            varindex;        // same but for copying arguments via cpctx
    struct event      *e;               // event for both parent and child
    RPTHR             *thr;             // rampart thread of child
    RPTHR             *parent_thr;      // current rampart thread (or parent thread if in child)
};


static struct timeval immediate={0,0};
static struct timeval fiftyms={0,50000};

static RPTINFO *clean_info(RPTINFO *info)
{
    if(!info)
        return info;
    if(info->bytecode)
        free(info->bytecode);
    if(info->e)
    {
        event_del(info->e);
        event_free(info->e);
    }

    free(info);
    return NULL;
}

// callback (if exists) in parent thread
static void do_parent_callback(evutil_socket_t fd, short events, void* arg)
{
    RPTINFO *info     = (RPTINFO *)arg;
    RPTHR   *thr      = info->parent_thr;
    duk_context *ctx  = thr->ctx;
    char objkey[16];

    sprintf(objkey,"c%lu",(unsigned long)info->index);
    if( !duk_get_global_string(ctx, DUK_HIDDEN_SYMBOL("rp_thread_callbacks")) )
        RP_THROW(ctx, "rampart.thread: callbacks in parent thread have disappeared"); //this won't happen (i hope)

    // the stored parent callback function
    duk_get_prop_string(ctx, -1, objkey);
    duk_del_prop_string(ctx, -2, objkey);  //remove it.  We only need it once.
    // the return value
    if(info->varindex > -1)
    {
        char key[16];

        snprintf(key, 16, "\xff%d", (int) info->varindex);
        _thread_get_del(ctx, key, GET_DEL); //get and delete
    }
    else
        duk_push_undefined(ctx);

    info=clean_info(info);

    if(!duk_is_function(ctx, -2))
    {
        rp_debug_printf("failed to get function indexed at %s\n", objkey);
        safeprintstack(ctx);
        RP_THROW(ctx,"CALLBACK FUNCTION INDEX LOOKUP ERROR");
    }

    rp_debug_printf("running parent javascript callback\n");

    if(duk_is_object(ctx, -1))
    {
        if(duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("error"))) {
            duk_push_undefined(ctx); // [ func, obj, errmsg, undefined ]
            duk_replace(ctx, -3); // [ func, undefined, errmsg ]
        }
        // else no pop, leave undefined on stack  [ func, objval, undefined ]
    }
    else
        duk_push_undefined(ctx); // [ func, val, undefined ]

    if(duk_pcall(ctx, 2))
    {
        const char *errmsg = rp_push_error(ctx, -1, "thr.exec() - error in parent thread callback:", rp_print_error_lines);
        fprintf(stderr, "%s\n", errmsg);
    }
    RP_EMPTY_STACK(ctx);
}

#define ev_add(a,b) do{ rp_debug_printf("thread.c:%d #%d- adding %p\n",__LINE__, get_thread_num(),(a)); event_add(a,b);}while(0)

// execute in thread, from event loop
static void thread_doevent(evutil_socket_t fd, short events, void* arg)
{
    RPTINFO *info     = (RPTINFO *)arg;
    RPTHR   *thr      = info->thr;
    duk_context *ctx  = thr->ctx;
    void *buf=NULL;
    struct event *tev=info->e;

    buf = duk_push_fixed_buffer(ctx, info->bytecode_sz);
    memcpy(buf, (const void *)info->bytecode, info->bytecode_sz);
    duk_load_function(ctx);

    if(info->varindex > -1)
    {
        char key[16];

        snprintf(key, 16, "\xff%d", (int) info->varindex);
        _thread_get_del(ctx, key, GET_DEL); //get and delete
    }
    else
        duk_push_undefined(ctx);

    //printf("exec in %s\n", duk_to_string(ctx, -1));

    rp_debug_printf("running thread javascript callback, base =%p\n", thr->base);

    RPTHR_SET(thr, RPTHR_FLAG_ACTIVE);
    if(duk_pcall(ctx,1) != 0)
    {
        RPTHR_CLEAR(thr, RPTHR_FLAG_ACTIVE);
        const char *errmsg;

        duk_push_object(ctx);

        errmsg = rp_push_error(ctx, -2, "thr.exec() - error in thread callback:",rp_print_error_lines);
        //if we don't have a parent thread callback
        if(info->index == -1)
        {
            fprintf(stderr, "%s\n", errmsg);
            RPTHR_CLEAR(thr, RPTHR_FLAG_ACTIVE);
            goto end;
        }
        duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("error"));
    }
    RPTHR_CLEAR(thr, RPTHR_FLAG_ACTIVE);

    //error or results is at idx: -1

    //if no parent callback, discard js return value
    rp_debug_printf("checking if we have a callback - %s\n", (info->index == -1? "no": "yes"));
    if(info->index == -1)
        goto end;

    //encode and store return in cpctx if defined
    if(duk_is_undefined(ctx, -1))
    {
        info->varindex = -1;
    }
    else
    {
        int32_t ix;
        char key[16];

        THRLOCK;
        if(varidx == INT32_MAX)
        {
            varidx=0;
            ix=0;
        }
        else
            ix = varidx++;
        THRUNLOCK;

        info->varindex=ix;

        snprintf(key, 16, "\xff%d", (int) info->varindex);
        put_to_clipboard(ctx, -1, key);
    }

    /* The parent may have closed while we ran (process.exit or
     * thr.terminate() does not wait for a busy child): its base is then
     * gone.  rp_close_thread() frees it under THRLOCK, so check and queue
     * under the same lock, and drop the result if there is no parent. */
    THRLOCK;
    if(!RPTHR_TEST(info->parent_thr, RPTHR_FLAG_IN_USE) || !info->parent_thr->base)
    {
        THRUNLOCK;
        if(info->varindex > -1)
        {
            char key[16];

            snprintf(key, 16, "\xff%d", (int) info->varindex);
            _thread_get_del(ctx, key, GET_DEL); // discard the stored result
        }
        goto end;
    }

    rp_debug_printf("inserting event for parent callback for thread %d\n",info->parent_thr->index);
    info->e=event_new(info->parent_thr->base, -1, 0, do_parent_callback, info);
    /* ev_add PUBLISHES `info' to the parent's event loop: with the
     * immediate timeout, do_parent_callback can run (and clean_info()
     * free `info') on the parent thread before we return.  `info' must
     * not be touched after this line (was a use-after-free reading
     * info->index below; ASan-caught). */
    ev_add(info->e, &immediate);
    THRUNLOCK;
    event_free(tev);
    RP_EMPTY_STACK(ctx);
    return;

    end:
    // reached when there is no parent callback (info->index == -1) or no
    // parent left to run it: free everything ourselves.
    info=clean_info(info); //includes event_free((tev|info->e));

    RP_EMPTY_STACK(ctx);
}

// an event run inside a thread to shut down the thread
/* For an unref thread: is every thread that could still trigger one of its
   listeners finished?  The main thread counts as finished when it is not
   running JS and its event base is empty; another thread when it is an
   unref thread itself. */
static int rp_unref_nobody_left(RPTHR *self)
{
    int i, ret = 1;

    if (!mainthr || RPTHR_TEST(mainthr, RPTHR_FLAG_ACTIVE))
        return 0;
    if (mainthr->base && event_base_get_num_events(mainthr->base, EVENT_BASE_COUNT_ADDED))
        return 0;
    THRLOCK;
    for (i = 1; i < nrpthreads; i++)
    {
        RPTHR *t = rpthread[i];
        if (!t || t == self || t == mainthr || !RPTHR_TEST(t, RPTHR_FLAG_IN_USE))
            continue;
        if (!RPTHR_TEST(t, RPTHR_FLAG_UNREF) || RPTHR_TEST(t, RPTHR_FLAG_ACTIVE))
        {
            ret = 0;
            break;
        }
    }
    THRUNLOCK;
    return ret;
}

static void finalize_event(evutil_socket_t fd, short events, void* arg)
{
    struct event **e = (struct event **)arg;
    int npending=0, rpevents_pending=0;
    struct event_base *base=event_get_base(*e);
    RPTHR *thr = get_current_thread();
    duk_context *ctx = thr->ctx;

    //event_del(*e);

    if( !RPTHR_TEST(thr, RPTHR_FLAG_IN_USE) )
    {
        rp_debug_printf("ALREADY finalized in finalize_event\n");
        event_free(*e);
        free(arg);
        return;
    }

    /* check for pending rampart.event */
    if(duk_get_global_string(ctx, DUK_HIDDEN_SYMBOL("jsevents")) )
    {
        duk_enum(ctx,-1,0);
        while(duk_next(ctx, -1, 1))
        {
            //enum on value
            duk_enum(ctx, -1, 0);
            if(duk_next(ctx, -1, 0))
            {
                rpevents_pending=1;
                duk_pop_n(ctx, 4); //inner key, inner enum ,key, val
                break;
            }

            duk_pop_3(ctx);//inner enum, key,val
        }
        duk_pop(ctx);//enum
    }
    duk_pop(ctx);//jsevents or undefined

    /* An "unref" thread (new rampart.thread({unref:true})) is a helper that
       serves the other threads through rampart.event listeners.  Listeners
       alone do not keep it open once nobody is left who could trigger
       them: the main thread has no events and every other thread still in
       use is such a helper too.  Without this a script that started a
       helper and did not stop it could never exit. */
    if (rpevents_pending && RPTHR_TEST(thr, RPTHR_FLAG_UNREF) && rp_unref_nobody_left(thr))
        rpevents_pending = 0;

    npending= rpevents_pending + event_base_get_num_events(base, EVENT_BASE_COUNT_ADDED);

    // if we have pending events, or parent thread is active in JS and might add events, keep going
    if(!npending && !RPTHR_TEST(thr->parent, RPTHR_FLAG_ACTIVE))
    {
        // check if any child threads left in use
        if(thr->nchildren != 0) {
            rp_debug_printf("still have %d children\n", thr->nchildren);
            goto goagain;
        }
        event_free(*e);
        free(arg);
        rp_debug_printf("CLOSING thr %d\n", (int)thr->index);
        THRLOCK;
        rp_close_thread(thr);
        THRUNLOCK;
        pthread_exit(NULL);
        return;
    }

    goagain:
        ev_add(*e, &fiftyms);

}

// insert finalizers if none have been inserted already.
int rp_thread_close_children()
{
    int i=1, ret=0;
    struct event **e=NULL;
    RPTHR *thr;
    for (i=1;i<nrpthreads;i++)
    {
        thr = __atomic_load_n(&rpthread[i], __ATOMIC_ACQUIRE);
        if(
            thr &&      /* else being created by another thread */
            RPTHR_TEST(thr, RPTHR_FLAG_IN_USE) &&
            RPTHR_TEST(thr, RPTHR_FLAG_BASE  ) &&
         !  RPTHR_TEST(thr, RPTHR_FLAG_SERVER) &&   //server threads never exit
         !  RPTHR_TEST(thr, RPTHR_FLAG_KEEP_OPEN) ) //user specified to not autoclose.
        {
            if(!RPTHR_TESTSET(thr, RPTHR_FLAG_FINAL)) //test and set at same time with lock, avoid race
            {
                e=NULL;
                REMALLOC(e, sizeof(struct event *));
                *e=event_new(thr->base, -1, 0, finalize_event, e);
                rp_debug_printf("MANUALLY ADDING event finalizer for thread %d, thr=%p, ev=%p, flags=%x\n",thr->index, thr, *e, thr->flags);
                ev_add(*e, &immediate);
                ret=1;
                //if(!RPTHR_TEST(thr,RPTHR_FLAG_FINAL)) { printf("epic fail thr=%p,  %x\n", thr, thr->flags);exit(1); }
            }
        }
    }
    return ret;
}

// insert event that will shut it down from inside
// if called directly, 'this' must be on stack idx 0
// if triggered by finalizer, 'this' is already present
// BUT -- don't insert in loop if already inserted in rp_thread_close_children() above
static duk_ret_t finalize_thr(duk_context *ctx)
{
    struct event **e=NULL;
    RPTHR *thr=NULL;
    int thrno = 0;

    if(!duk_get_prop_string(ctx, 0, DUK_HIDDEN_SYMBOL("thr")))
    {
        duk_pop(ctx);
        return 0;
    }

    thrno=duk_get_int(ctx, -1);
    duk_pop(ctx);

    if(thrno >= nrpthreads)
        return 0;

    thr=rpthread[thrno];

    if( ! thr ||
        ! RPTHR_TEST(thr, RPTHR_FLAG_IN_USE)
    )
    {
        rp_debug_printf("ALREADY finalized in finalizer_thr\n");
        return 0;
    }

    /* If thr.terminate() has been called, the worker's own do_thread_setup
       will handle the close path.  Don't schedule a finalize_event on a
       base that's about to be freed -- the event allocation would leak
       and worst case the event could race with rp_close_thread.        */
    if (RPTHR_TEST(thr, RPTHR_FLAG_TERMINATING))
    {
        rp_debug_printf("finalize_thr: thread terminating, skipping\n");
        duk_del_prop_string(ctx, 0, DUK_HIDDEN_SYMBOL("thr"));
        return 0;
    }

    duk_del_prop_string(ctx, 0, DUK_HIDDEN_SYMBOL("thr"));

    if(thr->base && !RPTHR_TESTSET(thr, RPTHR_FLAG_FINAL ))
    {
        duk_push_undefined(ctx);
        duk_set_finalizer(ctx, 0);
        REMALLOC(e, sizeof(struct event *));
        *e=event_new(thr->base, -1, 0, finalize_event, e);
        rp_debug_printf("adding closer to base %p\n", thr->base);
        ev_add(*e, &immediate);
    }
    return 0;
}

/* Sweep state used by thr.terminate() to collect events to free after the
   foreach lock is released.  libevent docs are explicit that the foreach
   callback must NOT add/remove events from the base; event_free()
   implicitly does an event_del, so we can't call it inside the callback.
   We collect (event, arg, kind) tuples here and process them after
   event_base_foreach_event returns.                                    */
#define SWEEP_KIND_DOEVENT 1
#define SWEEP_KIND_ONGET   2

struct sweep_entry_s {
    struct event *ev;
    void         *arg;
    int           kind;
};

struct sweep_list_s {
    struct sweep_entry_s *items;
    size_t                len;
    size_t                cap;
};

/* foreach_event callback: collect any pending events that we own (so we
   can free their args and the event struct itself after the foreach
   returns).  Recognized kinds:
     - thread_doevent:  RPTINFO* (allocated bytecode + struct)
     - onget_event:     GETEV* (+ KEYLIST chain)
   finalize_event and unknown callbacks (rampart.event jsevents handled
   separately via rp_jsev_sweep_thread; curl/server/etc.) are skipped.   */
static int sweep_pending_event_cb(const struct event_base *base,
                                  const struct event *ev, void *arg)
{
    struct sweep_list_s *sl = (struct sweep_list_s *)arg;
    event_callback_fn cb = event_get_callback(ev);
    void *ev_arg        = event_get_callback_arg(ev);
    int kind = 0;
    (void)base;

    if      (cb == thread_doevent) kind = SWEEP_KIND_DOEVENT;
    else if (cb == onget_event)    kind = SWEEP_KIND_ONGET;
    else return 0; /* not ours -- skip */

    if (sl->len == sl->cap)
    {
        size_t ncap = sl->cap ? sl->cap * 2 : 8;
        struct sweep_entry_s *ni = realloc(sl->items, ncap * sizeof(*ni));
        if (!ni) return 1; /* abort iteration on OOM */
        sl->items = ni;
        sl->cap   = ncap;
    }
    sl->items[sl->len].ev   = (struct event *)ev;
    sl->items[sl->len].arg  = ev_arg;
    sl->items[sl->len].kind = kind;
    sl->len++;
    return 0;
}

/* Process the events collected by sweep_pending_event_cb.  Safe to call
   outside libevent's foreach lock -- this is where we event_free and
   free the user-args.                                                  */
static void sweep_drain(struct sweep_list_s *sl)
{
    size_t i;
    for (i = 0; i < sl->len; i++)
    {
        struct sweep_entry_s *e = &sl->items[i];
        if (e->kind == SWEEP_KIND_DOEVENT)
        {
            RPTINFO *info = (RPTINFO *)e->arg;
            if (info)
            {
                if (info->bytecode) free(info->bytecode);
                free(info);
            }
        }
        else if (e->kind == SWEEP_KIND_ONGET)
        {
            GETEV *gev = (GETEV *)e->arg;
            if (gev)
            {
                KEYLIST *kl = gev->keys;
                while (kl)
                {
                    KEYLIST *next = kl->next;
                    if (kl->key) free(kl->key);
                    free(kl);
                    kl = next;
                }
                free(gev);
                if (gev == getev) getev = NULL;
            }
        }
        if (e->ev)
        {
            event_del(e->ev);
            event_free(e->ev);
        }
    }
    free(sl->items);
    sl->items = NULL;
    sl->len = sl->cap = 0;
}

/* Close pipe fds and clear WAITING flag for a thread being terminated.
   Pipe was opened by openpipes() from waitfor or onGet registration.
   Must run in the worker's own thread (it touches the thread's reader/
   writer fds and __thread state).                                       */
static void close_pipes_locked(RPTHR *thr)
{
    if (thr->reader >= 0) { close(thr->reader); thr->reader = -1; }
    if (thr->writer >= 0) { close(thr->writer); thr->writer = -1; }
    RPTHR_CLEAR(thr, RPTHR_FLAG_WAITING);
}

/* One-shot helper run from inside the worker's event_base_loop to
   request loop break.  Called via event_base_once() from terminate_thread.
   This is needed because event_base_loop unconditionally clears the
   event_break flag at its entry (libevent event.c ~line 1979); a
   loopbreak issued from outside *before* the worker reaches that line
   would be lost.  This callback runs INSIDE the worker's loop, past the
   clear, so the loopbreak it issues is honored on the next iteration. */
static void terminate_break_cb(evutil_socket_t fd, short events, void *arg)
{
    struct event_base *base = (struct event_base *)arg;
    (void)fd; (void)events;
    if (base) event_base_loopbreak(base);
}

/* thr.terminate() -- forcible-but-graceful worker shutdown.
   Asks the worker's event_base_loop to exit at the end of its current
   iteration.  Issues loopbreak two ways to win the start-of-loop race:
     1. Schedule a 0-timeout event_base_once() that runs inside the loop
        and calls loopbreak from the worker's own context (race-free).
     2. Also call loopbreak directly to wake the loop if it's currently
        idle in epoll_wait.
   Any currently-running JS callback completes naturally; future-scheduled
   events on this base will NOT fire and their attached C allocations are
   swept in do_thread_setup before rp_close_thread runs.

   Idempotent: calling twice is a no-op. Calling on a thread that has
   already exited is a no-op.                                          */
/* Inner helper: terminate one worker.  Caller MUST hold THRLOCK.
   Returns 1 if a terminate was issued, 0 if not eligible / already
   terminating.  Idempotent.  Skips server threads (RPTHR_FLAG_SERVER)
   and, unless the process is exiting, threads marked KEEP_OPEN.       */
static int rp_thread_terminate_locked(RPTHR *thr, int exiting)
{
    struct timeval imm = {0, 0};
    if (!thr || !RPTHR_TEST(thr, RPTHR_FLAG_IN_USE) || !thr->base)
        return 0;
    if (RPTHR_TEST(thr, RPTHR_FLAG_SERVER))
        return 0;  /* server threads never exit */
    if (!exiting && RPTHR_TEST(thr, RPTHR_FLAG_KEEP_OPEN))
        return 0;  /* explicit user override */
    if (RPTHR_TESTSET(thr, RPTHR_FLAG_TERMINATING))
        return 0;  /* already terminating */

    /* In-loop loopbreak (race-safe even if worker hasn't entered loop yet).
       event_base_once allocates its own struct via libevent and is freed
       either when it fires or when event_base_free walks the once_events
       list during rp_close_thread.                                       */
    event_base_once(thr->base, -1, EV_TIMEOUT, terminate_break_cb,
                    thr->base, &imm);

    /* Also wake the loop if it's blocked in dispatch. */
    event_base_loopbreak(thr->base);
    return 1;
}

/* Public: terminate all child workers but server threads.  KEEP_OPEN ones
   too: left running, they held duk_rp_exit to its 2s cap and _exit(), which
   skips every finalizer on the main heap.  Called from duk_rp_exit
   (process.exit shutdown path) to replace the older drain-via-pump
   approach.  Each worker's do_thread_setup post-loop will sweep its
   queued events (without firing JS) and call rp_close_thread, which
   decrements mainthr->nchildren.                                       */
void rp_thread_terminate_children(void)
{
    int i;
    THRLOCK;
    for (i = 1; i < nrpthreads; i++)
        (void)rp_thread_terminate_locked(rpthread[i], 1);
    THRUNLOCK;
}

/* JS binding: thr.terminate() */
static duk_ret_t terminate_thread(duk_context *ctx)
{
    int thrno = 0;

    duk_push_this(ctx);
    if (!duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("thr")))
    {
        duk_pop_2(ctx);
        return 0;
    }
    thrno = duk_get_int(ctx, -1);
    duk_pop_2(ctx);

    if (thrno < 0 || thrno >= nrpthreads)
        return 0;

    THRLOCK;
    (void)rp_thread_terminate_locked(rpthread[thrno], 0);
    THRUNLOCK;

    /* The worker frees this slot as it exits and a new thread may reuse it.
       Drop the index, as close() does, so this wrapper never reaches it again. */
    duk_push_this(ctx);
    duk_del_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("thr"));
    duk_pop(ctx);
    return 0;
}

// insert into event loop
static duk_ret_t loop_insert(duk_context *ctx)
{
    duk_size_t len=0;
    duk_idx_t cbfunc_idx=-1, arg_idx=-1, to_idx=-1, thrfunc_idx=-1, obj_idx=-1;
    RPTINFO *info=NULL;
    RPTHR *thr=NULL, *curthr=get_current_thread();
    int thrno=-1;
    void *buf;
    char objkey[16];
    struct timeval timeout;
    duk_idx_t i=1;

#ifdef __CYGWIN__
    /* On Cygwin (Windows), open files cannot be deleted or renamed.
       Force Duktape GC so that any unreachable Python proxy objects
       (e.g. sqlite3 connections) are finalized, then run Python's
       cyclic garbage collector to break reference cycles and close
       file handles before the worker thread starts. */
    duk_gc(ctx, 0);
    duk_gc(ctx, 0);
    if (rp_python_gc_callback)
        rp_python_gc_callback();
#endif

    timeout.tv_sec=0;
    timeout.tv_usec=0;

    for(i=0; i<5; i++)
    {
        if(duk_is_function(ctx,i))
        {
            if(thrfunc_idx == -1)
                thrfunc_idx=i;
            else if(cbfunc_idx == -1)
                cbfunc_idx=i;
            else
                RP_THROW(ctx, "thr.exec: Too many functions as arguments.  Cannot pass a function as an argument to the thread function.");
        }
        else if(
            duk_is_object(ctx, i) &&
            !duk_is_array(ctx, i) &&
            (
                duk_has_prop_string(ctx,i,"threadFunc")   ||
                duk_has_prop_string(ctx,i,"threadDelay")  ||
                duk_has_prop_string(ctx,i,"callbackFunc") ||
                duk_has_prop_string(ctx,i,"threadArg")
            )
        )
            obj_idx=i;
        else if(arg_idx!=-1 && duk_is_number(ctx, i))
            to_idx=i;
        else if(!duk_is_undefined(ctx,i) && arg_idx ==-1)
            arg_idx=i;
        else if(!duk_is_undefined(ctx,i))
            RP_THROW(ctx, "thr.exec: unknown/unsupported argument #%d", i+1);
    }

    if(obj_idx != -1)
    {
        if(duk_get_prop_string(ctx, obj_idx, "threadFunc"))
            thrfunc_idx = duk_normalize_index(ctx, -1);
        else
            duk_pop(ctx);

        if(duk_get_prop_string(ctx, obj_idx, "threadDelay"))
            to_idx = duk_normalize_index(ctx, -1);
        else
            duk_pop(ctx);

        if(duk_get_prop_string(ctx, obj_idx, "callbackFunc"))
            cbfunc_idx = duk_normalize_index(ctx, -1);
        else
            duk_pop(ctx);

        if(duk_get_prop_string(ctx, obj_idx, "threadArg"))
            arg_idx = duk_normalize_index(ctx, -1);
        else
            duk_pop(ctx);
    }

    REQUIRE_FUNCTION(ctx, thrfunc_idx, "thr.exec: threadFunc must be provided in options object or as first parameter");
    if(cbfunc_idx != -1)
        REQUIRE_FUNCTION(ctx, cbfunc_idx, "thr.exec: callbackFunc must be a function");

    // check for built in c functions (but not the wrapper function with bytecode from a JS func in it)
    if(duk_is_c_function(ctx, thrfunc_idx) && !duk_has_prop_string(ctx, thrfunc_idx, DUK_HIDDEN_SYMBOL("bcfunc")))
    {
        RP_THROW(ctx,   "thr.exec - Directly passing of built-in c functions not supported.  Wrap it in a JavaScript function.\n"
                        "    Example:\n"
                        "       thr.exec(console.log, 'hello world'); //illegal, throws this error\n"
                        "       thr.exec(function(arg){console.log(arg);}, 'hello world'); //works with wrapper\n"
        );
    }

    //setup
    if(to_idx!=-1)
    {
        double to=REQUIRE_NUMBER(ctx, to_idx, "threadDelay value must be a positive number");

        if(to<0.0)
            RP_THROW(ctx, "threadDelay value must be a positive number");

        to/=1000.0;

        timeout.tv_sec = (time_t) to;
        timeout.tv_usec = (suseconds_t) ( (to-(double)timeout.tv_sec) * 1000000.0 );
    }

    duk_push_this(ctx);
    if(duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("thr")))
    {
        thrno=duk_get_int(ctx, -1);
        thr=rpthread[thrno];
    }
    duk_pop(ctx); //int

    if(thr==NULL)
        RP_THROW(ctx, "thr.exec: thread has terminated");

    if(thr->parent != curthr) //this might otherwise be fine, but messes up our thread/loop dependencies.
    {
        rp_debug_printf("failed exec, cannot run a thread created outside the current one\n");
        RP_THROW(ctx, "thr.exec: Cannot run a thread created outside the current one.");
    }
    // FIXME: mem leak when forked from a different thread and this one disappears.
    //        Perhaps we need to store it in a list with thread number, and when forked, clean up other threads.
    REMALLOC(info, sizeof(RPTINFO));

    info->bytecode=NULL;
    info->bytecode_sz=0;
    info->index=-1;
    info->varindex=-1;
    info->parent_thr=curthr;

    //copy bytecode to struct
    if( duk_get_prop_string(ctx, thrfunc_idx, DUK_HIDDEN_SYMBOL("bcfunc")) )
    {
        // this was already copied (we are grandchild thread)
        buf = duk_get_buffer_data(ctx, -1, &len);
        duk_pop(ctx);
    } else {
        duk_pop(ctx); //undef
        duk_dup(ctx, thrfunc_idx);
        duk_dump_function(ctx);
        buf = duk_get_buffer_data(ctx, -1, &len);
    }

    info->bytecode_sz=(size_t)len;
    REMALLOC(info->bytecode, info->bytecode_sz);
    memcpy(info->bytecode, buf, info->bytecode_sz);
    //copy arg to cpctx
    if(arg_idx != -1)
    {
        int32_t ix;
        char key[16];

        THRLOCK;
        if(varidx == INT32_MAX)
        {
            varidx=0;
            ix=0;
        }
        else
            ix = varidx++;
        THRUNLOCK;

        info->varindex=ix;

        snprintf(key, 16, "\xff%d", (int) ix);
        put_to_clipboard(ctx, arg_idx, key);
    }

    //insert function into function holding object, indexed by info->index
    if(cbfunc_idx!=-1)
    {
        int32_t ix;

        THRLOCK;
        if(cbidx == INT32_MAX)
        {
            cbidx=0;
            ix=0;
        }
        else
            ix = cbidx++;
        THRUNLOCK;

        sprintf(objkey,"c%d", ix);
        if( !duk_get_global_string(ctx, DUK_HIDDEN_SYMBOL("rp_thread_callbacks")) )
        {
            duk_push_object(ctx);
            duk_dup(ctx, -1);
            duk_put_global_string(ctx, DUK_HIDDEN_SYMBOL("rp_thread_callbacks"));
        }

        duk_dup(ctx, cbfunc_idx);
        duk_put_prop_string(ctx, -2, objkey);
        info->index=ix;
    }

    // add our thr struct;
    info->thr=thr;

    //check as late as possible if our thread closed
    if(!RPTHR_TEST(thr, RPTHR_FLAG_IN_USE) || !thr->base || !RPTHR_TEST(thr, RPTHR_FLAG_BASE))
    {
        if(info->bytecode)
            free(info->bytecode);
        free(info);

        if( event_base_get_num_events(get_current_thread()->base,
            EVENT_BASE_COUNT_ACTIVE|EVENT_BASE_COUNT_ADDED|EVENT_BASE_COUNT_VIRTUAL))
            RP_THROW(ctx, "thr.exec: Thread has already been closed");
        else if (cbfunc_idx!=-1)
        {
            duk_dup(ctx, cbfunc_idx);
            duk_push_object(ctx);
            duk_push_string(ctx, "thr.exec: Thread has already been closed");
            duk_put_prop_string(ctx, -2, "error");
            duk_call(ctx, 1);
            return 0;
        }
        else
        { 
            fprintf(stderr, "thr.exec: Error with no callback: Thread has already been closed\n");
            return 0;
        }
    }
    //insert into thread's event loop
    info->e = event_new(thr->base, -1, 0, thread_doevent, info);
    //printf("adding from %s\n", duk_to_string(ctx, tmpidx));
    rp_debug_printf("adding info event(%p) to base(%p)\n",info->e, thr->base);
    ev_add(info->e, &timeout);

    return 0;
}

static void *do_thread_setup(void *arg)
{
    RPTHR *thr=(RPTHR*)arg;

    //set the thread_local variable so we can always find our thr struct
    set_thread_num(thr->index);

    //start event loop
    event_base_loop(thr->base, EVLOOP_NO_EXIT_ON_EMPTY);

    /* If thr.terminate() was called from another thread, the loop above
       returned early via event_base_loopbreak with pending events still
       attached to this base.  Sweep their C-side allocations (RPTINFO
       bytecode + structs, GETEV/KEYLIST onGet entries) and event_free
       the event structs themselves before rp_close_thread frees the
       base.  Pipe fds also closed here since we won't go through
       closepipes/onget_remove normally.                                */
    if (RPTHR_TEST(thr, RPTHR_FLAG_TERMINATING))
    {
        struct sweep_list_s sl = { NULL, 0, 0 };
        if (thr->base)
            event_base_foreach_event((struct event_base *)thr->base,
                                     sweep_pending_event_cb, &sl);
        sweep_drain(&sl);
        close_pipes_locked(thr);
        THRLOCK;
        rp_close_thread(thr);
        THRUNLOCK;
    }

    return NULL;
}

static duk_ret_t close_thread(duk_context *ctx)
{
    duk_push_this(ctx);
    (void)finalize_thr(ctx);

    duk_del_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("thr"));

    return 0;
}

// get thread number of the thread created with new rampart.thread()
// -i.e. number of a thread from outside the thread.
duk_ret_t get_thread_id(duk_context *ctx)
{
    duk_push_this(ctx);

    if(!duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("thr")))
        return 0;

    return 1;
}

static duk_ret_t new_js_thread(duk_context *ctx)
{
    RPTHR *thr;
    pthread_attr_t attr;
    int keepopen=0;
    int bare=0;
    int unref=0;

    /* Accept either a legacy boolean (keepOpen) or an options object:
     *   new rampart.thread()
     *   new rampart.thread(true)                       // keepOpen
     *   new rampart.thread({keepOpen: true})
     *   new rampart.thread({bare: true})               // minimal globals
     *   new rampart.thread({keepOpen: true, bare: true})
     */
    if(!duk_is_undefined(ctx,0))
    {
        if (duk_is_boolean(ctx, 0))
        {
            keepopen = duk_get_boolean(ctx, 0);
        }
        else if (duk_is_object(ctx, 0) && !duk_is_function(ctx, 0) && !duk_is_array(ctx, 0))
        {
            if (duk_get_prop_string(ctx, 0, "keepOpen"))
                keepopen = duk_to_boolean(ctx, -1);
            duk_pop(ctx);
            if (duk_get_prop_string(ctx, 0, "bare"))
                bare = duk_to_boolean(ctx, -1);
            duk_pop(ctx);
            if (duk_get_prop_string(ctx, 0, "unref"))
                unref = duk_to_boolean(ctx, -1);
            duk_pop(ctx);
        }
        else
        {
            RP_THROW(ctx, "new rampart.thread - argument must be a boolean (keepOpen) or an options object {keepOpen, bare, unref}");
        }
    }

    if (!duk_is_constructor_call(ctx))
    {
        return DUK_RET_TYPE_ERROR;
    }

    thr = rp_new_thread(bare ? RPTHR_FLAG_BARE : 0, NULL);
    if(!thr)
        RP_THROW(ctx, "rampart.thread.new: error creating new thread");

    // make the base
    thr->base = event_base_new();
    thr->dnsbase=rp_make_dns_base(thr->ctx, thr->base);
    RPTHR_SET(thr, RPTHR_FLAG_BASE);
    rp_debug_printf("BASE NEW\n");

    if(keepopen)
        RPTHR_SET(thr, RPTHR_FLAG_KEEP_OPEN);
    if(unref)
        RPTHR_SET(thr, RPTHR_FLAG_UNREF);

    duk_push_this(ctx); //return object
    duk_push_int(ctx, (int)thr->index);
    duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("thr"));

    duk_push_c_function(ctx, finalize_thr, 1);
    duk_set_finalizer(ctx, -2);

    duk_push_c_function(ctx, loop_insert, 5);
    duk_put_prop_string(ctx, -2, "exec");

    duk_push_c_function(ctx, get_thread_id, 0);
    duk_put_prop_string(ctx, -2, "getId");

    duk_push_c_function(ctx, close_thread,0);
    duk_put_prop_string(ctx, -2, "close");

    duk_push_c_function(ctx, terminate_thread, 0);
    duk_put_prop_string(ctx, -2, "terminate");

    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);

    /* Match main thread's stack size so C modules with deep recursion
       (e.g. recursive template expansion with duk_call callbacks)
       don't hit stack overflow in child threads. */
    {
        size_t stack_size = 8 * 1024 * 1024; /* fallback: 8MB */
#ifndef _WIN32
        struct rlimit rl;
        if (getrlimit(RLIMIT_STACK, &rl) == 0 && rl.rlim_cur != RLIM_INFINITY)
            stack_size = rl.rlim_cur;
#endif
        pthread_attr_setstacksize(&attr, stack_size);
    }

    // create the thread, which will start the loop

    if( pthread_create(&(thr->self), &attr, do_thread_setup, (void*)thr) )
        RP_THROW(ctx, "Could not create thread\n");

    return 0;
}

/* ******************************************
  END JS FUNCTIONS FOR CREATE/EXEC THREADS
********************************************* */


// get thread number of current thread
duk_ret_t get_current_id(duk_context *ctx)
{
    duk_push_int(ctx, get_thread_num());
    return 1;
}


//called in cmdline.c
void rp_thread_preinit()
{
    RP_PTINIT(&thr_list_lock);
    REMALLOC(cp_lock, sizeof(pthread_mutex_t));
    rp_cp_lock=RP_MINIT(cp_lock);
    RPTHR_SET(rp_cp_lock, RPTHR_LOCK_FLAG_FREELOCK);
}



static pthread_once_t cblock_once = PTHREAD_ONCE_INIT;

static void cblock_init(void)
{
    RP_PTINIT(&cblock);
}

/**** init function executed in main thread upon startup,
      and for each new thread's context (via duk_init_context) *****/

void duk_thread_init(duk_context *ctx)
{
    if (!duk_get_global_string(ctx, "rampart"))
    {
        duk_pop(ctx);
        duk_push_object(ctx);
    }

    /* once per process: this also runs for every new thread's context, and
       re-initializing the global cblock while other threads hold or wait on
       it breaks it (with winpthreads, waiters are never woken: a deadlock) */
    pthread_once(&cblock_once, cblock_init);

    duk_push_c_function(ctx, new_js_thread, 1);

    duk_push_c_function(ctx, get_current_id, 0);
    duk_put_prop_string(ctx, -2, "getCurrentId");

    duk_push_c_function(ctx, rp_thread_put, 2);
    duk_put_prop_string(ctx, -2, "put");

    duk_push_c_function(ctx, rp_thread_get, 2);
    duk_put_prop_string(ctx, -2, "get");

    duk_push_c_function(ctx, rp_thread_waitfor, 2);
    duk_put_prop_string(ctx, -2, "waitfor");

    duk_push_c_function(ctx, rp_onget, 2);
    duk_put_prop_string(ctx, -2, "onGet");

    duk_push_c_function(ctx, rp_thread_getwait, 2);
    duk_put_prop_string(ctx, -2, "getwait");

    duk_push_c_function(ctx, rp_thread_del, 2);
    duk_put_prop_string(ctx, -2, "del");

    duk_put_prop_string(ctx, -2, "thread");

    duk_push_c_function(ctx, new_user_lock, 0);
    duk_put_prop_string(ctx, -2, "lock");

    duk_put_global_string(ctx,"rampart");

}

/* getting, setting thread local thread number */

void set_thread_num(int thrno)
{
  thread_local_thread_num=(int)thrno;
}

int get_thread_num()
{
  return thread_local_thread_num;
}

RPTHR *get_current_thread()
{
    return rpthread[thread_local_thread_num];
}

// data must be malloced and will be freed automatically after cb is run
void set_thread_fin_cb(RPTHR *thr, rpthr_fin_cb cb, void *data)
{
    REMALLOC(thr->fin_cb_arg, sizeof(void *) * (thr->ncb+1));
    REMALLOC(thr->fin_cb,     sizeof(rpthr_fin_cb *) * (thr->ncb+1));

    thr->fin_cb_arg[thr->ncb] = data;
    thr->fin_cb[thr->ncb] = cb;

    thr->ncb++;
}
