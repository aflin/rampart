/* Copyright (C) 2026  Aaron Flin - All Rights Reserved
 * You may use, distribute or alter this code under the
 * terms of the MIT license
 * see https://opensource.org/licenses/MIT
 */

#define PY_SSIZE_T_CLEAN

#ifdef _XOPEN_SOURCE
#define _XOPEN_SOURCE_BAK _XOPEN_SOURCE
#undef _XOPEN_SOURCE
#endif

#include "Python.h"

#ifdef _XOPEN_SOURCE_BAK
#undef _XOPEN_SOURCE
#define _XOPEN_SOURCE _XOPEN_SOURCE_BAK
#undef _XOPEN_SOURCE_BAK
#endif

#include "marshal.h"
#include "datetime.h"
#include <time.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <signal.h>
#include "event.h"
#include "rampart.h"

/* this module's version; bump it when the module changes (see rampart.h) */
RP_MODULE_VERSION("0.8.1");

#ifdef __CYGWIN__
/* Cygwin pipes have text/binary mode issues with pickled binary data.
   Use socketpair() for the Python helper IPC - sockets are always binary. */
#include <sys/socket.h>
#define rp_python_pipe(x) socketpair(AF_UNIX, SOCK_STREAM, 0, (x))
#else
#define rp_python_pipe(x) rp_pipe((x))
#endif

static int python_is_init=0;
static int is_child=0;

/* python->JS callbacks: a frame stack where only the top frame runs JS (or uses the pipe).
   WAITING = running python, touching no JS.  Callbacks push above a WAITING frame;
   a frame returning from python waits until it is on top again. */
typedef struct { pthread_t tid; int waiting; } rp_frame_t;
static pthread_mutex_t fr_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  fr_cond = PTHREAD_COND_INITIALIZER;
static rp_frame_t *frames = NULL;
static int nframes = 0, frames_cap = 0;
static int child_idle = 0;             /* helper waiting for a command */
static __thread int my_frame = -1;     /* this thread's innermost frame */
static __thread int my_py_depth = 0;   /* python nesting within that frame */

typedef struct { int frame, depth; } rp_cb_saved;

/* fr_lock held */
static void fr_push_locked(void)
{
    if(nframes == frames_cap)
    {
        frames_cap = frames_cap ? frames_cap * 2 : 16;
        REMALLOC(frames, sizeof(rp_frame_t) * frames_cap);
    }
    frames[nframes].tid = pthread_self();
    frames[nframes].waiting = 0;
    my_frame = nframes++;
    my_py_depth = 0;
}

/* once, on the main JS thread or helper loop */
static void rp_frames_init_base(void)
{
    pthread_mutex_lock(&fr_lock);
    if(!nframes)
        fr_push_locked();
    pthread_mutex_unlock(&fr_lock);
}

static inline void rp_py_enter(void)
{
    if(my_frame < 0)
        return;
    if(my_py_depth++ == 0)
    {
        pthread_mutex_lock(&fr_lock);
        frames[my_frame].waiting = 1;
        pthread_cond_broadcast(&fr_cond);
        pthread_mutex_unlock(&fr_lock);
    }
}

/* gil_held: release the GIL while waiting */
static inline void rp_py_leave(int gil_held)
{
    if(my_frame < 0 || my_py_depth == 0)
        return;
    if(--my_py_depth == 0)
    {
        PyThreadState *ts = gil_held ? PyEval_SaveThread() : NULL;
        pthread_mutex_lock(&fr_lock);
        while(nframes - 1 != my_frame)
            pthread_cond_wait(&fr_cond, &fr_lock);
        frames[my_frame].waiting = 0;
        pthread_mutex_unlock(&fr_lock);
        if(ts)
            PyEval_RestoreThread(ts);
    }
}

/* push a callback frame (GIL held); returns 0 with a python exception if JS is busy */
static int rp_cb_acquire(const char *what, int allow_idle, rp_cb_saved *sv)
{
    int ok = 1;

    Py_BEGIN_ALLOW_THREADS
    pthread_mutex_lock(&fr_lock);
    while(nframes)
    {
        if(frames[nframes-1].waiting)
            break;
        if(nframes == 1)    /* base only, and running: JS is busy */
        {
            if(!(allow_idle && child_idle))
                ok = 0;
            break;
        }
        pthread_cond_wait(&fr_cond, &fr_lock);   /* another callback is running */
    }
    if(ok)
    {
        sv->frame = my_frame;
        sv->depth = my_py_depth;
        fr_push_locked();
    }
    pthread_mutex_unlock(&fr_lock);
    Py_END_ALLOW_THREADS

    if(!ok)
    {
        PyErr_Format(PyExc_RuntimeError, "%s: JavaScript is not waiting on python "
            "(called from a background python thread after the python call returned)", what);
        return 0;
    }
    return 1;
}

static void rp_cb_release(rp_cb_saved *sv)
{
    pthread_mutex_lock(&fr_lock);
    nframes--;
    pthread_cond_broadcast(&fr_cond);
    pthread_mutex_unlock(&fr_lock);
    my_frame = sv->frame;
    my_py_depth = sv->depth;
}

#ifdef __CYGWIN__
static void _rp_python_gc(void)
{
    PyGILState_STATE state = PyGILState_Ensure();
    PyGC_Collect();
    PyGILState_Release(state);
}
#endif

#define rp_debug_printf2(...) do{\
    fprintf(stderr, "(%d) at %d (thread %d): ", (int)getpid(),__LINE__, get_thread_num());\
    fprintf(stderr, __VA_ARGS__);\
    fflush(stderr);\
}while(0)

#define xxrp_debug_printf(...) do{\
    printf("(%d) at %d (thread %d): ", (int)getpid(),__LINE__, get_thread_num());\
    printf(__VA_ARGS__);\
    fflush(stdout);\
}while(0)

#define pytostr(pv) ({\
    PyObject *ps=PyObject_Str((pv));\
    char *ret="unknown or null";\
    if(ps) ret=(char*)PyUnicode_AsUTF8(ps);\
    ret=strdup(ret);\
    Py_XDECREF(ps);\
    ret;\
})

#define rpydebug 0

#if rpydebug > 0

int debugl=rpydebug;
#define rp_debug_printf(level, ...) do{\
    if(level<=debugl){\
        if(is_child) printf("(%d) at %d (fork   %d): ", (int)getpid(),__LINE__, is_child);\
        else         printf("(%d) at %d (thread %d): ", (int)getpid(),__LINE__, get_thread_num());\
        printf(__VA_ARGS__);\
        fflush(stdout);\
    }\
}while(0)

#define rp_debug_printf_pyvar(level, _s, _v, ...) do{\
    if(level<=debugl){\
        char *_s = pytostr(_v);\
        if(is_child) printf("(%d) at %d (fork   %d): ", (int)getpid(),__LINE__, is_child);\
        else         printf("(%d) at %d (thread %d): ", (int)getpid(),__LINE__, get_thread_num());\
        printf(__VA_ARGS__);\
        free(_s);\
        fflush(stdout);\
    }\
}while(0)

#define dcheckvar(level, var) do{\
    if(level<=debugl){\
        if(is_child) printf("(%d) at %d (fork   %d): ", (int)getpid(),__LINE__, is_child);\
        else         printf("(%d) at %d (thread %d): ", (int)getpid(),__LINE__, get_thread_num());\
        printf("%s->refcnt = %d\n", #var, (int)Py_REFCNT((var)) );\
        fflush(stdout);\
    }\
}while(0)

#define rp_debug_printfhex(level,_h,_hsz,...) do{\
    if(level<=debugl){\
        if(is_child) printf("(%d) at %d (fork   %d): ", (int)getpid(),__LINE__, is_child);\
        else         printf("(%d) at %d (thread %d): ", (int)getpid(),__LINE__, get_thread_num());\
        printf(__VA_ARGS__);\
        printhex(_h,_hsz);putchar('\n');\
        fflush(stdout);\
    }\
}while(0)


#define printhex(sbuf,sz) do{\
    unsigned char *buf=(unsigned char*)(sbuf), *end;\
    char *out=NULL,*p;\
    /*int ucase=7;*/\
    int ucase=39;\
    end=buf+(sz);\
    REMALLOC(out,(sz)*2+1);\
    p=out;\
    while(buf<end)\
    {\
        int nibval;\
        nibval=*buf/16 + 48;\
        if(nibval>57) nibval+=ucase;\
        *p=nibval;\
        p++;\
        nibval=*buf%16 +48;\
        if(nibval>57) nibval+=ucase;\
        *p=nibval;\
        p++;\
        buf++;\
    }\
    *p='\0';\
    printf("%s",out);\
    free(out);\
}while(0)

#define RP_Py_XDECREF(r) do{\
    if(r){\
        int cnt=(int)Py_REFCNT((r));\
        char *s=pytostr((r));\
        rp_debug_printf(5,"xdecref of %p, refcnt was %d for %s\n",(r),cnt, s);\
        free(s);\
        /* deallocated objects often return a random negative number*/\
        if(cnt<0) rp_debug_printf(1,"DANGER WILL ROBINSON!!! possible xdecref on deallocated python object\n");\
        if(cnt>0) Py_XDECREF((r));\
        if(!cnt) rp_debug_printf(1,"DANGER, attempted xdecref on an item with refcnt=0\n");\
        r=NULL;\
    }\
    /*else  rp_debug_printf(5,"xdecref, ref was null\n");*/\
} while(0)

#define PYUNLOCK(s) do {\
    if(PyErr_Occurred()){\
        rp_debug_printf(1,"Unhandled exception");\
        PyErr_Clear();\
    }\
    if(!is_child) {\
        PyGILState_Release((s));\
        rp_debug_printf(5,"RELEASED pylock\n");\
    }\
}while (0)

#else

#define rp_debug_printf(...) /* nada */

#define rp_debug_printf_pyvar(...) /* nada */

#define rp_debug_printfhex(...) /* nada */

#define dcheckvar(...) /* nada */

#define RP_Py_XDECREF(r) do{\
/*printf("xdecref %p (%d refs) on line %d\n",r, r?(int)Py_REFCNT((r)):-1, __LINE__);*/\
    if(r) {Py_XDECREF((r));r=NULL;}\
} while(0)

#define PYUNLOCK(s) do {\
    PyErr_Clear();\
    if(!is_child) {\
        PyGILState_Release((s));\
        rp_debug_printf(5,"RELEASED pylock\n");\
    }\
}while (0)

#endif

#define PYLOCK ({\
    PyGILState_STATE _s={0};\
    if(!is_child) {\
        rp_debug_printf(5,"GETTING pylock\n");\
        /*if (!PyGILState_Check()) rp_debug_printf(4,"is already locked\n");*/\
        _s=PyGILState_Ensure();\
        rp_debug_printf(5,"GOT pylock\n");\
    }\
    _s;\
})

#define forkwrite(b,c) ({\
    int r=0,ir=0;\
    rp_debug_printf(5,"%s writing %d bytes\n", is_child?"child":"parent", (int)c);\
    while( (r += (ir=write(finfo->writer, (b)+r, (c)-r))) < (c) ) if(ir<1)break;\
    if(ir<1) {\
        /* child: EPIPE means the parent exited -- normal shutdown */\
        if(is_child && errno==EPIPE) exit(0);\
        fprintf(stderr, "rampart-python helper: write failed: '%s' at %d, fd:%d\n",strerror(errno),__LINE__,finfo->writer);\
        if(is_child) {fprintf(stderr, "child proc exiting\n");exit(0);}\
    };\
    r;\
})

#define forkread(b,c) ({\
    int r=0,ir=0;\
    while( (r += (ir=read(finfo->reader, (b)+r, (c)-r))) < (c) ) if(ir<1)break;\
    if(ir==-1) {\
        fprintf(stderr, "rampart-python helper: read failed: '%s' at %d\n",strerror(errno),__LINE__);\
        if(is_child) {fprintf(stderr, "child proc exiting\n");exit(0);}\
    };\
    rp_debug_printf(5,"%s read %d bytes of %d wanted\n", is_child?"child":"parent", r, (int)c);\
    if(r!=(int)c) {\
        if(is_child && ir==0 && r==0) exit(0);\
        fprintf(stderr, "rampart-python helper: read failed: '%s' at %d\n",strerror(errno),__LINE__);\
        if(is_child) {fprintf(stderr, "child proc exiting\n");exit(0);}\
    };\
    r;\
})


/* ********* Marshal-like pickle functions **********/

static PyObject * PyPickle=NULL;
static PyObject * pDumps=NULL;
static PyObject * pLoads=NULL;

static void init_pickle()
{
    if(!pDumps)
        pDumps = PyUnicode_FromString("dumps");
    if(!pLoads)
        pLoads = PyUnicode_FromString("loads");

    if(!PyPickle)
        PyPickle = PyImport_ImportModule("pickle");
}

static PyObject *PyPickle_ReadObjectFromString(const char *data, Py_ssize_t len)
{
    PyObject *pstr = PyBytes_FromStringAndSize(data, len);
    PyObject *ret=NULL;

    ret = PyObject_CallMethodOneArg(PyPickle, pLoads, pstr);
    RP_Py_XDECREF(pstr);

    return ret;
}

static PyObject *PyPickle_WriteObjectToString(PyObject *value, int version)
{
    //version currently ignored
    return PyObject_CallMethodOneArg(PyPickle, pDumps, value);
}


/* ********* END Marshal-like pickle functions **********/



pthread_mutex_t rpy_lock;
RPTHR_LOCK *rp_rpy_lock;
#define RPYLOCK RP_MLOCK(rp_rpy_lock)
#define RPYUNLOCK RP_MUNLOCK(rp_rpy_lock)

#define MAX_EXCEPTION_LENGTH 4095

// bug fix: renamed left to remaining, clamped snprintf len, added early break to prevent buffer overrun - 2026-02-27
static char *get_exception(char *buf)
{
    PyObject *ptype, *pvalue, *ptraceback;
    const char* err_msg="\nunknown error";
    int len=0, remaining=MAX_EXCEPTION_LENGTH;
    char *s=buf;

    PyErr_Fetch(&ptype, &pvalue, &ptraceback);  //this does a pyerr_clear()
    PyErr_NormalizeException(&ptype, &pvalue, &ptraceback);
    if(pvalue) {
        PyObject *pstr = PyObject_Str(pvalue);
        if(pstr)
        {
            err_msg = PyUnicode_AsUTF8(pstr);
            len = snprintf(s, remaining, "\n%s", err_msg);
            if(len > remaining) len = remaining;
            remaining -= len;
            s += len;

            if (ptraceback && PyTraceBack_Check(ptraceback))
            {
                PyTracebackObject* traceRoot = (PyTracebackObject*)ptraceback;
                PyTracebackObject* pTrace = traceRoot;
                int i=0, total=0;

                // reverse the order to match duktape error ordering.
                while (pTrace != NULL)
                {
                    total++;
                    pTrace = pTrace->tb_next;
                }

                PyTracebackObject *rtrace[total];

                pTrace = traceRoot;
                while (pTrace != NULL)
                {
                    i++;
                    rtrace[total-i] = pTrace;
                    pTrace = pTrace->tb_next;
                }

                for (i=0; i<total;i++)
                {
                    if(remaining <= 0) break;
                    pTrace = rtrace[i];

                    PyFrameObject* frame = pTrace->tb_frame;
                    PyCodeObject* code = PyFrame_GetCode(frame);
                    int lineNr = PyFrame_GetLineNumber(frame);
                    const char *sCodeName = PyUnicode_AsUTF8(code->co_name);
                    const char *sFileName = PyUnicode_AsUTF8(code->co_filename);

                    len = snprintf(s, remaining, "\n    at python:%s (%s:%d)", sCodeName, sFileName, lineNr);
                    if(len > remaining) len = remaining;
                    remaining -= len;
                    s += len;
                }
            }
        }

        else
            sprintf(buf, "%s", err_msg);
    }
    else
        *buf='\0';

    RP_Py_XDECREF(ptype);
    RP_Py_XDECREF(pvalue);
    RP_Py_XDECREF(ptraceback);
    PyErr_Clear();//unnecessary?

    return buf;
}


/* init python */
static void push_ptype(duk_context *ctx, PyObject * pyvar);
static void start_pytojs(duk_context *ctx);

static PyObject * type_to_pytype(duk_context *ctx, duk_idx_t idx);
static void start_jstopy(duk_context *ctx);

#define PFI struct python_fork_info_s
PFI
{
    int reader;         // pipe to read from, in parent or child
    int writer;         // pipe to write to, in parent or child
    pid_t childpid;     // process id of the child if in parent (return from fork())
    duk_context *ctx;   // the ctx to use in the fork (same as current thread)
};

PFI **pyforkinfo = NULL;
static int child_dispatch(PFI *finfo, char command);
static int n_pfi=0;
PFI finfo_d;

static PFI *check_fork();

//

static int send_val(PFI* finfo, PyObject *pRef, char *err)
{
    PyObject *pBytes=NULL;
    PyGILState_STATE state;
    if(err)
    {
        size_t err_sz = strlen(err)+1;
        if(forkwrite("e", sizeof(char)) == -1)
            return 0;

        if(forkwrite(&err_sz, sizeof(size_t)) == -1)
            return 0;

        if(forkwrite(err, err_sz) == -1)
            return 0;
        return 1;
    }

    if(pRef == NULL)
    {
        if(forkwrite("n", sizeof(char)) == -1)
            return 0;
        return 1;
    }


    state=PYLOCK;
    pBytes=PyPickle_WriteObjectToString(pRef,Py_MARSHAL_VERSION);

    if(!pBytes)
    {

        PyErr_Clear(); //clear error from failed pickle

        // this object cannot be pickled.  We need to store it in this proc
        PyObject *pResStr = PyObject_Str(pRef);
        const char *str;

        if(pResStr)
            str = PyUnicode_AsUTF8(pResStr);
        else
            str = "(unknown pytype)";

        size_t str_sz = strlen(str) + 1;

        RP_Py_XDECREF(pResStr);

        PYUNLOCK(state);

        if(forkwrite("s", sizeof(char)) == -1)
            return 0;

        if(forkwrite(&str_sz, sizeof(size_t)) == -1)
            return 0;

        if(forkwrite(str, str_sz) == -1)
            return 0;
    }
    else
    {
        Py_ssize_t pickle_sz;
        char *pickle;

        rp_debug_printf(4,"extracting bytes from pBytes=%p\n", pBytes);
        PyBytes_AsStringAndSize( pBytes, &pickle, &pickle_sz );
        pickle_sz++;

        PYUNLOCK(state);

        if(forkwrite("m", sizeof(char)) == -1)
            return 0;

        if(forkwrite(&pickle_sz, sizeof(Py_ssize_t)) == -1)
            return 0;

        rp_debug_printf(4,"bytes sz=%d\n", (int)pickle_sz);
        if(forkwrite(pickle, pickle_sz) == -1)
            return 0;
        RP_Py_XDECREF(pBytes);
    }
    return 1;
}

/* the JS error at idx as a string (its .stack if any); valid until popped */
static const char *rp_js_error_string(duk_context *ctx, duk_idx_t idx)
{
    idx = duk_normalize_index(ctx, idx);
    if(duk_is_error(ctx, idx) && duk_get_prop_string(ctx, idx, "stack") && duk_is_string(ctx, -1))
    {
        duk_replace(ctx, idx);
        return duk_get_string(ctx, idx);
    }
    if(duk_is_error(ctx, idx))
        duk_pop(ctx);
    return duk_safe_to_string(ctx, idx);
}

static PyObject *rp_trigger_locked(PyObject *self, PyObject *args)
{
    RPTHR *thr = get_current_thread();
    duk_context *ctx = thr->ctx;
    const char *ev;
    PyObject *evarg=NULL;
    PFI *finfo=&finfo_d;

    if (!PyArg_ParseTuple(args, "s|O", &ev, &evarg))
        return NULL;

    /* if we are child process */
    if(is_child)
    {
        size_t str_sz = strlen(ev)+1;
        if(forkwrite("t", sizeof(char)) == -1)
        {
            fprintf(stderr,"rampart.triggerEvent: pipe error in child\n");
            exit(1);
        }
        if(forkwrite(&str_sz, sizeof(size_t)) == -1)
        {
            fprintf(stderr,"rampart.triggerEvent: pipe error in child\n");
            exit(1);
        }

        if(forkwrite(ev, str_sz) == -1)
        {
            fprintf(stderr,"rampart.triggerEvent: pipe error in child\n");
            exit(1);
        }

        if(!send_val(finfo, evarg, NULL))
        {
            fprintf(stderr,"rampart.triggerEvent: pipe error in child\n");
            exit(1);
        }

        // bug fix: use Py_RETURN_NONE to properly increment Py_None refcount - 2026-02-27
        Py_RETURN_NONE;
    }

    /* no fork */

    duk_push_c_function(ctx, duk_rp_trigger_event, 2); //rampart.event.trigger
    duk_push_string(ctx, ev); // event name
    if(evarg)
    {
        start_pytojs(ctx);
        push_ptype(ctx, evarg);   // translate python var to js var
    }
    else
        duk_push_undefined(ctx);
    if(duk_pcall(ctx, 2) != DUK_EXEC_SUCCESS)   // rampart.event.trigger(ev,evarg)
    {
        PyErr_Format(PyExc_RuntimeError, "rampart.triggerEvent(\"%s\"): %s",
            ev, rp_js_error_string(ctx, -1));
        duk_pop(ctx);
        return NULL;
    }
    duk_pop(ctx);

    // bug fix: use Py_RETURN_NONE to properly increment Py_None refcount - 2026-02-27
    Py_RETURN_NONE;
}

/* rampart.triggerEvent: one-way pipe message in the helper, runs JS in-process */
static PyObject *rp_trigger(PyObject *self, PyObject *args)
{
    PyObject *r;
    rp_cb_saved sv;
    if(!rp_cb_acquire("rampart.triggerEvent", is_child, &sv))
        return NULL;
    r = rp_trigger_locked(self, args);
    rp_cb_release(&sv);
    return r;
}

/* helper: swap ___REF_IN_CHILD___ markers (at any depth) for their objects; new ref */
static PyObject *resolve_child_refs(PyObject *o)
{
    Py_ssize_t i, n;
    PyObject *r;

    if(PyDict_Check(o))
    {
        PyObject *k, *v, *ptr = PyDict_GetItemString(o, "___REF_IN_CHILD___");
        Py_ssize_t pos = 0;
        if(ptr && PyDict_Size(o) == 1)
        {
            r = (PyObject *)PyLong_AsVoidPtr(ptr);
            Py_INCREF(r);
            return r;
        }
        r = PyDict_New();
        while(PyDict_Next(o, &pos, &k, &v))
        {
            PyObject *nv = resolve_child_refs(v);
            PyDict_SetItem(r, k, nv);
            Py_DECREF(nv);
        }
        return r;
    }
    if(PyList_Check(o))
    {
        n = PyList_Size(o);
        r = PyList_New(n);
        for(i = 0; i < n; i++)
            PyList_SET_ITEM(r, i, resolve_child_refs(PyList_GET_ITEM(o, i)));
        return r;
    }
    if(PyTuple_Check(o))
    {
        n = PyTuple_Size(o);
        r = PyTuple_New(n);
        for(i = 0; i < n; i++)
            PyTuple_SET_ITEM(r, i, resolve_child_refs(PyTuple_GET_ITEM(o, i)));
        return r;
    }
    Py_INCREF(o);
    return o;
}

PyObject *receive_pval(PFI *finfo, char **err)
{
    PyObject *pValue=Py_None;
    char type='X';
    char *str=NULL;
    size_t str_sz=0;

    /* get var type */
    if(forkread(&type, sizeof(char)) == -1)
        return NULL;

    rp_debug_printf(4, "got val from child, type %c\n",type);

    *err=NULL;
    if(type=='e')
    {
        if(forkread(&str_sz, sizeof(size_t)) == -1)
            return NULL;
        REMALLOC(str, (size_t)str_sz);

        if(forkread(str, str_sz) == -1)
        {
            free(str);
            return NULL;
        }

        *err = str;

        return NULL;
    }
    else if(type=='m')
    {
        char *pickle=NULL;
        Py_ssize_t pickle_sz=0;

        if(forkread(&pickle_sz, sizeof(Py_ssize_t)) == -1)
            return NULL;

        REMALLOC(pickle, (size_t)pickle_sz);

        if(forkread(pickle, pickle_sz) == -1)
        {
            free(pickle);
            return NULL;
        }

        pValue=PyPickle_ReadObjectFromString((const char*)pickle, pickle_sz);

        free(pickle);
        /* JS may return python objects */
        if(is_child && pValue)
        {
            PyObject *t = resolve_child_refs(pValue);
            Py_DECREF(pValue);
            pValue = t;
        }
    }
    else if (type=='s')
    {
        if(forkread(&str_sz, sizeof(size_t)) == -1)
            return NULL;

        REMALLOC(str, (size_t)str_sz);

        if(forkread(str, str_sz) == -1)
        {
            free(str);
            return NULL;
        }

        rp_debug_printf(4, "got string val from child, %s\n", str);

        pValue = PyUnicode_FromString(str);
        free(str);
    }
    else if (type !='n') // if anything but n or the above
    {
        fprintf(stderr,"rampart.call: pipe error in child\n");
        exit(1);
    }

    return pValue;
}

static PyObject *rp_call_locked(PyObject *self, PyObject *args)
{
    RPTHR *thr = get_current_thread();
    duk_context *ctx = thr->ctx;
    const char *funcname;
    PyObject *pSlice=NULL, *pRet=Py_None;
    PFI *finfo=&finfo_d;
    Py_ssize_t tsize=0;
    int i=0;

    pSlice=PyTuple_GetSlice(args, 0, 1);

    if (!PyArg_ParseTuple(pSlice, "s", &funcname))
        return NULL;

    tsize = PyTuple_Size(args);

    /* if we are child process */
    if(is_child)
    {
        char *err=NULL;
        if(forkwrite("c", sizeof(char)) == -1)
        {
            fprintf(stderr,"rampart.call: pipe error in child\n");
            exit(1);
        }

        if(!send_val(finfo, args, NULL))
        {
            fprintf(stderr,"rampart.call: pipe error in child\n");
            exit(1);
        }

        /* wait for the 'R' reply, running nested commands from the parent meanwhile */
        while(1)
        {
            char c = 0;
            if(forkread(&c, sizeof(char)) == -1)
            {
                fprintf(stderr,"rampart.call: pipe error in child\n");
                exit(1);
            }
            if(c == 'R')
                break;
            if(!child_dispatch(finfo, c))
            {
                fprintf(stderr,"rampart.call: error running nested command '%c' in child\n", c);
                exit(1);
            }
        }
        pRet = receive_pval(finfo, &err);

        if(err)
        {
            PyErr_SetString(PyExc_RuntimeError, err);
            free(err);
            return NULL;
        }

        // if err and pret are NULL, this is a pipe error
        if(!pRet)
        {
            fprintf(stderr,"rampart.call: pipe error in child\n");
            exit(1);
        }

        return pRet;
    }

    /* no fork */

    if(!duk_get_global_string(ctx, funcname))
    {
        duk_pop(ctx);
        PyErr_SetString(PyExc_RuntimeError, "No such function in rampart's global scope");
        return NULL;
    }
    if(!duk_is_function(ctx, -1))
    {
        duk_pop(ctx);
        PyErr_SetString(PyExc_RuntimeError, "No such function in rampart's global scope");
        return NULL;
    }

    if(tsize>1)
    {
        duk_idx_t aidx = duk_get_top(ctx);
        int l=0;

        start_pytojs(ctx);
        push_ptype(ctx, args);   // translate python tuple to js array
        l=(int)duk_get_length(ctx, -1);
        for (i=1;i<l;i++)
        {
            duk_get_prop_index(ctx, aidx, (duk_uarridx_t)i);
        }
        duk_remove(ctx,aidx);
    }
    else
        i=1;   /* no arguments */

    /* JS errors become a python RuntimeError instead of unwinding through python */
    if(duk_pcall(ctx, i-1) != DUK_EXEC_SUCCESS)
    {
        PyErr_Format(PyExc_RuntimeError, "rampart.call(\"%s\", ...): %s",
            funcname, rp_js_error_string(ctx, -1));
        duk_pop(ctx);
        return NULL;
    }

    if(!duk_is_undefined(ctx, -1) && !duk_is_null(ctx, -1))
    {
        start_jstopy(ctx);
        pRet=type_to_pytype(ctx, -1);
    }

    duk_pop(ctx);
    return pRet;
}

/* rampart.call from python: only while JS waits on python (see rp_cb_acquire) */
static PyObject *rp_call(PyObject *self, PyObject *args)
{
    PyObject *r;
    rp_cb_saved sv;
    if(!rp_cb_acquire("rampart.call", 0, &sv))
        return NULL;
    r = rp_call_locked(self, args);
    rp_cb_release(&sv);
    return r;
}

// pretty much verbatim from https://docs.python.org/3/extending/extending.html#the-module-s-method-table-and-initialization-function
static PyMethodDef rampartMethods[] = {
    {"triggerEvent",  rp_trigger, METH_VARARGS, "Trigger a rampart event"},
    {"call",  rp_call, METH_VARARGS, "Call a global rampart function"},
    {NULL, NULL, 0, NULL}        /* Sentinel */
};

static struct PyModuleDef rampartmodule = {
    PyModuleDef_HEAD_INIT,
    "rampart",   /* name of module */
    NULL, /* module documentation, may be NULL */
    -1,       /* size of per-interpreter state of the module,
                 or -1 if the module keeps state in global variables. */
    rampartMethods
};
PyMODINIT_FUNC PyInit_rampart(void)
{
    return PyModule_Create(&rampartmodule);
}
//

static char pyuserbase[PATH_MAX] = {0};  // PYTHONUSERBASE, default ~/.rampart/modules/python3-lib
static char pyusersite[PATH_MAX] = {0};  // <pyuserbase>/lib/pythonX.Y/site-packages

static void init_python(const char *program_name, char *ppath)
{

    PyGILState_STATE state;
    PyObject *paths = NULL;
    Py_ssize_t npath;
    int maxp = 3*PATH_MAX+4;
    char tpath[maxp];

#ifdef RP_WINDOWS
    /* the official Windows build in modules/python (cmake/windows/python.cmake):
       ppath is its Lib, extension modules are in DLLs, and lists use ';' */
    snprintf(tpath, maxp, "%s;%s/site-packages;%s/../DLLs", ppath,ppath,ppath);
    setenv("PYTHONPATH", tpath, 0);
    {
        char home[PATH_MAX];
        snprintf(home, sizeof(home), "%s/python", modules_dir);
        setenv("PYTHONHOME", home, 0);
    }
#else
    //when building for yosemite and running on catalina, this is necessary (perhaps elsewhere too?)
    snprintf(tpath, maxp, "%s:%s/site-packages:%s/lib-dynload", ppath,ppath,ppath);
    setenv("PYTHONPATH", tpath, 0);
#endif
    /* PYTHONHOME is the real prefix when present, so sysconfig finds include/ */
#ifndef RP_WINDOWS
    {
        char home[PATH_MAX], stdlib[PATH_MAX];
        int ok = (size_t)snprintf(home, sizeof(home), "%s/python", modules_dir) < sizeof(home) &&
                 (size_t)snprintf(stdlib, sizeof(stdlib), "%s/lib/python%d.%d", home,
                     PY_MAJOR_VERSION, PY_MINOR_VERSION) < sizeof(stdlib) &&
                 access(stdlib, R_OK) == 0;
        setenv("PYTHONHOME", ok ? home : ppath, 0);
    }
#endif
    if(*pyuserbase)
        setenv("PYTHONUSERBASE", pyuserbase, 0);

    /* Python block-buffers sys.stdout whenever it is not a tty, and rampart
       deliberately never calls Py_FinalizeEx() (it would race with running
       worker threads), so nothing ever flushed that buffer: output from an
       embedded print() was simply lost.  Both print() examples in
       rampart-python.rst produced no output at all.  Ask Python for unbuffered
       stdio so print() lands immediately and in order with rampart's own
       printf.  overwrite=0, so an explicit PYTHONUNBUFFERED in the environment
       still wins. */
    setenv("PYTHONUNBUFFERED", "1", 0);

//
    if (PyImport_AppendInittab("rampart", PyInit_rampart) == -1) {
        fprintf(stderr, "Error: could not extend in-built modules table\n");
        exit(1);
    }
//
    Py_Initialize();

#if defined(__FreeBSD__)
    /* On FreeBSD the runtime linker's exit walk can unload libpython
       BEFORE the .fini callbacks of dlopen'd .cpython-311.so extensions,
       producing a SIGSEGV under rtld_exit at process exit even though
       all tests passed.  RTLD_NODELETE doesn't help (FreeBSD docs are
       explicit: it blocks dlclose() only, not the exit-time finalizer
       walk).  Calling Py_FinalizeEx() as an exit hook would race with
       still-running rampart worker threads on the JS side (already
       caused a Linux regression in an earlier attempt).
       Workaround: register a libc atexit() handler (which runs BEFORE
       rtld_exit walks .fini callbacks) that installs a SIGSEGV handler
       calling _exit(0).  The crash we want to hide is strictly
       post-exit(0), after all user code has returned cleanly, so
       short-circuiting to a clean _exit is the right behavior.  Gated
       on __FreeBSD__ so Linux and macOS keep their default crash-
       handling for any unrelated shutdown SIGSEGV. */
    {
        extern void rp_py_register_exit_segv_workaround(void);  /* defined below */
        rp_py_register_exit_segv_workaround();
    }
#endif

    state=PYLOCK;

    paths = PyList_New((Py_ssize_t) (*pyusersite ? 5 : 4));
    npath=0;
    PyList_SetItem(paths, npath++, PyUnicode_FromString( "./"  ));
    PyList_SetItem(paths, npath++, PyUnicode_FromString( ppath  ));
    // user site precedes the system site-packages, as in stock python
    if(*pyusersite)
        PyList_SetItem(paths, npath++, PyUnicode_FromString( pyusersite ));
    snprintf(tpath, PATH_MAX, "%s/site-packages", ppath);
    PyList_SetItem(paths, npath++, PyUnicode_FromString( tpath  ));
#ifdef RP_WINDOWS
    snprintf(tpath, PATH_MAX, "%s/python/DLLs", modules_dir);
#else
    snprintf(tpath, PATH_MAX, "%s/lib-dynload", ppath);
#endif
    PyList_SetItem(paths, npath++, PyUnicode_FromString( tpath  ));

    PySys_SetObject("path", paths);

    init_pickle();

    PYUNLOCK(state);

    if(!is_child)
        (void)PyEval_SaveThread(); //so badly named, when what we want is to begin in an unlocked state.
}

static char ppath[PATH_MAX-15];  //room for /site-packages\0

static duk_ret_t rp_duk_python_init(duk_context *ctx)
{
    RPYLOCK;
    if(!python_is_init)
    {
        const char *userbase = getenv("PYTHONUSERBASE");

        // default is modules_dir/python3-lib, leave space for subdirs as well
        if ( strlen(modules_dir) + 27 > PATH_MAX)
            RP_THROW(ctx, "python.init(): Total path length of '%s/python3-lib' is too long", modules_dir);
        strcpy(ppath,modules_dir);
#ifdef RP_WINDOWS
        strcat(ppath,"/python/Lib");    /* the official build's layout */
#else
        strcat(ppath,"/python3-lib");
#endif

        /* user packages: $PYTHONUSERBASE, or ~/.rampart/modules/python3-lib.
           The pip3r wrapper defaults PYTHONUSERBASE the same way, and pip
           falls back to a user install there when the system site-packages
           isn't writable.  No /tmp-style fallback when $HOME is unusable: a
           guessable world-writable dir in sys.path would be a code-injection
           vector for daemons running without a home. */
        if(userbase && *userbase)
            snprintf(pyuserbase, sizeof(pyuserbase), "%s", userbase);
        else
        {
            char *home = getenv("HOME");
#ifdef __CYGWIN__
            char _home_convpath[PATH_MAX];
            if (home && rp_cygwin_to_posixpath(home, _home_convpath, sizeof(_home_convpath)))
                home = _home_convpath;
#endif
#ifdef RP_WINDOWS
            if(!home || !*home)
                home = getenv("USERPROFILE");     /* as pip3r.cmd defaults it */
#endif
            if(home && RP_IS_ABS_PATH(home) && access(home, R_OK) == 0)
                snprintf(pyuserbase, sizeof(pyuserbase), "%s/.rampart/modules/python3-lib", home);
        }
#ifdef RP_WINDOWS
        rpc_slashify(pyuserbase);       /* "C:\Users\x" from the environment */
#endif
        /* the user site inside PYTHONUSERBASE, as pip --user lays it out:
           lib/pythonX.Y/site-packages, and on Windows PythonXY/site-packages */
        if(*pyuserbase &&
#ifdef RP_WINDOWS
           (size_t)snprintf(pyusersite, sizeof(pyusersite), "%s/Python%d%d/site-packages",
                pyuserbase, PY_MAJOR_VERSION, PY_MINOR_VERSION) >= sizeof(pyusersite))
#else
           (size_t)snprintf(pyusersite, sizeof(pyusersite), "%s/lib/python%d.%d/site-packages",
                pyuserbase, PY_MAJOR_VERSION, PY_MINOR_VERSION) >= sizeof(pyusersite))
#endif
        {
            pyuserbase[0]='\0';
            pyusersite[0]='\0';
        }

        init_python(rampart_exec, ppath);
        if(!is_child)
            rp_frames_init_base();   /* main JS thread is the base frame */
        python_is_init=1;
#ifdef __CYGWIN__
        rp_python_gc_callback = _rp_python_gc;
#endif
    }
    RPYUNLOCK;
    return 0;
}

/* ****************** JSVAR -> PYTHON VAR ******************* */

static PyObject * bool_to_pybool(duk_context *ctx, duk_idx_t idx)
{
    long in =(long) duk_get_boolean(ctx, idx);

    return PyBool_FromLong(in);
}

static PyObject * num_to_pyfloat(duk_context *ctx, duk_idx_t idx)
{
    double in = (double)duk_get_number(ctx, idx);

    return PyFloat_FromDouble(in);
}

static PyObject * num_to_pyint(duk_context *ctx, duk_idx_t idx)
{
    long in = (long) duk_get_int(ctx, idx);

    return PyLong_FromLong(in);
}

static PyObject * str_to_pyint(duk_context *ctx, duk_idx_t idx, int base)
{
    const char *in = duk_rp_utf8_string(ctx, idx);

    return PyLong_FromString(in, NULL, base);
}

static PyObject * str_to_pystr(duk_context *ctx, duk_idx_t idx)
{
    const char *in = duk_rp_utf8_string(ctx, idx);

    return PyUnicode_FromString(in);
}



static PyObject * array_to_pycomplex(duk_context *ctx, duk_idx_t idx)
{
    double r,j;

    duk_get_prop_index(ctx, idx, 0);
    r = duk_get_number_default(ctx, -1, 0);
    duk_pop(ctx);

    duk_get_prop_index(ctx, idx, 1);
    j = duk_get_number_default(ctx, -1, 0);
    duk_pop(ctx);

    return PyComplex_FromDoubles(r,j);
}

static PyObject * buf_to_pybytes(duk_context *ctx, duk_idx_t idx)
{
    duk_size_t sz;
    const char * in = (const char *) duk_get_buffer_data(ctx, idx, &sz);

    if(!in)
        return NULL;

    return PyBytes_FromStringAndSize(in, (Py_ssize_t)sz);
}

static PyObject * buf_to_pybytearray(duk_context *ctx, duk_idx_t idx)
{
    duk_size_t sz;
    const char * in = (const char *) duk_get_buffer_data(ctx, idx, &sz);

    if(!in)
        return NULL;

    return PyByteArray_FromStringAndSize(in, (Py_ssize_t)sz);
}

static PyObject *toPy_check_ref(duk_context *ctx, duk_idx_t idx)
{
    PyObject *ret=NULL;
    char ptr_str[32];
    void *p = duk_get_heapptr(ctx, idx);

    snprintf(ptr_str,32,"%p", p); //the key to store/retrieve the PyObject pointer
    duk_get_global_string(ctx, DUK_HIDDEN_SYMBOL("jstopymap"));

    if(duk_get_prop_string(ctx, -1, ptr_str))
    {
        ret=(PyObject *)duk_get_pointer(ctx, -1);
    }

    duk_pop_2(ctx);

    return ret;
}

static void toPy_store_ref(duk_context *ctx, duk_idx_t idx, PyObject *val)
{
    char ptr_str[32];
    void *p = duk_get_heapptr(ctx, idx);

    snprintf(ptr_str,32,"%p", p); //the key to store/retrieve the PyObject pointer

    duk_get_global_string(ctx, DUK_HIDDEN_SYMBOL("jstopymap"));

    duk_push_pointer(ctx, (void*) val);
    duk_put_prop_string(ctx, -2, ptr_str);
    duk_pop(ctx);
}

static PyObject * array_to_pylist(duk_context *ctx, duk_idx_t idx)
{
    duk_size_t i=0, n = duk_get_length(ctx, idx);
    PyObject *ret = NULL;

    ret=toPy_check_ref(ctx, idx);

    if(ret)
        return ret;

    ret = PyList_New((Py_ssize_t) n);

    toPy_store_ref(ctx, idx, ret);

    while (i < n)
    {
        duk_get_prop_index(ctx, idx, (duk_uarridx_t)i);
        PyList_SetItem(ret, (Py_ssize_t) i, type_to_pytype(ctx, -1) );
        duk_pop(ctx);
        i++;
    }
    return ret;
}

static PyObject * array_to_pytuple(duk_context *ctx, duk_idx_t idx)
{
    duk_size_t i=0, n = duk_get_length(ctx, idx);
    PyObject *ret = NULL;

    ret=toPy_check_ref(ctx, idx);

    if(ret)
        return ret;

    ret = PyTuple_New((Py_ssize_t) n);

    toPy_store_ref(ctx, idx, ret);


    while (i < n)
    {
        duk_get_prop_index(ctx, idx, (duk_uarridx_t)i);
        PyTuple_SetItem(ret, (Py_ssize_t) i, type_to_pytype(ctx, -1) );
        duk_pop(ctx);
        i++;
    }
    return ret;
}

static PyObject * obj_to_pydict(duk_context *ctx, duk_idx_t idx)
{
    PyObject *val=NULL, *ret = NULL;
    const char *key=NULL;

    ret=toPy_check_ref(ctx, idx);

    if(ret)
        return ret;

    ret = PyDict_New();

    toPy_store_ref(ctx, idx, ret);

    if (!ret)
        RP_THROW(ctx, "failed to create new python Dictionary for translating from input object");

    duk_enum(ctx,-1,0);
    while (duk_next(ctx,-1,1))
    {
        key = duk_rp_utf8_string(ctx, -2);
        val = type_to_pytype(ctx, -1);
        PyDict_SetItemString(ret, key, val);
        duk_pop_2(ctx);
    }
    duk_pop(ctx);//enum

    return ret;
}

static PyObject * epochms_to_pytime(int64_t ts, duk_context *ctx)
{
    time_t t = (time_t)(ts/1000);
    int ms = (int)(ts%1000) * 1000;

    struct tm lt, *local_time = &lt;

    /* dates cross the JS/python boundary as naive UTC datetimes.  The
       reverse conversion reads naive datetimes as UTC, so using localtime
       here shifted a round trip by the host's UTC offset. */
    gmtime_r(&t,&lt);

    if (!PyDateTimeAPI) {
        PyDateTime_IMPORT;
        if(!PyDateTimeAPI){
            char buf[MAX_EXCEPTION_LENGTH];
            RP_THROW(ctx, "%s", get_exception(buf) ); /* F11: exception text is data, not a format */
        }
    }

    return PyDateTime_FromDateAndTime(
        local_time->tm_year + 1900,
        local_time->tm_mon +1,
        local_time->tm_mday,
        local_time->tm_hour,
        local_time->tm_min,
        local_time->tm_sec,
        ms
    );
}

//requires a js date at idx, no checks are performed
static int64_t jstime_to_epochms(duk_context *ctx, duk_idx_t idx)
{
    int64_t t=0;

    //call mydate.getTime()
    duk_dup(ctx, idx);
    duk_push_string(ctx, "getTime");

    if(duk_pcall_prop(ctx, -2, 0)==DUK_EXEC_SUCCESS)
    {
        t=(int64_t)duk_get_number_default(ctx, -1, 0);
    }
    duk_pop_2(ctx);

    return t;
}

static PyObject * obj_to_pytype(duk_context *ctx, duk_idx_t idx)
{
    /* four possibilities:
        1) A proper object
        2) Time/Date
        3) An array
        4) An "translation" object like
            {
                pytype:['dictionary', 'list', 'tuple','float', 'integer', 'complex' 'string', 'boolean', 'byte', 'bytearray', 'none']
                pyvalue: the value to be converted
            }
        Check in order: array, time, translation object and default to proper object
    */

    if(duk_is_function(ctx, idx))
        RP_THROW(ctx, "cannot convert a javascript function to python variable");

    // 1) ARRAY
    if( duk_is_array(ctx, idx) )
        return array_to_pytuple(ctx, idx);
    // 2) TIME
    else if( duk_has_prop_string(ctx, idx, "getMilliseconds") && duk_has_prop_string(ctx, idx, "getUTCDay") )
    {
        return epochms_to_pytime(jstime_to_epochms(ctx, idx), ctx);
    }
    // 3 TRANSLATION OBJECT
    else if( duk_has_prop_string(ctx, idx, "pyType") && duk_has_prop_string(ctx, idx, "value") )
    {
        PyObject *ret=NULL;
        duk_int_t jstype;
        const char *type;

        duk_get_prop_string(ctx, idx, "pyType");
        type=duk_get_string(ctx, -1);
        duk_pop(ctx);

        duk_get_prop_string(ctx, idx, "value");
        jstype=duk_get_type(ctx, -1);
        //pop after conversion below

        if(duk_is_function(ctx, -1))
            RP_THROW(ctx, "cannot convert a javascript function to python variable");

        if (!strcasecmp(type,"boolean") || !strcasecmp(type,"bool"))
        {
            ret = PyBool_FromLong( (long) duk_to_boolean(ctx, -1) );
        }
        else if (!strcasecmp(type,"float"))
        {
            ret = PyFloat_FromDouble( (double)duk_to_number(ctx, -1) );
        }
        else if (!strcasecmp(type,"int") || !strcasecmp(type,"integer"))
        {
            if(jstype==DUK_TYPE_STRING)
            {
                int base=10;
                if(duk_get_prop_string(ctx, idx, "pyBase"))
                {
                    if(duk_is_number(ctx, -1))
                        base = duk_get_number(ctx, -1);
                }
                duk_pop(ctx);
                ret=str_to_pyint(ctx, -1, base);
            }
            else if (jstype == DUK_TYPE_NUMBER)
                ret=num_to_pyint(ctx, -1);
            else
                ret=PyLong_FromLong(duk_to_int(ctx, -1));

        }
        else if (!strcasecmp(type,"string"))
        {
            if (jstype==DUK_TYPE_BUFFER)
                duk_buffer_to_string(ctx, -1);
            else if(jstype!=DUK_TYPE_STRING)
                duk_json_encode(ctx, -1);
            ret=str_to_pystr(ctx, -1);
        }
        else if (!strcasecmp(type,"complex"))
        {
            if(jstype==DUK_TYPE_NUMBER)
                ret=PyComplex_FromDoubles((double)duk_get_number(ctx, -1), 0.0);
            else if (duk_is_array(ctx, -1))
                ret=array_to_pycomplex(ctx, -1);
            else
                RP_THROW(ctx, "can't translate value to PyComplex number.  Must be an array or a single number");
        }
        else if (!strcasecmp(type,"bytes"))
        {
            if(jstype!=DUK_TYPE_STRING && jstype!=DUK_TYPE_BUFFER)
                duk_json_encode(ctx, -1);
            if(jstype==DUK_TYPE_STRING)
                { (void)duk_rp_utf8_lstring(ctx, -1, NULL); duk_to_buffer(ctx, -1, NULL); }
            ret=buf_to_pybytes(ctx, -1);
        }
        else if (!strcasecmp(type,"bytearray"))
        {
            if(jstype!=DUK_TYPE_STRING && jstype!=DUK_TYPE_BUFFER)
                duk_json_encode(ctx, -1);
            if(jstype==DUK_TYPE_STRING)
                { (void)duk_rp_utf8_lstring(ctx, -1, NULL); duk_to_buffer(ctx, -1, NULL); }
            ret=buf_to_pybytearray(ctx, -1);
        }
        else if (!strcasecmp(type,"tuple"))
        {
            if(!duk_is_array(ctx, -1))
            {
                duk_push_array(ctx);
                duk_pull(ctx, -2);
                duk_put_prop_index(ctx, -2, 0);
            }
            ret=array_to_pytuple(ctx, -1);
        }
        else if (!strcasecmp(type,"list"))
        {
            if(!duk_is_array(ctx, -1))
            {
                duk_push_array(ctx);
                duk_pull(ctx, -2);
                duk_put_prop_index(ctx, -2, 0);
            }
            ret=array_to_pylist(ctx, -1);
        }
        else if (!strcasecmp(type,"dictionary") || !strcasecmp(type,"dict"))
        {
            if(!duk_is_object(ctx, -1))
            {
                duk_push_array(ctx);
                duk_pull(ctx, -2);
                duk_put_prop_index(ctx, -2, 0);
            }
            ret=obj_to_pydict(ctx, -1);
        }
        else if (!strcasecmp(type,"datetime") || !strcasecmp(type,"date"))
        {
            if(jstype==DUK_TYPE_NUMBER)
                ret=epochms_to_pytime((int64_t)duk_to_number(ctx, -1), ctx);
            else if(
                jstype==DUK_TYPE_OBJECT &&
                duk_has_prop_string(ctx, -1, "getMilliseconds") &&
                duk_has_prop_string(ctx, -1, "getUTCDay")
            )
                ret=epochms_to_pytime(jstime_to_epochms(ctx, -1), ctx);
            else
                RP_THROW(ctx, "cannot convert value to a python datetime");
        }
        else
        {
            RP_THROW(ctx, "Unknown conversion type (pytype='%s')", type);
        }

        duk_pop(ctx);

        if(ret==NULL)
            Py_RETURN_NONE;
        else
            return ret;

    }
    // 4) PROPER OBJECT
    else
    {
        return obj_to_pydict(ctx, idx);
    }
}

static void parent_fix_pval(duk_context *ctx, duk_idx_t idx);

/* in-process wrapper -> its PyObject (new ref), resolving a pending method lookup */
static PyObject *wrapped_to_pytype(duk_context *ctx, duk_idx_t idx)
{
    PyObject *p;

    duk_get_prop_string(ctx, idx, DUK_HIDDEN_SYMBOL("pvalue"));
    p = (PyObject *)duk_get_pointer(ctx, -1);
    duk_pop(ctx);
    if(!p)
        Py_RETURN_NONE;
    if(duk_get_prop_string(ctx, idx, DUK_HIDDEN_SYMBOL("attr_fname")))
    {
        p = PyObject_GetAttrString(p, duk_get_string(ctx, -1));
        duk_pop(ctx);
        if(!p)
        {
            PyErr_Clear();
            Py_RETURN_NONE;
        }
        return p;
    }
    duk_pop(ctx);
    Py_INCREF(p);
    return p;
}

/* forked-thread wrapper -> {"___REF_IN_CHILD___": ptr} marker for the helper */
static PyObject *wrapped_to_pyref(duk_context *ctx, duk_idx_t idx)
{
    PyObject *d, *ptr;
    void *ref;

    /* parent_fix_pval works on the top of the stack */
    duk_dup(ctx, idx);
    parent_fix_pval(ctx, -1);
    duk_pop(ctx);
    duk_get_prop_string(ctx, idx, DUK_HIDDEN_SYMBOL("pref"));
    ref = duk_get_pointer(ctx, -1);
    duk_pop(ctx);
    d = PyDict_New();
    ptr = PyLong_FromVoidPtr(ref);
    PyDict_SetItemString(d, "___REF_IN_CHILD___", ptr);
    Py_DECREF(ptr);
    return d;
}

static PyObject * type_to_pytype(duk_context *ctx, duk_idx_t idx)
{
    duk_int_t type=duk_get_type(ctx, idx);

    idx=duk_normalize_index(ctx, idx);

    switch(type)
    {
        case DUK_TYPE_BOOLEAN:
            return bool_to_pybool(ctx, idx);
        case DUK_TYPE_NUMBER:
            return num_to_pyfloat(ctx, idx);
        case DUK_TYPE_STRING:
            return str_to_pystr(ctx, idx);
        case DUK_TYPE_BUFFER:
            return buf_to_pybytes(ctx, idx);
        case DUK_TYPE_OBJECT:
            /* a nested python wrapper passes as the object itself */
            if(duk_has_prop_string(ctx, idx, DUK_HIDDEN_SYMBOL("pvalue")))
                return wrapped_to_pytype(ctx, idx);
            if(duk_has_prop_string(ctx, idx, DUK_HIDDEN_SYMBOL("pref")))
                return wrapped_to_pyref(ctx, idx);
        //why?    if (duk_is_function(ctx, -1) || duk_is_c_function(ctx, -1) )
        if (duk_is_function(ctx, idx))
                Py_RETURN_NONE;
            /* typed arrays, ArrayBuffers and DataViews -> bytes
               (plain buffers are DUK_TYPE_BUFFER above) */
            if (duk_is_buffer_data(ctx, idx))
                return buf_to_pybytes(ctx, idx);
            return obj_to_pytype(ctx, idx);
        case DUK_TYPE_UNDEFINED:
        case DUK_TYPE_NULL:
        default:
            Py_RETURN_NONE;
    }
}

static void start_jstopy(duk_context *ctx)
{
    duk_push_global_object(ctx);
    duk_push_object(ctx);
    duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("jstopymap"));
    duk_pop(ctx);
}

/* ************** END JSVAR -> PYTHON VAR ******************* */

/* ****************** PYTHON VAR -> JSVAR ******************* */


static int tojs_check_ref(duk_context *ctx, PyObject *pobj)
{
    void *hptr=NULL;
    char ptr_str[32];

    snprintf(ptr_str,32,"%p", pobj); //the key to store/retrieve the js heap pointer
    duk_get_global_string(ctx, DUK_HIDDEN_SYMBOL("pytojsmap"));

    if(duk_get_prop_string(ctx, -1, ptr_str))
    {
        hptr=duk_get_pointer(ctx, -1);
        duk_pop_2(ctx);
        duk_push_heapptr(ctx, hptr);
        return 1;
    }
    duk_pop_2(ctx);
    return 0;
}

static void tojs_store_ref(duk_context *ctx, duk_idx_t idx, PyObject *pobj)
{
    char ptr_str[32];
    void *hptr = duk_get_heapptr(ctx, idx);

    snprintf(ptr_str,32,"%p", pobj); //the key to store/retrieve the PyObject pointer

    duk_get_global_string(ctx, DUK_HIDDEN_SYMBOL("pytojsmap"));

    duk_push_pointer(ctx, hptr);
    duk_put_prop_string(ctx, -2, ptr_str);
    duk_pop(ctx);
}

static void push_ptype_to_string(duk_context *ctx, PyObject * pyvar)
{

    if( PyUnicode_Check(pyvar) )
        duk_push_string(ctx, PyUnicode_AsUTF8(pyvar));

    else
    {
        PyObject *pystr = PyObject_Str(pyvar);
        if(!pystr)
        {
            char buf[MAX_EXCEPTION_LENGTH];
            RP_THROW(ctx, "error converting python return value as a string: %s",get_exception(buf));
        }
        duk_push_string(ctx, PyUnicode_AsUTF8(pystr));
        RP_Py_XDECREF(pystr);
    }
}

static void push_dict_to_object(duk_context *ctx, PyObject *pobj)
{
    Py_ssize_t pos=0;
    PyObject *key=NULL, *value=NULL;

    if (tojs_check_ref(ctx, pobj))
        return;

    duk_push_object(ctx);

    tojs_store_ref(ctx, -1, pobj);

    while( PyDict_Next(pobj, &pos, &key, &value) )
    {
        //keys in dicts can be anything, so extract it as a string
        push_ptype_to_string(ctx, key);
        push_ptype(ctx, value);
        duk_put_prop(ctx, -3);
    }
}

static void push_tuple_to_array(duk_context *ctx, PyObject *pobj)
{
    Py_ssize_t len=PyTuple_Size(pobj), i=0;
    PyObject *value=NULL;

    if (tojs_check_ref(ctx, pobj))
        return;

    duk_push_array(ctx);

    tojs_store_ref(ctx, -1, pobj);

    while( i<len )
    {
        value=PyTuple_GetItem(pobj, i);
        push_ptype(ctx, value);
        duk_put_prop_index(ctx, -2, (duk_uarridx_t)i);
        i++;
    }
}

static void push_list_to_array(duk_context *ctx, PyObject *pobj)
{
    Py_ssize_t len=PyList_Size(pobj), i=0;
    PyObject *value=NULL;

    if (tojs_check_ref(ctx, pobj))
        return;

    duk_push_array(ctx);

    tojs_store_ref(ctx, -1, pobj);

    while( i<len )
    {
        value=PyList_GetItem(pobj, i);
        push_ptype(ctx, value);
        duk_put_prop_index(ctx, -2, (duk_uarridx_t)i);
        i++;
    }
}

static void push_ptype(duk_context *ctx, PyObject * pyvar)
{
    if( !pyvar )
        duk_push_null(ctx);
    else if( pyvar == Py_None )
        duk_push_null(ctx);
    else if( PyBool_Check(pyvar) )
        duk_push_boolean(ctx, (pyvar==Py_True));
    else if( PyUnicode_Check(pyvar) )
        duk_push_string(ctx, PyUnicode_AsUTF8(pyvar));
    else if( PyFloat_Check(pyvar) )
        duk_push_number(ctx, (duk_double_t) PyFloat_AsDouble(pyvar) );
    else if ( PyLong_Check(pyvar) )
    {
        double n = PyLong_AsDouble(pyvar);

        if( PyErr_Occurred() )
        {
            if ( PyErr_ExceptionMatches(PyExc_OverflowError) )
            {
                push_ptype_to_string(ctx, pyvar);
                PyErr_Clear();
            }
            else
            {
                char buf[MAX_EXCEPTION_LENGTH];
                char *s = get_exception(buf);
                RP_THROW(ctx, "error converting return python integer:\n %s",(s+1));
            }
        }
        else
        {
            duk_push_number(ctx, (duk_double_t)n);
        }
    }
    else if( PyList_Check(pyvar) )
        push_list_to_array(ctx, pyvar);
    else if( PyTuple_Check(pyvar) )
        push_tuple_to_array(ctx, pyvar);
    else if( PyDict_Check(pyvar) )
        push_dict_to_object(ctx, pyvar);
    else if( PyBytes_Check(pyvar) )
    {
        Py_ssize_t l=0;
        char *b;
        void *jb;

        PyBytes_AsStringAndSize(pyvar, &b, &l);
        jb=duk_push_fixed_buffer(ctx, (duk_size_t)l);
        memcpy(jb,b,(size_t)l);
    }
    else if( PyComplex_Check(pyvar) )
    {
        duk_push_array(ctx);
        duk_push_number(ctx, PyComplex_RealAsDouble(pyvar));
        duk_put_prop_index(ctx, -2, 0);
        duk_push_number(ctx, PyComplex_ImagAsDouble(pyvar));
        duk_put_prop_index(ctx, -2, 1);
    }
    else if( PyByteArray_Check(pyvar) )
    {
        PyObject *pbytes = PyBytes_FromObject(pyvar);
        Py_ssize_t l=0;
        char *b;
        void *jb;

        PyBytes_AsStringAndSize(pbytes, &b, &l);
        jb=duk_push_fixed_buffer(ctx, (duk_size_t)l);
        memcpy(jb,b,(size_t)l);
        RP_Py_XDECREF(pbytes);
    }
    // kinda odd, but Pydate_Check segfaults if just checking and pydatetimeapi isn't imported
    else {
        if (!PyDateTimeAPI) {
            PyDateTime_IMPORT;
            if(!PyDateTimeAPI){
                char buf[MAX_EXCEPTION_LENGTH];
                RP_THROW(ctx, "%s", get_exception(buf) ); /* F11: exception text is data, not a format */
            }
        }
        if( PyDate_Check(pyvar) )
        {
            struct tm ts = { 0 }, gtm = {0};
            int ms;
            time_t time, gtime;
            int64_t time64;
            ts.tm_year  = PyDateTime_GET_YEAR(pyvar) -1900;
            ts.tm_mon   = PyDateTime_GET_MONTH(pyvar) -1;
            ts.tm_mday  = PyDateTime_GET_DAY(pyvar);
            ts.tm_hour  = PyDateTime_DATE_GET_HOUR(pyvar);
            ts.tm_min   = PyDateTime_DATE_GET_MINUTE(pyvar);
            ts.tm_sec   = PyDateTime_DATE_GET_SECOND(pyvar);
            ms          = PyDateTime_DATE_GET_MICROSECOND(pyvar);

            time=mktime(&ts);
            gmtime_r(&time, &gtm);
            gtime=mktime(&gtm);
            time64 = time * 1000 + ms/1000 - (gtime-time)*1000;

            /* naive datetimes are read as UTC (above).  An aware datetime's
               fields are wall-clock in its own zone: subtract its utcoffset.
               Plain dates have no utcoffset() -- clear the AttributeError. */
            {
                PyObject *off = PyObject_CallMethod(pyvar, "utcoffset", NULL);
                if(off && off != Py_None)
                {
                    PyObject *secs = PyObject_CallMethod(off, "total_seconds", NULL);
                    if(secs)
                    {
                        time64 -= (int64_t)(PyFloat_AsDouble(secs) * 1000.0);
                        RP_Py_XDECREF(secs);
                    }
                }
                RP_Py_XDECREF(off);
                PyErr_Clear();
            }

            duk_get_global_string(ctx, "Date");
            duk_push_number(ctx, (duk_double_t)time64);
            duk_new(ctx, 1);
        }
        else // whatever else
            push_ptype_to_string(ctx, pyvar);
    }
}
static void start_pytojs(duk_context *ctx)
{
    duk_push_global_object(ctx);
    duk_push_object(ctx);
    duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("pytojsmap"));
    duk_pop(ctx);
}

/* ************** END PYTHON VAR -> JSVAR ******************* */

/* ************** PYTHON FORKING **************************** */




// whether this thread is/should be using a forked child to interact with python
#define must_fork (!RPTHR_TEST(get_current_thread(), RPTHR_FLAG_THR_SAFE))

// set flag after we have a child process for this thread
#define set_forked RPTHR_SET(get_current_thread(), RPTHR_FLAG_FORKED)

// clear flag after we have killed a child process for this thread
#define clear_forked RPTHR_CLEAR(get_current_thread(), RPTHR_FLAG_FORKED)

// check if we have (or should have) a child process for this thread
#define is_forked (RPTHR_TEST(get_current_thread(), RPTHR_FLAG_FORKED))

static void py_kill_child(void *arg)
{
    pid_t *kpid = (pid_t*)arg;
    kill(*kpid,SIGTERM);
    rp_debug_printf(4,"killed child %d\n",(int)*kpid);
    clear_forked; // kinda pointless now, since this is not called unless thread dies
                  // when all flags are cleared.  May be needed later.
}

static duk_ret_t _p_to_string(duk_context *ctx);
static duk_ret_t _p_to_value(duk_context *ctx);
static duk_ret_t pvalue_finalizer(duk_context *ctx);
static duk_ret_t py_call(duk_context *ctx);
static void make_proxy(duk_context *ctx);
static void proxify_func(duk_context *ctx);
static void make_pyfunc(duk_context *ctx, PyObject *pFunc);
static char *parent_get(PyObject *parentVal, const char *key, int index, duk_idx_t existing_func_idx);

/* the first time a python function is accessed from a particular
   JS function or passed to a python function within JS,
   pref will be the parent object, and attr_fname will be the attribute name
   These are processed through parent_get() in order to get the
   actual function and attributes.

   Why? We cannot get attributes, then get the attributes of attributes,
   and then get those atributes, etc., potentially infinitum
   (if some are self referencing), so this is a lazy load of sorts.

   idx refers to location of current_function or 'this'
*/
static void parent_fix_pval(duk_context *ctx, duk_idx_t idx)
{
    if(duk_get_prop_string(ctx, idx, DUK_HIDDEN_SYMBOL("attr_fname")))
    {   // the first time a function is called, pvalue==parentvalue
        // we need to look up the actual pvalue in child process
        // and fill in the real pvalue, plus all attributes
        const char *key=duk_get_string(ctx, -1);
        char *err=NULL;
        PyObject *parentValue=NULL;

        duk_pop(ctx); //attr_name

        if(!duk_get_prop_string(ctx, idx, DUK_HIDDEN_SYMBOL("pref")))
            RP_THROW(ctx, "internal error getting python object pointer");
        parentValue=duk_get_pointer(ctx, -1);

        duk_pop(ctx);// parentValue pointer

        if(!parentValue)
            RP_THROW(ctx, "internal error getting python object pointer");

        err=parent_get(parentValue, key, -1, duk_normalize_index(ctx, idx) /* must be positive */ );

        if(err)
        {
            // RP_THROW with a free in the middle
            duk_push_error_object(ctx, DUK_ERR_SYNTAX_ERROR, "%s", err);
            free(err);
            (void) duk_throw(ctx);
        }
        duk_pop(ctx); //duplicate of current_function

        // do this only once:
        duk_del_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("attr_fname"));
        duk_push_object(ctx);

        //an object to be finalized and perform decref in child
        duk_get_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("pref"));
        duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("pref"));
        duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("pref_obj"));
        duk_push_c_function(ctx, pvalue_finalizer, 1);
        duk_set_finalizer(ctx, -2);
    }
    else
        duk_pop(ctx); // undefined attr_name
}

static void parent_finalizer(PyObject *pModule)
{
    PFI *finfo = check_fork();
    duk_context *ctx;
    char retval='X';
    char *pipe_error="parent_finalizer: pipe error";

    if(!finfo)
        RP_THROW( (get_current_thread())->ctx, "parent_finalizer: error retrieving fork information.");

    ctx=finfo->ctx;


    if(forkwrite("f", sizeof(char)) == -1)
        RP_THROW(ctx, pipe_error);

    if(forkwrite(&pModule, sizeof(PyObject *)) == -1)
        RP_THROW(ctx, pipe_error);

    rp_debug_printf(4,"Finalized in parent for %p\n", pModule);

    if(forkread(&retval, sizeof(char)) == -1)
        RP_THROW(ctx, pipe_error);

    if(retval != 'o')
        RP_THROW(ctx, pipe_error);

    rp_debug_printf(4,"CONFIRMED Finalized in parent for %p\n", pModule);

}

static int child_finalizer(PFI *finfo)
{
    PyObject *pModule=NULL;

    if(forkread(&pModule, sizeof(PyObject *)) == -1)
        return 0;

    rp_debug_printf(4,"Finalized in child for %p\n", pModule);

    RP_Py_XDECREF(pModule);
    if(forkwrite("o", sizeof(char)) == -1)
        return 0;

    return 1;
}

static duk_ret_t _get_pref_val(duk_context *ctx)
{
    PyObject *pRef=NULL, *pValue=NULL;
    PFI *finfo=check_fork();
    char type='X';

    duk_push_this(ctx);
    duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("pref"));
    pRef=duk_get_pointer(ctx, -1);
    duk_pop(ctx);

    if(!pRef)
        RP_THROW(ctx, "internal error getting value");

    if(forkwrite("v", sizeof(char)) == -1)
        RP_THROW(ctx, "internal error getting value");

    if(forkwrite(&pRef, sizeof(PyObject *)) == -1)
        RP_THROW(ctx, "internal error getting value");


    if(forkread(&type, sizeof(char)) == -1)
        RP_THROW(ctx, "internal error getting value");

    rp_debug_printf(4, "got val from child, type %c\n",type);
    if(type=='m')
    {
        char *pickle=NULL;
        Py_ssize_t pickle_sz=0;
        PyGILState_STATE state;

        if(forkread(&pickle_sz, sizeof(Py_ssize_t)) == -1)
            RP_THROW(ctx, "internal error getting value");

        REMALLOC(pickle, (size_t)pickle_sz);

        if(forkread(pickle, pickle_sz) == -1)
        {
            free(pickle);
            RP_THROW(ctx, "internal error getting value");
        }

        start_pytojs(ctx);
        state = PYLOCK;

        pValue=PyPickle_ReadObjectFromString((const char*)pickle, pickle_sz);
        push_ptype(ctx, pValue);
        rp_debug_printf_pyvar(4, x, pValue, "got pickle val from child, %s\n", x);
        RP_Py_XDECREF(pValue);
        PYUNLOCK(state);

        free(pickle);
    }
    else if (type=='s')
    {
        char *str=NULL;
        size_t str_sz=0;

        if(forkread(&str_sz, sizeof(size_t)) == -1)
            RP_THROW(ctx, "internal error getting value");

        REMALLOC(str, (size_t)str_sz);

        if(forkread(str, str_sz) == -1)
        {
            free(str);
            RP_THROW(ctx, "internal error getting value");
        }

        rp_debug_printf(4, "got string val from child, %s\n", str);

        duk_push_string(ctx, (const char *)str);
        free(str);
    }
    else
        RP_THROW(ctx, "internal error getting value");

    return 1;
}

static duk_ret_t _get_pref_str(duk_context *ctx)
{
    PyObject *pval=NULL, *owned=NULL, *pStr=NULL;
    const char *str="(python value)";
    PyGILState_STATE state;
    int have_aname;

    duk_push_current_function(ctx);
    if(duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("prefstr")))
        return 1;   /* supplied at wrap time (fork path) or cached below */
    duk_pop_2(ctx);

    /* lazy: str() of a big object (model, tokenizer, huge dict) is
       expensive, so it is deferred until toString/toValue is called.
       The wrapper being stringified is 'this'. */
    duk_push_this(ctx);
    if(duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("pvalue")))
        pval=duk_get_pointer(ctx, -1);
    duk_pop(ctx);

    state=PYLOCK;

    /* unresolved method proxy: pvalue is the parent; look up the attr
       without resolving/mutating the wrapper */
    have_aname=duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("attr_fname"));
    if(pval && have_aname)
    {
        owned=PyObject_GetAttrString(pval, duk_get_string(ctx, -1));
        if(!owned)
            PyErr_Clear();
        pval=owned;
    }
    duk_pop(ctx);

    if(pval)
    {
        pStr=PyObject_Str(pval);
        if(pStr)
            str=PyUnicode_AsUTF8(pStr);
        if(!str)
        {
            PyErr_Clear();
            str="(unknown pytype)";
        }
    }
    duk_push_string(ctx, str);
    RP_Py_XDECREF(pStr);
    RP_Py_XDECREF(owned);
    PYUNLOCK(state);

    /* cache on this toString/toValue/valueOf function */
    duk_push_current_function(ctx);
    duk_dup(ctx, -2);
    duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("prefstr"));
    duk_pop(ctx);

    return 1;
}

static void put_func_attributes(duk_context *ctx, PyObject *pValue, PyObject *pRef, const char *attr_fname, const char *pstring)
{
    // save our calling thread
    duk_push_int(ctx, get_thread_num() );
    duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("thrno"));

    // hidden pyvar pointer as property of function
    if(pValue)
    {
        duk_push_pointer(ctx, (void*)pValue);
        duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("pvalue"));
    }

    // if set, pValue or pRef refer to the parent object.  Do lazy lookup later
    if(attr_fname)
    {
        duk_push_string(ctx, attr_fname);
        duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("attr_fname"));
    }

    if(pRef)
    {
        duk_push_pointer(ctx, (void*)pRef);
        duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("pref"));
    }

    //printf("PUTTING attributes on %s (%p)\n", pstring, pValue);
    if(pstring)
    {
        /* fork path: the string was computed in the child and sent over */
        duk_push_c_function(ctx, _get_pref_str, 0);
        duk_push_string(ctx, pstring);
        duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("prefstr"));
        duk_put_prop_string(ctx, -2, "toString");

        duk_push_c_function(ctx, _get_pref_str, 0);
        duk_push_string(ctx, pstring);
        duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("prefstr"));
        duk_put_prop_string(ctx, -2, "toValue");

        duk_push_c_function(ctx, _get_pref_str, 0);
        duk_push_string(ctx, pstring);
        duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("prefstr"));
        duk_put_prop_string(ctx, -2, "valueOf");
    }
    else
    {
        /* in-process: no prefstr stored -- _get_pref_str computes str()
           of the wrapper's python value on first call and caches it */
        duk_push_c_function(ctx, _get_pref_str, 0);
        duk_put_prop_string(ctx, -2, "toString");

        duk_push_c_function(ctx, _get_pref_str, 0);
        duk_put_prop_string(ctx, -2, "toValue");

        duk_push_c_function(ctx, _get_pref_str, 0);
        duk_put_prop_string(ctx, -2, "valueOf");
    }
}

/* turn a python var into an object which we can use in js */
static inline void make_pyval(duk_context *ctx, PyObject *pValue, duk_c_function strfunc, duk_c_function valfunc, const char*fn, PyObject *pRef, char *refstr)
{
    (void)fn;   /* unused: lookups are lazy */

    duk_push_object(ctx); /*return value as object */

    if(pValue){
        duk_push_pointer(ctx, pValue);
        duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("pvalue"));
    }

    duk_push_c_function(ctx, pvalue_finalizer, 1);
    duk_set_finalizer(ctx, -2);

    if(refstr) {/*push if null pointer also*/
        duk_push_pointer(ctx, pRef);
        duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("pref"));
    }
    duk_push_c_function(ctx, strfunc, 0);
    if(refstr){
        rp_debug_printf(4,"putting refstr %s on strfunc\n", (char*)refstr);
        duk_push_string(ctx, refstr);
        duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("prefstr"));
    }
    duk_put_prop_string(ctx, -2, "toString");

    duk_push_c_function(ctx, valfunc, 0);
    duk_put_prop_string(ctx, -2, "toValue");

    duk_push_c_function(ctx, valfunc, 0);
    duk_put_prop_string(ctx, -2, "valueOf");

    duk_push_int(ctx, (int)get_thread_num() );
    duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("thrno"));

    /* attributes are looked up lazily (_proxyget) */
    make_proxy(ctx);
}


#define put_prop_string_on_function(ctx, idx, propname) do{\
    duk_idx_t _idx=duk_normalize_index(ctx, idx);\
    duk_push_string(ctx, propname);\
    duk_pull(ctx, -2);\
    /* FORCE: a python attr may collide with a non-configurable function
       property ('name', 'length'), which would otherwise throw */\
    duk_def_prop(ctx, _idx, DUK_DEFPROP_HAVE_VALUE|DUK_DEFPROP_FORCE);\
}while(0)

static int receive_val_and_push(duk_context *ctx, PFI *finfo)
{
    PyObject *pValue=NULL;
    char type='X';
    char *str=NULL;
    size_t str_sz=0;

    /* get var type */
    if(forkread(&type, sizeof(char)) == -1)
        return 0;

    rp_debug_printf(4, "got val from child, type %c\n",type);

    if(type=='n')
        duk_push_undefined(ctx);
    else if(type=='m')
    {
        char *pickle=NULL;
        Py_ssize_t pickle_sz=0;
        PyGILState_STATE state;

        if(forkread(&pickle_sz, sizeof(Py_ssize_t)) == -1)
            return 0;

        REMALLOC(pickle, (size_t)pickle_sz);

        if(forkread(pickle, pickle_sz) == -1)
        {
            free(pickle);
            return 0;
        }

        start_pytojs(ctx);
        state = PYLOCK;

        pValue=PyPickle_ReadObjectFromString((const char*)pickle, pickle_sz);
        push_ptype(ctx, pValue);
        rp_debug_printf_pyvar(4, x, pValue, "got pickle val from child, %s\n", x);

        PYUNLOCK(state);

        free(pickle);
    }
    else if (type=='s')
    {
        if(forkread(&str_sz, sizeof(size_t)) == -1)
            return 0;

        REMALLOC(str, (size_t)str_sz);

        if(forkread(str, str_sz) == -1)
        {
            free(str);
            return 0;
        }

        rp_debug_printf(4, "got string val from child, %s\n", str);

        duk_push_string(ctx, (const char *)str);
        free(str);
    }
    else
        return 0;

    return 1;
}

// parent version of rampart.triggerEvent in python
static void do_trigger(duk_context *ctx, PFI *finfo)
{
    char *ev=NULL;
    size_t str_sz=0;


    duk_push_c_function(ctx, duk_rp_trigger_event, 2); //rampart.event.trigger

    /* get event name */
    if(forkread(&str_sz, sizeof(size_t)) == -1)
        RP_THROW(ctx, "internal error getting value");

    REMALLOC(ev, (size_t)str_sz);

    if(forkread(ev, str_sz) == -1)
    {
        free(ev);
        RP_THROW(ctx, "internal error getting value");
    }

    duk_push_string(ctx, ev); // event name
    free(ev);

    if(!receive_val_and_push(ctx,finfo))
        RP_THROW(ctx, "python: rampart.call - internal error getting value");

    duk_call(ctx, 2);         // call rampart.event.trigger(ev,evarg)
}

// parent version of rampart.call in python
static int do_call(duk_context *ctx, PFI *finfo)
{
    const char *fname;
    char fname_copy[256];   /* args array is removed below */
    int i=1, asize=0;
    duk_idx_t top=duk_get_top(ctx), aidx;
    PyObject *pArgs=NULL;
    char *err = NULL;

    if(!receive_val_and_push(ctx,finfo))
        RP_THROW(ctx, "python: rampart.call - internal error getting value");

    aidx=duk_get_top_index(ctx);

    asize = (int)duk_get_length(ctx, -1);
    if(!asize)
        RP_THROW(ctx, "python: rampart.call - internal error getting value");

    duk_get_prop_index(ctx, -1, 0);
    if(!duk_is_string(ctx, -1))
        RP_THROW(ctx, "python: rampart.call - internal error getting value");

    fname = duk_get_string(ctx, -1);
    snprintf(fname_copy, sizeof(fname_copy), "%s", fname);
    duk_pop(ctx);

    duk_push_string(ctx, fname);
    if(duk_peval(ctx))
        err="rampart.call(\"%s\", ...): No such function in rampart's global scope";
    else
    if(!duk_is_function(ctx, -1))
        err="rampart.call(\"%s\", ...): No such function in rampart's global scope";

    if(err)
    {
        char tbuf[1024];
        snprintf(tbuf, 1024, err, fname);
        if(forkwrite("R", sizeof(char)) == -1 || !send_val(finfo, NULL, tbuf))
        {
            duk_set_top(ctx, top);
            RP_THROW(ctx, "python: rampart.call - lost connection to the python helper process");
        }
        duk_set_top(ctx, top);

        return 1;
    }

    if(asize>1)
    {
        for (i=1;i<asize;i++)
        {
            duk_get_prop_index(ctx, aidx, (duk_uarridx_t)i);
        }
        duk_remove(ctx,aidx);
    }
    else
        duk_remove(ctx,aidx);   /* no arguments */

    /* send a JS error back to python as an error reply instead of unwinding */
    if(duk_pcall(ctx, asize-1) != DUK_EXEC_SUCCESS)
    {
        const char *msg = rp_js_error_string(ctx, -1);
        char *emsg = NULL;
        if(asprintf(&emsg, "rampart.call(\"%s\", ...): %s", fname_copy, msg) < 0)
            emsg = NULL;
        if(forkwrite("R", sizeof(char)) == -1 || !send_val(finfo, NULL, emsg ? emsg : "rampart.call: JavaScript error"))
        {
            duk_set_top(ctx, top);
            RP_THROW(ctx, "python: rampart.call - lost connection to the python helper process");
        }
        free(emsg);
        duk_set_top(ctx, top);
        return 1;
    }

    if (!duk_is_undefined(ctx, -1))
    {
        PyGILState_STATE state;

        state=PYLOCK;

        start_jstopy(ctx);
        pArgs=type_to_pytype(ctx, -1);

        PYUNLOCK(state);

        if(forkwrite("R", sizeof(char)) == -1 || !send_val(finfo, pArgs, NULL))
        {
            duk_set_top(ctx, top);
            RP_THROW(ctx, "python: rampart.call - lost connection to the python helper process");
        }

        state=PYLOCK;
        RP_Py_XDECREF(pArgs);
        PYUNLOCK(state);
        duk_set_top(ctx, top);
        return 1;
    }

    if(forkwrite("R", sizeof(char)) == -1 || !send_val(finfo, pArgs, NULL))
    {
        duk_set_top(ctx, top);
        RP_THROW(ctx, "python: rampart.call - lost connection to the python helper process");
    }

    duk_set_top(ctx, top);

    return 1;
}

static PyObject *parent_import(duk_context *ctx, const char *script, int typeno, char **fnames, char **fstring)
{
    PFI *finfo = check_fork();
    size_t script_sz = strlen(script)+1; //include the null
    PyObject *pModule=NULL;
    char status='\0';
    char type='X', *stype = (typeno ? "s": "i");

    if(!finfo)
        return NULL;

    // stype is "s" or "i".  See do_fork loop below
    if(forkwrite(stype, sizeof(char)) == -1)
        return NULL;

    if(forkwrite(&script_sz, sizeof(size_t)) == -1)
        return NULL;

    if(forkwrite(script, script_sz) == -1)
        return NULL;

    goagain:
    if(forkread(&type, sizeof(char)) == -1)
        return NULL;

    // we are waiting for import to complete, however
    // if we get a 't' or a 'c', we got a request for rampart.triggerEvent or
    // rampart.call somewhere in the main script.  Process request and loop back
    // to wait for python to finish importing.
    if(type == 't')
    {
        do_trigger(ctx, finfo);
        goto goagain;
    }
    else if(type == 'c')
    {
        if(!do_call(ctx, finfo))
            RP_THROW(ctx, "python: rampart.call - internal error getting value");
        goto goagain;
    }
    else if(type != 'M')
        return NULL;

    if(forkread(&pModule, sizeof(PyObject *)) == -1)
        return NULL;

    rp_debug_printf(4,"in parent got pmod=%p\n",pModule);

    if(forkread(&status, sizeof(char)) == -1)
        return NULL;

    if(status == 'o')
    {
        char *funcnames=NULL;
        char *funcstring=NULL;
        size_t flen=0;

        if(forkread(&flen, sizeof(size_t)) == -1)
            return NULL;

        REMALLOC(funcnames, flen);
        if(forkread(funcnames, flen) == -1)
        {
            free(funcnames);
            return NULL;
        }
        *fnames = funcnames;

        if(forkread(&flen, sizeof(size_t)) == -1)
        {
            // bug fix: free fnames and NULL out pointer on forkread failure - 2026-02-27
            free(*fnames);
            *fnames = NULL;
            return NULL;
        }

        REMALLOC(funcstring, flen);
        if(forkread(funcstring, flen) == -1)
        {
            free(funcstring);
            // bug fix: free fnames and NULL out pointer on funcstring forkread failure - 2026-02-27
            free(*fnames);
            *fnames = NULL;
            return NULL;
        }
        *fstring = funcstring;
        return pModule;
    }
    else if(status == 'e')
    {
        char *pErr=NULL;
        size_t pErr_sz=0;

        if(forkread(&pErr_sz, sizeof(size_t)) == -1)
            return NULL;

        REMALLOC(pErr, pErr_sz);
        if(forkread(pErr, pErr_sz) == -1)
        {
            free(pErr);
            return NULL;
        }
        duk_push_string(finfo->ctx, pErr);
        free(pErr);
        *fnames=NULL;
    }
    else
        duk_push_string(finfo->ctx, "Unknown error importing from child process");

    return NULL;
}

/* parent_import is above */
/* type 0=import, 1=importString */
static int child_import(PFI *finfo, int type)
{
    size_t script_sz;
    char *script=NULL;
    const char *exc=NULL;
    PyObject *pModule=NULL, *pCode=NULL;
    char *modname="module_from_string",
         *scriptname="*.js",
         *s,
         *freeme=NULL;
    char buf[MAX_EXCEPTION_LENGTH];

    rp_debug_printf(4,"in child_import\n");
    if (forkread(&script_sz, sizeof(size_t))  == -1)
    {
        rp_debug_printf(4,"fail read script_sz");
        return 0;
    }

    REMALLOC(script, script_sz);
    freeme=script;

    if (forkread(script, script_sz)  == -1)
    {
        rp_debug_printf(4,"fail read script");
        return 0;
    }

    if(type)
    {
        if( (s=strchr(script, '\xff')) )
        {
            modname=script;
            script=s+1;
            *s='\0';
            if( (s=strchr(script, '\xff')) )
            {
                scriptname=script;
                script=s+1;
                *s='\0';
            }
        }
    }

    rp_debug_printf(4,"in child_import - python_is_init=%d\n",python_is_init);
    if(!python_is_init)
        rp_duk_python_init(finfo->ctx);

    if(type)
    {
        pCode = Py_CompileString(script, scriptname, Py_file_input);
        rp_debug_printf(4,"in _child_import - pCode = %p\n", pCode);

        if(!pCode)
        {
            exc = get_exception(buf);
            rp_debug_printf(4,"child_import: !pCode: %s, script:%s\n%s\n",exc, scriptname, script);
        }
        else
        {
            rp_debug_printf(4,"in child_import -PyImport_ExecCodeModule(%s, %p)\n",modname, pCode);
            rp_py_enter();   /* see rp_cb_acquire */
            pModule = PyImport_ExecCodeModule(modname, pCode );
            rp_py_leave(1);
            RP_Py_XDECREF(pCode);
            rp_debug_printf(4,"in child_import - pModule = %p\n", pModule);
        }
    }
    else
    {
        rp_debug_printf(4,"in child_import -importModule '%s'\n",script);
        rp_py_enter();   /* see rp_cb_acquire */
        pModule = PyImport_ImportModule(script);
        rp_py_leave(1);
        rp_debug_printf(4,"in child_import - pModule = %p\n", pModule);
    }

    if(!pModule && !exc)
        exc = get_exception(buf);

    free(freeme);

    if(forkwrite("M", sizeof(char)) == -1)
        return 0;

    if(forkwrite(&pModule, sizeof(PyObject*)) == -1)
        return 0;

    if(!exc)
    {
        char *funcnames = strdup("");   /* lookups are lazy */
        size_t flen = strlen(funcnames)+1;
        PyObject *pResStr = PyObject_Str(pModule);
        const char *funcstring;

        if(pResStr)
            funcstring = PyUnicode_AsUTF8(pResStr);
        else
            funcstring = "(unknown pyfunction)";

        if(forkwrite("o", sizeof(char)) == -1)
            return 0;

        if(forkwrite(&flen, sizeof(size_t)) == -1)
            return 0;
        if(forkwrite(funcnames, flen) == -1)
            return 0;
        free(funcnames);

        flen = strlen(funcstring) + 1;
        if(forkwrite(&flen, sizeof(size_t)) == -1)
            return 0;
        if(forkwrite(funcstring, flen) == -1)
            return 0;

        RP_Py_XDECREF(pResStr);
    }
    else
    {
        size_t exc_sz=strlen(exc)+1;

        if(forkwrite("e", sizeof(char)) == -1)
            return 0;

        if(forkwrite(&exc_sz, sizeof(size_t)) == -1)
            return 0;

        if(forkwrite(exc, exc_sz) == -1)
            return 0;
    }

    return 1;
}

#define pyobj_to_bytes(pbytes,obj,sz) ({\
    char *_res;\
    PyObject *pbytes=PyPickle_WriteObjectToString((obj),Py_MARSHAL_VERSION);\
    PyBytes_AsStringAndSize( pbytes, &_res, &(sz) );\
    (sz)++;\
    RP_Py_XDECREF(pbytes);\
    _res;\
})

int child_get_val(PFI* finfo)
{
    PyObject *pRef=NULL, *pBytes=NULL;

    if(forkread(&pRef, sizeof(PyObject *)) == -1)
        return 0;

    rp_debug_printf(4,"translating pRef=%p to pickle bytes\n", pRef);
    pBytes=PyPickle_WriteObjectToString(pRef,Py_MARSHAL_VERSION);

    if(!pBytes)
    {

        PyErr_Clear(); //clear error from failed pickle

        // this object cannot be pickled.  We need to store it in this proc
        PyObject *pResStr = PyObject_Str(pRef);
        const char *str;

        if(pResStr)
            str = PyUnicode_AsUTF8(pResStr);
        else
            str = "(unknown pytype)";

        size_t str_sz = strlen(str) + 1;

        if(forkwrite("s", sizeof(char)) == -1)
            return 0;

        if(forkwrite(&str_sz, sizeof(size_t)) == -1)
            return 0;

        if(forkwrite(str, str_sz) == -1)
            return 0;

        RP_Py_XDECREF(pResStr);
    }
    else
    {
        Py_ssize_t pickle_sz;
        char *pickle;

        rp_debug_printf(4,"extracting bytes from pBytes=%p\n", pBytes);
        PyBytes_AsStringAndSize( pBytes, &pickle, &pickle_sz );
        pickle_sz++;

        if(forkwrite("m", sizeof(char)) == -1)
            return 0;

        if(forkwrite(&pickle_sz, sizeof(Py_ssize_t)) == -1)
            return 0;

        rp_debug_printf(4,"bytes sz=%d\n", (int)pickle_sz);
        if(forkwrite(pickle, pickle_sz) == -1)
            return 0;

        RP_Py_XDECREF(pBytes);
    }
    return 1;
}


static char *parent_py_call_read_error(PFI *finfo)
{
    duk_size_t sz;
    char *errmsg=NULL;

    if(forkread(&sz, sizeof(duk_size_t)) == -1)
        return NULL;

    REMALLOC(errmsg, (size_t)sz);

    if(forkread(errmsg, sz) == -1)
    {
        free(errmsg);
        return NULL;
    }
    return errmsg;
}

static char *parent_read_val(PFI *finfo, duk_idx_t existing_func_idx)
{
    char retval='X';
    char *errmsg=NULL;
    duk_context *ctx = finfo->ctx;
    char *pipe_error="pipe error";

    goagain:
    if(forkread(&retval, sizeof(char)) == -1)
        return strdup(pipe_error);

    // we are waiting for function to end, however
    // if we get a 't' or a 'c', we got a request for rampart.triggerEvent or
    // rampart.call somewhere in the function.  Process request and loop back
    // to wait for python function to return
    if(retval == 't')
    {
        do_trigger(ctx, finfo);
        goto goagain;
    }
    else if(retval == 'c')
    {
        if(!do_call(ctx, finfo))
            RP_THROW(ctx, "python: rampart.call - internal error getting value");
        goto goagain;
    }

    // python function returned something:
    else if(retval == 'e') // returned an error
    {
        errmsg=parent_py_call_read_error(finfo);

        if(!errmsg)
            return strdup(pipe_error);

        // RP_THROW with a free in the middle
        duk_push_error_object(ctx, DUK_ERR_SYNTAX_ERROR, "%s", errmsg);
        free(errmsg);
        (void) duk_throw(ctx);
    }
    else if(retval == 'r') // returned a ref, get reference to var, var stays in child
    {
        PyObject *pRef=NULL;
        size_t sz=0;
        char *refstr=NULL;
        int is_func=0;
        char *funcnames=NULL;
        size_t flen=0;

        if(forkread(&pRef, sizeof(duk_size_t)) == -1)
            return strdup(pipe_error);

        if(forkread(&sz, sizeof(duk_size_t)) == -1)
            return strdup(pipe_error);

        REMALLOC(refstr, sz);

        rp_debug_printf(4,"receiving refstring, sz=%d\n", (int)sz);

        if(forkread(refstr, sz) == -1)
            return strdup(pipe_error);

        rp_debug_printf(4,"refstring=%s\n", refstr);
        rp_debug_printf(4,"STORING pRef=%p in JS object\n", pRef);

        if(forkread(&flen, sizeof(size_t)) == -1)
            return strdup(pipe_error);

        if(flen)
        {
            REMALLOC(funcnames, flen);
            if(forkread(funcnames, flen) == -1)
            {
                free(funcnames);
                return strdup(pipe_error);
            }
        }

        if(forkread(&is_func, sizeof(int)) == -1)
        {
            free(funcnames);
            return strdup(pipe_error);
        }

        // do this before make_pyval, which might trigger finalizers
        // and disrupt the flow of info over the pipe
        errmsg=parent_py_call_read_error(finfo);
        if(!errmsg)
            return strdup(pipe_error);
        if(!pRef)
        {
            if(strlen(errmsg))
                duk_push_string(ctx, errmsg);
            else
                duk_push_undefined(ctx);

            free(funcnames);
            free(refstr);
            free(errmsg);
            errmsg=NULL;
            return errmsg;
        }
        else if(is_func)
        {
            //when called from parent_named_call
            if(existing_func_idx > -1)
                duk_dup(ctx, existing_func_idx);
            else
                duk_push_c_function(ctx, py_call, DUK_VARARGS);

            put_func_attributes(ctx, NULL, pRef, NULL, refstr);
            rp_debug_printf(5, "putting finalizer on pRef\n");
            if(existing_func_idx < 0)
                proxify_func(ctx);
        }
        else
        {
            rp_debug_printf(5, "make_pyval\n");
            make_pyval(ctx, NULL, _get_pref_str, _get_pref_val, funcnames, pRef, refstr);
        }

        free(refstr);
        free(funcnames);

        duk_push_string(ctx, errmsg);
        free(errmsg);
        errmsg=NULL;
        duk_put_prop_string(ctx, -2, "errMsg");
    }
    else
    {
        rp_debug_printf(4,"in parent_read_val, got bad response '%c' 0x%2x\n", retval, retval);
        //putc(retval,stderr); while (forkread(&retval, sizeof(char)) != -1) putc(retval,stderr);
        return strdup("error: bad response from python child process");
    }
    return errmsg;

}
static char *parent_py_call(PyObject * pModule, const char *fname)
{
    PFI *finfo = check_fork();
    PyObject *pArgs=NULL, *pValue=NULL, *pBytes=NULL;
    duk_context *ctx;
    duk_idx_t i=1, top;
    char *pickle=NULL;
    Py_ssize_t pickle_sz=0;
    size_t fname_sz = 0;
    char *pipe_error="pipe error";
    PyGILState_STATE state;

    if(!finfo)
        return strdup("error retrieving fork information.");

    if(fname) //method call
        fname_sz = strlen(fname)+1;


    ctx=finfo->ctx;
    top=duk_get_top(ctx);

    rp_debug_printf(4,"parent_py_call, top=%d\n", (int)top);

    if( i<top) //we have arguments
    {
        PyObject **pPtrs = NULL, *kwdict=NULL;
        int npPtrs=0, kw_kept=0;

        state = PYLOCK;

        kwdict=PyDict_New(); //this holds named parameters/keyword args to function

        // create the jsobj->pyobj map.  Used to detect and fix cyclical references
        start_jstopy(ctx);

        // put keyword args into kwdict
        while(i<top)
        {   //if in javascript we get the call pysomething.dosomething({pyargs: {arg1:val1,arg2:val2}})
            if( duk_is_object(ctx, i) && duk_has_prop_string(ctx, i, "pyArgs") )
            {
                PyObject *val=NULL;
                const char *key;

                duk_get_prop_string(ctx, i, "pyArgs");
                // bug fix: removed duplicate PyDict_New() that leaked prior dict - 2026-02-27
                duk_enum(ctx,-1,0);
                while (duk_next(ctx,-1,1))
                {
                    key = duk_rp_utf8_string(ctx, -2);
                    if( duk_is_object(ctx,-1) &&
                        duk_has_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("pvalue"))
                    )
                    {
                        duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("pvalue"));
                        val=(PyObject *)duk_get_pointer(ctx, -1);
                        // pydict_setitem DOES NOT steal a reference. Go Figure.
                        // so dont do: Py_XINCREF(pValue);
                        duk_pop(ctx);
                    }
                    else if( duk_is_object(ctx,-1) &&
                        duk_has_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("pref"))
                    )
                    {
                        //"pref" is a pointer obtained from and valid in this thread's child proc
                        //store it as a long in a dictionary so it is pickleable
                        void *refptr = NULL;

                        parent_fix_pval(ctx, -1);
                        duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("pref"));
                        refptr = duk_get_pointer(ctx, -1);
                        duk_pop(ctx);

                        REMALLOC(pPtrs, sizeof(PyObject *) * (npPtrs + 1));
                        pPtrs[npPtrs] = PyLong_FromVoidPtr(refptr);
                        val = PyDict_New();
                        PyDict_SetItemString(val, "___REF_IN_CHILD___", pPtrs[npPtrs]);
                        rp_debug_printf(4,"PUT pRef from storage in PyObj, sending pRef=%p\n", refptr);
                        npPtrs++;
                    }
                    else //its a js var, so convert to py var
                        val=type_to_pytype(ctx, -1);

                    PyDict_SetItemString(kwdict, key, val);
                    // bug fix: decref val after PyDict_SetItemString to prevent refcount leak - 2026-02-27
                    Py_XDECREF(val);
                    duk_pop_2(ctx);
                }
                duk_pop_2(ctx);//enum, pykeyword value

                /* keep it (and python objects only it references) alive until the call returns */
                duk_pull(ctx, i);
                kw_kept = 1;
                break;// only do this once.
            }
            i++;
        }

        i=1;
        top=duk_get_top(ctx) - kw_kept;

        pArgs = PyTuple_New((int)top); // one less because we are starting at index 1, one extra for kwdict, even if it is empty

        start_jstopy(ctx);
        //iterate through parameters, starting with the second.
        while (i<top)
        {
            // check if this is a variable returned from this function, with hidden pyobject in it.
            /*
            if( duk_is_object(ctx,i) &&
                duk_has_prop_string(ctx, i, DUK_HIDDEN_SYMBOL("pvalue"))
            )
            {
                //this is actually caught in _py_call and as such is unnecessary
                RP_THROW(ctx, "Cannot use a python variable from another thread");
            }
            else   */

            // check if this is a reference to a pyobject stored in child proc
            if( duk_is_object(ctx,i) &&
                duk_has_prop_string(ctx, i, DUK_HIDDEN_SYMBOL("pref"))
            )
            {
                //store it as a long in a dictionary
                void *refptr = NULL;
                parent_fix_pval(ctx, -1);
                duk_get_prop_string(ctx, i, DUK_HIDDEN_SYMBOL("pref"));
                refptr = duk_get_pointer(ctx, -1);
                duk_pop(ctx);
                REMALLOC(pPtrs, sizeof(PyObject *) * (npPtrs + 1));
                pPtrs[npPtrs] = PyLong_FromVoidPtr(refptr);
                pValue = PyDict_New();
                PyDict_SetItemString(pValue, "___REF_IN_CHILD___", pPtrs[npPtrs]);
                rp_debug_printf(4,"PUT pRef from storage in PyObj, sending pRef=%p\n", refptr);
                npPtrs++;
            }
            else
                pValue=type_to_pytype(ctx, i);

            if(pValue==NULL)
            {
                PYUNLOCK(state);
                return strdup("error setting pValue");
            }

            PyTuple_SetItem(pArgs, (int)i-1, pValue);
            i++;
        }

        //add the kwdict at the end of tuple
        PyTuple_SetItem(pArgs, (int)i-1, kwdict);

        rp_debug_printf(4,"pArgs = %p, %s\n", pArgs, PyUnicode_AsUTF8(PyObject_Str(pArgs)) );

        pBytes=PyPickle_WriteObjectToString(pArgs,Py_MARSHAL_VERSION);
        if(!pBytes)
        {
            char buf[MAX_EXCEPTION_LENGTH];
            fprintf(stderr, "exception: %s\n", get_exception(buf));
            abort();
        }
        PyBytes_AsStringAndSize( pBytes, &pickle, &pickle_sz );
        pickle_sz++;

        RP_Py_XDECREF(pArgs);
        if(pPtrs)
        {
            for (i=0;i<npPtrs;i++)
                RP_Py_XDECREF(pPtrs[i]);
            free(pPtrs);
        }
        PYUNLOCK(state);
    }


    if(forkwrite("p", sizeof(char)) == -1)
        return strdup(pipe_error);

    if(forkwrite(&pModule, sizeof(PyObject *)) == -1)
        return strdup(pipe_error);

    if(forkwrite(&fname_sz, sizeof(size_t)) == -1)
        return strdup(pipe_error);

    if( fname_sz ) //method call
    {
        if(forkwrite(fname, fname_sz) == -1)
            return strdup(pipe_error);
    }

    if(forkwrite(&pickle_sz, sizeof(duk_size_t)) == -1)
        return strdup(pipe_error);

    if(pickle_sz)
    {
        rp_debug_printf(4,"in parent_py_call - sending: pickle=%p, pickle_sz=%d\n",pickle, (int)pickle_sz);
        //rp_debug_printf(4,"reader=%d, writer=%d\n", finfo->reader, finfo->writer);
        rp_debug_printfhex(4,pickle, pickle_sz, "pickle=0x");
        if(forkwrite(pickle, pickle_sz) == -1)
        {
            state = PYLOCK;
            RP_Py_XDECREF(pBytes);
            PYUNLOCK(state);

            return strdup(pipe_error);
        }
        state = PYLOCK;
        RP_Py_XDECREF(pBytes);
        PYUNLOCK(state);
    }

    return parent_read_val(finfo, -1);
}

static PyObject *py_call_in_child(char *fname, PyObject *pModule, PyObject *pArgs, PyObject *kwdict, char **errmsg)
{
    PyObject *pValue=NULL, *pFunc=NULL;
    char *err=NULL;

    if(pModule == NULL)
    {
        err="Error: No Module Found";
        goto end;
    }

    if(!pArgs)
        pArgs=PyTuple_New(0);

    rp_debug_printf(4,"in call %p, %s\n", pModule, (fname? fname: "non-method call") );

    if(fname) //method call
        pFunc = PyObject_GetAttrString(pModule, fname);
    else
        pFunc = pModule;

    rp_debug_printf_pyvar(4,x,pModule,"got func %s(%p) from %s, function callable = %d\n", fname, pFunc, x, pFunc?(int)PyCallable_Check(pFunc):0);

    if (!pFunc || !PyCallable_Check(pFunc))
    {
        rp_debug_printf(4,"error pfunc=%p, callable=%d\n", pFunc, pFunc?(int)PyCallable_Check(pFunc):0);
        err="error calling python function: %s";
        // bug fix: uncommented goto end for NULL pValue check - 2026-02-27
        goto end;
    }

    rp_debug_printf(4,"CALLING with args=%p, nargs=%d\n", pArgs, (int) (pArgs ? PyTuple_Size(pArgs) : 0) );

    dcheckvar(4,pArgs);
    dcheckvar(4,pFunc);
    rp_debug_printf_pyvar(4, x, pFunc, "tpcall func=%s\n", x );
    rp_debug_printf_pyvar(4,x,pArgs, "tpcall args=%s\n", x );
    rp_debug_printf_pyvar(4,x,kwdict,"tpcall kwdict=%s\n", x );

    //pValue = PyObject_CallObject(pFunc, pArgs);
    rp_py_enter();   /* see rp_cb_acquire */
    pValue = Py_TYPE(pFunc)->tp_call(pFunc, pArgs, kwdict);
    rp_py_leave(1);
    rp_debug_printf(4,"CALLED\n");

    if(!pValue) {
        err="error calling python function: %s";
        goto end;
    }

    /* NOTE: callable results were decref'd here ("too many refs", as in
       make_pyfunc) -- but a freshly constructed callable has only the one
       reference from tp_call, and this child-side pointer is the handle the
       parent will use for later calls/finalization.  Keep the reference. */

    end:

    rp_debug_printf(4,"end: pValue=%p\n",pValue);
    if(fname)
        RP_Py_XDECREF(pFunc);
    RP_Py_XDECREF(pArgs);
    RP_Py_XDECREF(kwdict);
    if(err)
    {
        char buf[MAX_EXCEPTION_LENGTH];
        asprintf(errmsg, err, get_exception(buf));
    }
    else if (PyErr_Occurred())
    {
        char buf[MAX_EXCEPTION_LENGTH];
        char *exc = get_exception(buf);
        asprintf(errmsg, "Non-fatal error occured while executing '%s': %s", fname, &exc[1]);
    }
    rp_debug_printf_pyvar(4, x, pValue, "returning value %p %s\n", pValue, x );
    return pValue;
}

static int child_py_call_write_error(PFI *finfo, char *errmsg)
{
    duk_size_t sz=0;
    int needsfree=0;

    if(!errmsg)
        errmsg="";
    else
        needsfree=1;

    rp_debug_printf(4,"writing error msg: '%s'\n", errmsg);
    sz=strlen(errmsg)+1;

    if(forkwrite(&sz, sizeof(duk_size_t)) == -1)
        return 0;

    if(forkwrite(errmsg, sz) == -1)
        return 0;

    if(needsfree)
        free(errmsg);

    return 1;
}

static int child_write_var(PFI *finfo, PyObject *pRes, char *errmsg)
{
    if(!pRes && errmsg)
    {
        if(forkwrite("e", sizeof(char)) == -1)
            return 0;
        if(!child_py_call_write_error(finfo, errmsg))
            return 0;
    }
    else
    {
        int callable=0;
        //for some reason, we need to do this before attempting to pickle
        //after that PyObject_Dir returns NULL with error
        char *funcnames = NULL;
        size_t flen = 0;
        const char *resstr = "";
        size_t str_sz = 1;
        PyObject *pStr=NULL;

        if(pRes)
        {
            funcnames = strdup("");   /* lookups are lazy */
            flen = strlen(funcnames)+1;
            pStr=PyObject_Str(pRes);
            if(pStr)
                resstr=PyUnicode_AsUTF8(pStr);
            else
                resstr = "(unknown pytype)";

            str_sz=strlen(resstr) + 1;
        }

        rp_debug_printf(4,"funcs = %s\n", funcnames);

        if(forkwrite("r", sizeof(char)) == -1)
            return 0;

        rp_debug_printf(4,"SENDING pRes=%p for storage\n", pRes);
        if(forkwrite(&pRes, sizeof(PyObject *)) == -1)
            return 0;

        if(forkwrite(&str_sz, sizeof(size_t)) == -1)
            return 0;

        //rp_debug_printf(4,"sending %s, size=%d\n", resstr, (int)str_sz);
        if(forkwrite(resstr, str_sz) == -1)
            return 0;

        RP_Py_XDECREF(pStr);

        if(forkwrite(&flen, sizeof(size_t)) == -1)
            return 0;

        if(flen)
        {
            if(forkwrite(funcnames, flen) == -1)
                return 0;
            free(funcnames);
        }

        if(PyCallable_Check(pRes))
            callable=1;

        if(forkwrite(&callable, sizeof(int)) == -1)
            return 0;

        if(!child_py_call_write_error(finfo, errmsg))
            return 0;
    }
    return 1;
}

static int child_py_call(PFI *finfo)
{
    PyObject *pModule=NULL, *pRes=NULL, *pArgs=NULL, *kwdict=NULL;
    char *fname=NULL;
    char *pickle=NULL;
    Py_ssize_t pickle_sz=0;
    size_t fname_sz = 0;
    char  *errmsg = NULL;
    int ret=0;

    if(forkread(&pModule, sizeof(PyObject *)) == -1)
        return 0;

    rp_debug_printf(4,"in child_py_call, pmod=%p\n", pModule);
    if(forkread(&fname_sz, sizeof(size_t)) == -1)
        return 0;

    if(fname_sz) //method call
    {
        REMALLOC(fname, fname_sz);
        if(forkread(fname, fname_sz) == -1)
        {
            // bug fix: free fname on forkread failure to prevent leak - 2026-02-27
            free(fname);
            return 0;
        }
    }

    if(forkread(&pickle_sz, sizeof(Py_ssize_t)) == -1)
    {
        // bug fix: free fname on forkread failure to prevent leak - 2026-02-27
        free(fname);
        return 0;
    }

    rp_debug_printf(4,"in child_py_call - received, pickle_sz=%d\n", (int)pickle_sz);
    if(pickle_sz > 0)
    {
        REMALLOC(pickle, (size_t) pickle_sz);
        if(forkread(pickle, (size_t)pickle_sz) == -1)
        {
            // bug fix: free fname and pickle on forkread failure to prevent leak - 2026-02-27
            free(fname);
            free(pickle);
            return 0;
        }

        //rp_debug_printf(4,"reader=%d, writer=%d\n", finfo->reader, finfo->writer);
        rp_debug_printfhex(4,pickle, pickle_sz, "pickle=0x");
        pArgs=PyPickle_ReadObjectFromString((const char*)pickle, pickle_sz);
        free(pickle);

        if(!pArgs || !PyTuple_Check(pArgs) )
        {
            size_t sz=0;
            const char *errmsg = "failed to decode pickled value";
            rp_debug_printf(4,"writing error %s", errmsg);
            //if( pArgs && !PyTuple_Check(pArgs) ) rp_debug_printf(4,"its not null, but its not a tuple");
            sz = strlen(errmsg) + 1;

            // bug fix: free fname on forkwrite failures to prevent leak - 2026-02-27
            if(forkwrite("e", sizeof(char)) == -1)
            {
                free(fname);
                return 0;
            }

            if(forkwrite(&sz, sizeof(duk_size_t)) == -1)
            {
                free(fname);
                return 0;
            }

            if(forkwrite(errmsg, sz) == -1)
            {
                free(fname);
                return 0;
            }

            free(fname);
            return 1;
        }
    }

    if(pArgs)
    {
        Py_ssize_t len=PyTuple_Size(pArgs);

        rp_debug_printf_pyvar(4,x,pArgs,"pArgs1 = %p, %s\n", pArgs, x );
        // take the dictionary back out
        kwdict = PyTuple_GetItem(pArgs, len-1);
        Py_XINCREF(kwdict);
        len--;
        _PyTuple_Resize(&pArgs, len);

        rp_debug_printf_pyvar(4,x,pArgs,"pArgs = %p, %s\n", pArgs, x );

        // swap ref markers for their objects
        {
            PyObject *t = resolve_child_refs(kwdict);
            Py_DECREF(kwdict);
            kwdict = t;
            t = resolve_child_refs(pArgs);
            Py_DECREF(pArgs);
            pArgs = t;
        }
    }

    pRes=py_call_in_child(fname, pModule, pArgs, kwdict, &errmsg);
    if(fname)
        free(fname);

    ret = child_write_var(finfo, pRes, errmsg);

    return ret;
}

/* obj.key / obj[index] from JS (both paths): attribute, then item; new ref or NULL */
static PyObject *py_lookup(PyObject *parent, const char *key, int index)
{
    PyObject *pValue = NULL;

    rp_py_enter();   /* getters run python; see rp_cb_acquire */
    if(index > -1)
    {
        if(PyTuple_Check(parent))
        {
            pValue = PyTuple_GetItem(parent, (Py_ssize_t)index);   // borrowed
            Py_XINCREF(pValue);
        }
        else if(PyList_Check(parent))
        {
            pValue = PyList_GetItem(parent, (Py_ssize_t)index);    // borrowed
            Py_XINCREF(pValue);
        }
        else
        {
            PyObject *pIdx = PyLong_FromLong((long)index);
            pValue = PyObject_GetItem(parent, pIdx);
            Py_XDECREF(pIdx);
        }
    }
    else
    {
        pValue = PyObject_GetAttrString(parent, key);
        if(!pValue)
        {
            PyErr_Clear();
            if(PyDict_Check(parent))
            {
                pValue = PyDict_GetItemString(parent, key);          // borrowed
                Py_XINCREF(pValue);
            }
            else if(Py_TYPE(parent)->tp_as_mapping && Py_TYPE(parent)->tp_as_mapping->mp_subscript)
            {
                PyObject *pKey = PyUnicode_FromString(key);
                pValue = PyObject_GetItem(parent, pKey);
                Py_XDECREF(pKey);
            }
        }
    }
    if(!pValue)
        PyErr_Clear();
    rp_py_leave(1);
    return pValue;
}

static char *parent_get(PyObject *parentVal, const char *key, int index, duk_idx_t existing_func_idx)
{
    PFI *finfo = check_fork();
    char *pipe_error="pipe error";
    size_t sz = strlen(key)+1;

    rp_debug_printf(4, "parent_get, parentVal=%p, key=%s, idx=%d\n", parentVal, key, (int)index);

    if(index>-1) //accessing list/tuple index
    {
        if(forkwrite("G", sizeof(char)) == -1)
            return strdup(pipe_error);
    }
    else  //accessing attribute of object
    {
        if(forkwrite("g", sizeof(char)) == -1)
            return strdup(pipe_error);
    }

    if(forkwrite(&parentVal, sizeof(PyObject*)) == -1)
        return strdup(pipe_error);

    if(index>-1)
    {
        if(forkwrite(&index, sizeof(int)) == -1)
            return strdup(pipe_error);
    }
    else
    {
        if(forkwrite(&sz, sizeof(size_t)) == -1)
            return strdup(pipe_error);

        if(forkwrite(key, sz) == -1)
            return strdup(pipe_error);
    }

    return parent_read_val(finfo, existing_func_idx);
}

static int child_get(PFI *finfo, int using_index)
{
    PyObject *parentValue=NULL, *pValue=NULL;
    int ret=0;
    char *key=NULL;
    size_t sz=0;
    int index=-1;

    if(forkread(&parentValue, sizeof(PyObject *)) == -1)
        return 0;

    if(using_index)
    {
        if(forkread(&index, sizeof(int)) == -1)
            return 0;
        pValue = py_lookup(parentValue, NULL, index);
    }
    else
    {
        if(forkread(&sz, sizeof(size_t)) == -1)
            return 0;

        REMALLOC(key, sz);

        if(forkread(key, sz) == -1)
            return 0;

        pValue = py_lookup(parentValue, key, -1);
    }
    ret = child_write_var(finfo, pValue, NULL);

    if(key)
        free(key);

    return ret;
}

static int parent_pid=0;

/* in child process, loop and await commands */
/* run one command from the parent (command loop, or nested inside rampart.call) */
static int child_dispatch(PFI *finfo, char command)
{
    rp_debug_printf(4,"in fork_loop -- COMMAND='%c'\n", command);
    switch(command)
    {
        case 'p': return child_py_call(finfo);
        case 's': return child_import(finfo, 1);
        case 'i': return child_import(finfo, 0);
        case 'f': return child_finalizer(finfo);
        case 'g': return child_get(finfo,0);
        case 'G': return child_get(finfo,1);
        case 'v': return child_get_val(finfo);
    }
    return 0;
}

static void do_fork_loop(PFI *finfo)
{
    rp_frames_init_base();   /* the helper's base frame */

    while(1)
    {
        char command='\0';
        int ret = 0;

        //if( kill(parent_pid,0) )
        //    exit(0);

        /* idle: let python threads run; an idle-time triggerEvent may write the pipe */
        {
            PyThreadState *ts = Py_IsInitialized() ? PyEval_SaveThread() : NULL;
            pthread_mutex_lock(&fr_lock);
            child_idle = 1;
            pthread_mutex_unlock(&fr_lock);
            ret = forkread(&command, sizeof(char));
            pthread_mutex_lock(&fr_lock);
            child_idle = 0;
            while(nframes > 1)     /* an idle-time trigger is writing */
                pthread_cond_wait(&fr_cond, &fr_lock);
            pthread_mutex_unlock(&fr_lock);
            if(ts)
                PyEval_RestoreThread(ts);
        }
        if (ret == 0)
        {
            /* a read of 0 size might mean the parent exited,
               otherwise this shouldn't happen                 */
            usleep(10000);
            continue;
        }

        ret = child_dispatch(finfo, command);

        if(!ret)
        {
            fprintf(stderr,"error in python fork\n");
            exit(1);
        }
#if rpydebug > 0
        if(PyErr_Occurred())
        {
            char buf[MAX_EXCEPTION_LENGTH];
            char *exc = get_exception(buf);
            rp_debug_printf(1, "EXCEPTION: '%c' %s\n", command, &exc[1]);
            exit(1);
        }
#endif
        RP_EMPTY_STACK(finfo->ctx);
    }
}


//static char *scr_txt = "rampart.utils.fprintf(rampart.utils.stderr,'YA, were in\\n');var p=require('rampart-python');p.__helper();\n";
static char *scr_txt = "var p=require('rampart-python');p.__helper(%d,%d,%d);\n";

static PFI *check_fork()
{
    int pidstatus;
    int threadno = get_thread_num();
    PFI *finfo = NULL;
    rp_debug_printf(5,"check_fork(), threadno=%d\n", threadno);

    RPYLOCK;
    if (n_pfi < threadno+1)
    {
        int i=n_pfi;
        //RPYLOCK;
        n_pfi=threadno+1;
        REMALLOC( pyforkinfo, n_pfi * sizeof (PFI*) );
        while(i<n_pfi)
        {
            pyforkinfo[i]=NULL;
            i++;
        }
        //RPYUNLOCK;
    }

    finfo = pyforkinfo[threadno];

    if(finfo == NULL)
    {
        if(is_forked)
        {
            fprintf(stderr, "Unexpected Error: previously opened pipe info no longer exists for python forkno %d\n", threadno);
            RPYUNLOCK;
            return NULL;
        }
        else
        {
            //printf("creating finfo for forkno %d\n", h->forkno);
            REMALLOC(pyforkinfo[threadno], sizeof(PFI));
            finfo=pyforkinfo[threadno];
            finfo->reader=-1;
            finfo->writer=-1;
            finfo->childpid=0;
            finfo->ctx = ( get_current_thread() )->ctx;

        }

    }
    RPYUNLOCK;

    /* waitpid: like kill(pid,0) except only works on child processes */
    if (!finfo->childpid || waitpid(finfo->childpid, &pidstatus, WNOHANG))
    {
        if (is_forked)
        {
            rp_debug_printf(4,"ERROR:  we should have child process %d, but appears to be dead\n", finfo->childpid);
            finfo->childpid=0;
            finfo->reader=-1;
            finfo->writer=-1;

            return NULL;
        }

        int child2par[2], par2child[2];

        /* our creation run.  create pipes and setup for fork */
        if (rp_python_pipe(child2par) == -1)
        {
            fprintf(stderr, "child2par pipe failed\n");
            return NULL;
        }

        if (rp_python_pipe(par2child) == -1)
        {
            fprintf(stderr, "par2child pipe failed\n");
            return NULL;
        }

        /* if child died, close old pipes */
        if (finfo->writer > 0)
        {
            close(finfo->writer);
            finfo->writer = -1;
        }
        if (finfo->reader > 0)
        {
            close(finfo->reader);
            finfo->reader = -1;
        }

        /***** fork ******/
#ifdef RP_WINDOWS
        /* No fork: start the helper directly, as the child below would exec
           it, keeping the two pipe ends it is given by number */
        {
            char script[1024];
            char *hargv[] = { rampart_exec, "-c", script, NULL };
            int keep[2];
            rpc_spawn_opts so = RPC_SPAWN_OPTS_INIT;

            keep[0] = par2child[0];
            keep[1] = child2par[1];
            so.keep_fds = keep;
            so.nkeep = 2;
            sprintf(script, scr_txt, par2child[0], child2par[1], get_thread_num());
            rp_debug_printf(4,"starting %s -c %s\n", rampart_exec, script);
            finfo->childpid = rpc_spawn(rampart_exec, hargv, &so);
        }
#elif defined(__CYGWIN__)
        finfo->childpid = fork();   /* the child sets its environment below */
#else
        /* The helper is given its two pipe ends BY NUMBER in the script
         * text; rp_launch() keeps those and closes everything else, so the
         * helper holds none of the other threads' connections or pipes. */
        {
            char script[1024];
            char *hargv[] = { rampart_exec, "-c", script, NULL };
            int keep[2];

            keep[0] = par2child[0];
            keep[1] = child2par[1];
            sprintf(script, scr_txt, par2child[0], child2par[1], get_thread_num());
            rp_debug_printf(4,"executing %s -c %s\n", rampart_exec, script);
            finfo->childpid = rp_launch(rampart_exec, hargv, keep, 2);
        }
#endif
        if (finfo->childpid < 0)
        {
            fprintf(stderr, "fork failed");
            finfo->childpid = 0;
            return NULL;
        }

        if(finfo->childpid == 0)
        { /* Cygwin only: elsewhere rp_launch() has already exec'd the child */
            char script[1024];
            setproctitle("rampart py_helper");

            is_child=1;

            close(child2par[0]);
            close(par2child[1]);

#ifdef __CYGWIN__
            /* Cygwin's locale-aware I/O layer can cause EILSEQ errors
               when reading binary data on pipes if the locale expects
               valid multibyte sequences. Force C locale and binary mode. */
            setenv("CYGWIN", "binmode", 1);
            setenv("LC_ALL", "C", 1);
#endif

            // what a surprise, you can pass the pipe ints to the exec'd process, and it works.
            /* ...as long as they survive the exec: on the rp_pipe() build
             * (no socketpair) both ends are close-on-exec, so clear the
             * flag here -- in the child only, after fork, so the fds are
             * not leaked into every other subprocess. */
            rp_fd_keep_on_exec(par2child[0]);
            rp_fd_keep_on_exec(child2par[1]);
            sprintf(script, scr_txt, par2child[0], child2par[1], get_thread_num());
            rp_debug_printf(4,"executing %s -c %s\n", rampart_exec, script);

            execl(rampart_exec, rampart_exec, "-c", script, NULL);
        }
        else
        {
            //parent
            pid_t *pidarg=NULL;

            set_forked; // we are only going to allow this once, unlike sql where we could fork again with new transaction

            signal(SIGPIPE, SIG_IGN); //macos
            rp_sigchld_ignore();   // auto-reap; deferred while an exec() waits
            rp_pipe_close(child2par,1);
            rp_pipe_close(par2child,0);

            finfo->reader = child2par[0];
            finfo->writer = par2child[1];
            rp_debug_printf(4,"reader=%d, writer=%d\n", finfo->reader, finfo->writer);
            fcntl(finfo->reader, F_SETFL, 0);

            // a callback to kill child
            REMALLOC(pidarg, sizeof(pid_t));
            *pidarg = finfo->childpid;
            set_thread_fin_cb(rpthread[threadno], py_kill_child, pidarg);
        }
    }

    return finfo;
}

/* ************** END PYTHON FORKING ************************ */

#define get_pval(idx, needlock) ({\
    duk_idx_t _idx = duk_normalize_index(ctx, idx);\
    rp_debug_printf(4, "starting get_pval, idx=%d idx=%d\n", (int)_idx, (int)idx);\
    PyObject *_pval=NULL;\
    if( duk_get_prop_string(ctx, _idx, DUK_HIDDEN_SYMBOL("pvalue")) ) {\
        _pval=duk_get_pointer(ctx, -1);\
    };\
    duk_pop(ctx);\
    /* the lazy load if attr_fname is present */\
    rp_debug_printf(4,"checking for attr_fname\n");\
    if( _pval && duk_get_prop_string(ctx, _idx, DUK_HIDDEN_SYMBOL("attr_fname")) ) {\
        PyGILState_STATE st;\
        const char *attr_fname = duk_get_string(ctx, -1);\
        rp_debug_printf(4,"attr = '%s'\n",attr_fname);\
        PyObject *p=NULL;\
        if(needlock) st = PYLOCK;\
        p = PyObject_GetAttrString(_pval, attr_fname);\
        /* REPLACE pvalue with the value found under attr_fname */\
        duk_push_pointer(ctx, p);\
        duk_put_prop_string(ctx, _idx, DUK_HIDDEN_SYMBOL("pvalue"));\
        /* REMOVE IT since we now have the proper pvalue */\
        duk_del_prop_string(ctx, _idx, DUK_HIDDEN_SYMBOL("attr_fname"));\
        /* Save parent pointer (****remove me if not needed****) */\
        duk_push_pointer(ctx, _pval);\
        duk_put_prop_string(ctx, _idx, DUK_HIDDEN_SYMBOL("pparent"));\
        duk_push_c_function(ctx, pvalue_finalizer, 1);\
        duk_set_finalizer(ctx, _idx);\
        _pval=p;\
        if(needlock) PYUNLOCK(st);\
    }\
    if(_pval) duk_pop(ctx);\
    _pval;\
})

static duk_ret_t _p_to_string(duk_context *ctx)
{
    PyObject *pValue=NULL;
    PyGILState_STATE state;

    duk_push_this(ctx);
    //duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("pvalue"));
    //pValue=(PyObject *)duk_get_pointer(ctx, -1);
    state = PYLOCK;
    pValue=get_pval(-1,0);
    push_ptype_to_string(ctx, pValue);
    PYUNLOCK(state);
    return 1;
}


static duk_ret_t _p_to_value(duk_context *ctx)
{
    PyObject *pValue=NULL;
    PyGILState_STATE state;

    duk_push_this(ctx);
    // duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("pvalue"));
    // pValue=(PyObject *)duk_get_pointer(ctx, -1);
    pValue=get_pval(-1,1);
    start_pytojs(ctx);

    if(pValue)
    {
        start_pytojs(ctx);
        state = PYLOCK;
        rp_debug_printf_pyvar(4,x,pValue,"p_to_val for %s\n", x);
        push_ptype(ctx, pValue);
        PYUNLOCK(state);
    }
    else
        duk_push_null(ctx);

    return 1;
}

static duk_ret_t pvalue_finalizer(duk_context *ctx)
{
    PyObject *pValue=NULL;

    duk_get_prop_string(ctx, 0, DUK_HIDDEN_SYMBOL("pvalue"));
    pValue=(PyObject *)duk_get_pointer(ctx, -1);
    duk_pop(ctx);
    if(pValue)
    {
        PyGILState_STATE state = PYLOCK;
        rp_debug_printf_pyvar(5,x,pValue,"decref for %p (%s) with refcnt = %d\n", pValue, x, (int)Py_REFCNT(pValue));
        RP_Py_XDECREF(pValue);
        PYUNLOCK(state);

        duk_push_pointer(ctx,NULL);
        duk_put_prop_string(ctx, 0, DUK_HIDDEN_SYMBOL("pvalue"));
    }
    else
    {
        if(duk_get_prop_string(ctx, 0, DUK_HIDDEN_SYMBOL("pref")))
        {
            pValue=(PyObject *)duk_get_pointer(ctx, -1);
            if(pValue)
                parent_finalizer(pValue);
        }
    }
    return 0;
}

#define py_throw_fmt(fmtstr) do{\
    char buf[MAX_EXCEPTION_LENGTH];\
    char *exc = get_exception(buf);\
    PYUNLOCK(state);\
    RP_THROW(ctx, (fmtstr), exc);\
}while(0)



static void get_pyval_and_push(duk_context *ctx, duk_idx_t idx, const char *key, int index)
{
    PyObject *pValue=NULL, *parentValue=NULL;
    PyGILState_STATE state;

    if(!duk_get_prop_string(ctx, idx, DUK_HIDDEN_SYMBOL("pvalue")))
    {
        char *err=NULL;
        duk_pop(ctx);
        if(!duk_get_prop_string(ctx, idx, DUK_HIDDEN_SYMBOL("pref")))
            RP_THROW(ctx, "failed to retrieve python pointer in proxy.get"); //never will happen

        parentValue = duk_get_pointer(ctx, -1);

        if(!parentValue)
        {
            rp_debug_printf(4,"looking for %s in NULL, returning undefined\n", key);
            duk_push_undefined(ctx);
            return;
        }
        rp_debug_printf(4,"looking for %s in child\n", key);
        err=parent_get(parentValue, key, index, -1);

        if(err)
        {
            // RP_THROW with a free in the middle
            duk_push_error_object(ctx, DUK_ERR_SYNTAX_ERROR, "%s", err);
            free(err);
            (void) duk_throw(ctx);\
        }
        return;
    }

    parentValue = duk_get_pointer(ctx, -1);
    duk_pop(ctx);

    state=PYLOCK;
    rp_debug_printf_pyvar(4,x,parentValue,"looking in %s\n", x);

    // if tuple or list
    if (index > -1 && !PyTuple_Check(parentValue) && !PyList_Check(parentValue)
        && !PyObject_HasAttrString(parentValue, "__getitem__"))
    {
        PYUNLOCK(state);
        RP_THROW(ctx, "python: trying to access index %d of a %s (not subscriptable)", index, Py_TYPE(parentValue)->tp_name);
    }

    pValue = py_lookup(parentValue, key, index);

    if(!pValue)
    {
        rp_debug_printf(4,"not found\n");
        PYUNLOCK(state);
        duk_push_undefined(ctx);
        return;
    }
    rp_debug_printf_pyvar(4,x,pValue,"found %s\n", x);

    /* callables found here (e.g. dunder methods) must be callable from JS */
    if(PyCallable_Check(pValue))
        make_pyfunc(ctx, pValue);
    else
        make_pyval(ctx, pValue, _p_to_string, _p_to_value, NULL, NULL, NULL);

    // in order for finalizer to be run on this, it needs to be properly in the object (not by proxy).
    // so just store a ref to the val indexed by its pointer.  When object is destroyed
    // it will take the make_pyval val with it.
    duk_push_sprintf(ctx, "\xff%p", pValue);
    duk_dup(ctx, -2);
    duk_put_prop(ctx, idx);

    PYUNLOCK(state);
}


/* proxy get: cached callables, own wrapper props, python lookup, then inherited JS */
static duk_ret_t _proxyget(duk_context *ctx)
{
    int index = -1;
    const char *key;

    /* symbols are never python attributes */
    if(duk_is_symbol(ctx, 1))
    {
        duk_dup(ctx, 1);
        duk_get_prop(ctx, 0);
        return 1;
    }

    key = duk_get_string(ctx, 1);  //the property we are trying to retrieve

    // check if it is an array index
    if(!key)
    {
        index = duk_get_int_default(ctx, 1, -1);
        if(index == -1)
            return 0;
        key = duk_to_string(ctx, 1);
    }

    rp_debug_printf(4,"looking for %s in proxy get\n", key);
    if(index < 0)
    {
        if(duk_get_prop_string(ctx, 0, DUK_HIDDEN_SYMBOL("pcache")))
        {
            if(duk_get_prop_string(ctx, -1, key))
                return 1;
            duk_pop(ctx);
        }
        duk_pop(ctx);

        if(!strcmp(key, "toString") || !strcmp(key, "toValue") || !strcmp(key, "valueOf") ||
           !strcmp(key, "errMsg") || !strcmp(key, "callPyFunc"))
        {
            duk_get_prop_string(ctx, 0, key);
            return 1;
        }
    }

    /* a method wrapper holds its parent until resolved: resolve it first */
    if(duk_is_function(ctx, 0))
    {
        if(!is_child && must_fork)
        {
            duk_dup(ctx, 0);
            parent_fix_pval(ctx, -1);
            duk_pop(ctx);
        }
        else
            (void)get_pval(0,1);
    }

    get_pyval_and_push(ctx, 0, key, index);

    if(!duk_is_undefined(ctx, -1))
    {
        if(index < 0 && duk_is_function(ctx, -1))
        {
            if(!duk_get_prop_string(ctx, 0, DUK_HIDDEN_SYMBOL("pcache")))
            {
                duk_pop(ctx);
                duk_push_bare_object(ctx);
                duk_dup(ctx, -1);
                duk_put_prop_string(ctx, 0, DUK_HIDDEN_SYMBOL("pcache"));
            }
            duk_dup(ctx, -2);
            duk_put_prop_string(ctx, -2, key);
            duk_pop(ctx);
        }
        return 1;
    }

    if(index < 0)
    {
        duk_pop(ctx);
        duk_get_prop_string(ctx, 0, key);
    }
    return 1;
}

static duk_ret_t duk_make_proxy(duk_context *ctx)
{
    duk_push_object(ctx);

    //duk_push_c_function(ctx, ownkeys, 1);
    //duk_put_prop_string(ctx, -2, "ownKeys");


    duk_push_c_function(ctx, _proxyget, 2);
    duk_put_prop_string(ctx, -2, "get");
    //duk_push_c_function(ctx, del, 2);
    //duk_put_prop_string(ctx, -2, "deleteProperty");
    //duk_push_c_function(ctx, put, 4);
    //duk_put_prop_string(ctx, -2, "set");
    duk_push_proxy(ctx, 0);
    return 1;
}

static void make_proxy(duk_context *ctx)
{
    duk_push_c_function(ctx, duk_make_proxy, 1);
    duk_pull(ctx, -2);
    duk_new(ctx, 1);
}

/* wrap the function at -1 in a callable proxy (hidden props read through it) */
static void proxify_func(duk_context *ctx)
{
    duk_push_true(ctx);
    duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("isproxy"));
    make_proxy(ctx);
}

static void make_pyfunc(duk_context *ctx, PyObject *pFunc)
{
    duk_push_c_function(ctx, py_call, DUK_VARARGS);

    put_func_attributes(ctx, pFunc, NULL, NULL, NULL);

    /* pFunc is a new reference returned by the call.  A module-level
       function also referenced by its script survives an immediate decref,
       but a freshly constructed callable (class instance with __call__,
       bound method, functools.partial) has refcount 1 and would be freed
       while this wrapper and its method proxies still point at it
       (use-after-free, e.g. transformers tokenizers).  Own the reference
       and release it when the JS function object is collected. */
    duk_push_c_function(ctx, pvalue_finalizer, 1);
    duk_set_finalizer(ctx, -2);
    proxify_func(ctx);
}

static duk_ret_t _py_call(duk_context *ctx, int is_method)
{
    rp_debug_printf(4,"in py_call\n");
    PyObject *pModule=NULL, *pValue=NULL, *pArgs=NULL, *pFunc=NULL, *kwdict=NULL;
    duk_idx_t i, top;
    const char *err=NULL, *fname = NULL;
    PyGILState_STATE state;
    int thrno, haskw=0;
    if(is_method)
        fname=REQUIRE_STRING(ctx, 0, "module.call: first argument must be a String");
    else
    {
        // fill the spot so indexing is correct below
        duk_push_undefined(ctx);
        duk_insert(ctx, 0);
    }

    duk_push_current_function(ctx);

    // get our calling thread, make sure it matches importing thread
    if(!duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("thrno")))
        RP_THROW(ctx, "No Module Found");
    thrno=duk_get_int(ctx, -1);
    duk_pop(ctx);

    if(thrno != get_thread_num() )
        RP_THROW(ctx, "Cannot execute python function from a module imported in a different thread");

    if(!is_child && must_fork)
    {
        parent_fix_pval(ctx, -1);
        if(!duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("pref")))
            RP_THROW(ctx, "No Module Found");
        pModule = (PyObject *) duk_get_pointer(ctx, -1);
        duk_pop_2(ctx);
        rp_debug_printf(4,"in py_call, pmod=%p, ctx=%p, fname=%s\n", pModule, ctx, fname);

        char *err = parent_py_call(pModule, fname);

        if(err)
        {
            // RP_THROW with a free in the middle
            duk_push_error_object(ctx, DUK_ERR_SYNTAX_ERROR, "%s", err);
            free(err);
            (void) duk_throw(ctx);\
        }
        return 1;
    }

    duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("pvalue"));
    pModule = (PyObject *) duk_get_pointer(ctx, -1);
    if(pModule == NULL)
        RP_THROW(ctx, "No Module Found");
    duk_pop_2(ctx);

    state = PYLOCK;

    if(is_method)
        pFunc = PyObject_GetAttrString(pModule, fname);
    else
        pFunc = pModule;

    rp_debug_printf(4,"Got function/method, pmod=%p, ctx=%p\n", pFunc, ctx);

    if (!pFunc || !PyCallable_Check(pFunc))
    {
        rp_debug_printf(4,"ERROR in py_call, pmod=%p, ctx=%p\n", pFunc, ctx);
        err="error calling python function: %s";
        goto end;
    }

    // create the jsobj->pyobj map.  Used to detect and fix cyclical references in type_to_pytype
    start_jstopy(ctx);

    i=1;
    top=duk_get_top(ctx);

    while(i<top)
    {
        if( duk_is_object(ctx, i) && duk_has_prop_string(ctx, i, "pyArgs") )
        {
            PyObject *val=NULL;
            const char *key;

            duk_get_prop_string(ctx, i, "pyArgs");
            kwdict=PyDict_New();
            duk_enum(ctx,-1,0);
            while (duk_next(ctx,-1,1))
            {
                key = duk_rp_utf8_string(ctx, -2);
                if( duk_is_object(ctx,-1) &&
                    duk_has_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("pvalue"))
                )
                {
                    val=get_pval(-1,0);
                    // bug fix: incref borrowed ref from get_pval before PyDict_SetItemString steals it - 2026-02-27
                    Py_XINCREF(val);
                }
                else
                    val=type_to_pytype(ctx, -1);

                PyDict_SetItemString(kwdict, key, val);
                // bug fix: decref val after PyDict_SetItemString to prevent refcount leak - 2026-02-27
                Py_XDECREF(val);
                duk_pop_2(ctx);
            }
            duk_pop_2(ctx);//enum, pykeyword value

            haskw=1;
            duk_remove(ctx, i); // pykeyword object
            break;
        }
        i++;
    }

    i=1;
    top=duk_get_top(ctx);

    start_jstopy(ctx);
    pArgs = PyTuple_New((int)top-1);
    //iterate through parameters, starting with the second.

    while (i<top)
    {
        // check if this is a variable returned from this function, with hidden pyobject in it.
        if( duk_is_object(ctx,i) &&
            duk_has_prop_string(ctx, i, DUK_HIDDEN_SYMBOL("pvalue"))
        )
        {
            //duk_get_prop_string(ctx, i, DUK_HIDDEN_SYMBOL("pvalue"));
            //pValue=(PyObject *)duk_get_pointer(ctx, -1);
            pValue=get_pval(i,0);
            // pytuple_setitem steals reference.  We have to increase to keep it
            Py_XINCREF(pValue);
        }
        else
            pValue=type_to_pytype(ctx, i);

        if(pValue==NULL)
        {
            err="error setting pValue: %s";
            goto end;
        }

        PyTuple_SetItem(pArgs, (int)i-1, pValue);
        i++;
    }

    rp_py_enter();   /* see rp_cb_acquire */
    if(haskw)
        pValue = Py_TYPE(pFunc)->tp_call(pFunc, pArgs, kwdict);
    else
        pValue = PyObject_CallObject(pFunc, pArgs);
    rp_py_leave(1);

    if(!pValue) {
        err="error calling python function: %s";
        goto end;
    }

    PYUNLOCK(state);

    if(PyCallable_Check(pValue))
        make_pyfunc(ctx, pValue);
    else
        make_pyval(ctx, pValue, _p_to_string, _p_to_value, NULL, NULL, NULL);

    state=PYLOCK;

    end:  //if goto, we never unlocked

    // this callable pFunc was retrieved by key (fname) above in PyObject_GetAttrString
    // so we will let it go here too.
    if(is_method)
        RP_Py_XDECREF(pFunc);

    RP_Py_XDECREF(pArgs);
    // bug fix: decref kwdict to prevent leak of keyword args dict - 2026-02-27
    RP_Py_XDECREF(kwdict);
    if(err)
    {
        py_throw_fmt(err); //includes PYUNLOCK(state);
        // return
    }
    else if (PyErr_Occurred())
    {
        // well, we have something valid since pValue is not NULL.  And it might work.
        // example:
        //	   var pathlib = python.import('pathlib');
        //     var p = pathlib.Path("./");
        //   produces an error "'PosixPath' object has no attribute 'write_text'"
        //   but otherwise functions correctly.  So don't throw, but do log the error.
        // BTW: that example above no longer happens.  Seems that accessing any inherited members of a
        // class just once (as we do in put_attributes() above) lets python access all its inherited members.
        char buf[MAX_EXCEPTION_LENGTH];
        char *exc = get_exception(buf);
        duk_push_sprintf(ctx, "Non-fatal error occured while executing '%s': %s", fname, &exc[1]);
        duk_put_prop_string(ctx, -2, "errMsg");
    }
    else
    {
        duk_push_string(ctx, "");
        duk_put_prop_string(ctx, -2, "errMsg");
    }
    PYUNLOCK(state);
    return 1;
}

static duk_ret_t py_call_method(duk_context *ctx)
{
    return _py_call(ctx, 1);
}

static duk_ret_t py_call(duk_context *ctx)
{
    return _py_call(ctx, 0);
}

/* object must be at idx == -1 */
static void put_callPyFunc(duk_context *ctx, PyObject *pModule)
{
    duk_push_c_function(ctx, py_call_method, DUK_VARARGS);

    if(!is_child && must_fork)
        put_func_attributes(ctx, NULL, pModule, NULL, NULL);
    else
        put_func_attributes(ctx, pModule, NULL, NULL, NULL);

    // call is property of return object
    duk_put_prop_string(ctx, -2, "callPyFunc");
}


static duk_ret_t _import (duk_context * ctx, int type)
{
    // 0=import, 1=importString, 2=importFile
    const char *fnamesuff = (!type ? "" : (type==1?"String":"File"));
    const char *str = REQUIRE_UTF8(ctx, 0, "python.import%s: First argument must be a string", fnamesuff);
    PyObject *pModule;
    PyGILState_STATE state;
    const char *script=str, *modname=str;
    char *scriptname=RP_script;

    if(!python_is_init)
        rp_duk_python_init(ctx);

    // type 0 - modname and script(name) are the same
    // type 1 modname is optionally given as arg1, script is script
    if(type==1)
    {
        char *s;
        if(duk_is_string(ctx,1))
            modname=duk_rp_utf8_string(ctx,1);
        else
            modname="module_from_string";

        s=strrchr(RP_script, '/');
        if(!s)
            s=RP_script;

        scriptname = strcatdup(strdup(RP_script)," (imported from JavaScript String)");
    }
    else if(type==2)// script is file at arg0, modname is arg0
    {
        //read the file.  only filename is on the stack.
        scriptname=(char*)duk_rp_utf8_string(ctx, 0);
        duk_push_true(ctx);
        duk_rp_read_file(ctx);
        script=duk_rp_utf8_string(ctx, -1);
    }

    if(!is_child && must_fork)
    {
        char *obj_fnames=NULL, *funcstring=NULL;
        char *pscript = (char*)script;

        if(type)
        {
            // if filestring or string, prepend modname to string.
            pscript = strcatdup( strdup(modname), "\xff");
            pscript = strcatdup( pscript, (char*)scriptname);
            pscript = strcatdup( pscript, "\xff");
            pscript = strcatdup( pscript, (char*)script);
        }

        pModule = parent_import(ctx, pscript, type, &obj_fnames, &funcstring);

        if(type)
            free(pscript);

        if(!pModule)
        {
            RP_THROW(ctx,"error loading python module: %s", duk_get_string(ctx, -1) );
        }

        duk_push_object(ctx);

        free(obj_fnames);   /* lookups are lazy */
        // put toString, valueOf, etc
        put_func_attributes(ctx, NULL, pModule, NULL, funcstring);
        free(funcstring);

        // hidden pmod as property of object
        duk_push_pointer(ctx, (void*)pModule);
        duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("pref"));
    }
    else
    {
        state=PYLOCK;
        if(type)
        {
            // compile and execute string.
            PyObject *pCode = Py_CompileString(script, scriptname, Py_file_input);
            if(!pCode)
            {
                if(type==1)
                    py_throw_fmt("error compiling python string: %s");
                else
                    py_throw_fmt("error compiling python file: %s");
            }

            rp_py_enter();   /* see rp_cb_acquire */
            pModule = PyImport_ExecCodeModule(modname, pCode );
            rp_py_leave(1);
            RP_Py_XDECREF(pCode);
        }
        else
        {
            // import/execute module
            rp_py_enter();   /* see rp_cb_acquire */
            pModule = PyImport_ImportModule(script);
            rp_py_leave(1);
        }

        if(!pModule)
                py_throw_fmt("error loading python module: %s");

        duk_push_object(ctx);

        // put toString, valueOf, etc
        put_func_attributes(ctx, pModule, NULL, NULL , NULL);
        PYUNLOCK(state);

        // hidden pmod as property of object
//        duk_push_pointer(ctx, (void*)pModule);
//        duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("pvalue"));

    }

    put_callPyFunc(ctx, pModule);

    duk_push_int(ctx, get_thread_num() );
    duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("thrno"));

    // finalizer for object
    duk_push_c_function(ctx, pvalue_finalizer, 1);
    duk_set_finalizer(ctx, -2);
    make_proxy(ctx);

    if(type==1)
        free(scriptname);

    return 1;
}


static duk_ret_t RP_Pimport (duk_context * ctx)
{
    return _import(ctx, 0);
}

static duk_ret_t RP_PimportString (duk_context * ctx)
{
    return _import(ctx, 1);
}

static duk_ret_t RP_PimportFile (duk_context * ctx)
{
    return _import(ctx, 2);
}
void sigh(int sig)
{
    exit(0);
}


static duk_ret_t fork_helper(duk_context *ctx)
{
    PFI *finfo=&finfo_d;

    setproctitle("rampart py_helper");

    finfo->reader = REQUIRE_POSINT(ctx,0, "Error, this function is meant to be run upon forking only");
    finfo->writer = REQUIRE_POSINT(ctx,1, "Error, this function is meant to be run upon forking only");
    /* to help with debugging, get parent's thread num */
    is_child = REQUIRE_POSINT(ctx,2, "Error, this function is meant to be run upon forking only");

    // it _should_ always be > 0
    if(!is_child)
        is_child=4097;

    rp_debug_printf(4,"reader=%d, writer=%d\n", finfo->reader, finfo->writer);

    finfo->childpid=0;
    finfo->ctx=ctx;
    parent_pid=getppid();

    if(!rp_watch_pid(parent_pid,"rampart py_helper"))
        fprintf(stderr, "Start watcher for python helper failed\n");

    signal(SIGINT, SIG_DFL);
    signal(SIGTERM,sigh);

    do_fork_loop(finfo); // loop and never come back;

    return 0;
}

/* FreeBSD exit-time crash workaround.  See comment at the use site in
   the init function above for the rationale.  Definition is here
   because it needs <stdio.h> + <unistd.h>; declared `extern` at the
   use site so we don't need to drag those includes higher up. */
#if defined(__FreeBSD__)
#include <stdio.h>
#include <unistd.h>

/* Earlier attempt: install a SIGSEGV handler from this atexit, hoping
   to catch the .fini chain's libpython-call crash.  Didn't work --
   rampart-python.so itself is unloaded by the time the .fini chain
   crashes, so the handler address becomes a stale pointer and the
   signal dispatch double-faults.
   Current approach: just _exit(0) from the atexit hook.  atexit
   handlers run in LIFO order and BEFORE rtld_exit walks any library
   .fini's; by registering ours right after Py_Initialize we ensure
   ours runs first.  _exit(0) skips every subsequent atexit, every
   library .fini, and exits cleanly.  Anything that would have been
   cleaned up by the bypassed handlers (curl_global_cleanup,
   OPENSSL_cleanup, etc.) is at this point process-exit cleanup
   that the kernel reclaims anyway, so the bypass is safe. */
static void rp_py_exit_hook(void)
{
    fflush(stdout);
    fflush(stderr);
    _exit(0);
}

void rp_py_register_exit_segv_workaround(void)
{
    atexit(rp_py_exit_hook);
}
#endif

/* **************************************************
   Initialize module
   ************************************************** */
duk_ret_t duk_open_module(duk_context *ctx)
{
    /* duk_open_module runs again for every thread that require()s this
       module.  Init the lock only once: re-running pthread_mutex_init on a
       mutex another thread may hold resets it and lets two threads race
       into Py_Initialize (segfault). */
    static int isinit=0;

    if(!isinit)
    {
        rp_rpy_lock = RP_MINIT(&rpy_lock);
        isinit=1;
    }

    duk_push_object(ctx);

    duk_push_c_function(ctx, RP_PimportString, 2);
    duk_put_prop_string(ctx, -2, "importString");

    duk_push_c_function(ctx, RP_Pimport, 1);
    duk_put_prop_string(ctx, -2, "import");

    duk_push_c_function(ctx, RP_PimportFile, 1);
    duk_put_prop_string(ctx, -2, "importFile");

    //duk_push_c_function(ctx, RP_Pfinalize, 1);
    //duk_set_finalizer(ctx, -2);

    /* used when forking/execing */
    duk_push_string(ctx, "__helper");
    duk_push_c_function(ctx, fork_helper, 3);
    duk_def_prop(ctx, -3, DUK_DEFPROP_CLEAR_WEC|DUK_DEFPROP_HAVE_VALUE);
  return 1;
}
