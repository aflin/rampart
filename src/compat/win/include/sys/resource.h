/* sys/resource.h -- Windows stand-in; see rp_compat.h.  MIT license.
   RLIMIT_NOFILE maps to the CRT's stdio limit (_getmaxstdio, at most 8192).
   Other limits report RLIM_INFINITY and accept any value. */
#ifndef RPC_SYS_RESOURCE_H
#define RPC_SYS_RESOURCE_H
#include "rp_compat.h"

#define RLIM_INFINITY  (~(rlim_t)0)
#define RLIMIT_CPU     0
#define RLIMIT_FSIZE   1
#define RLIMIT_DATA    2
#define RLIMIT_STACK   3
#define RLIMIT_CORE    4
#define RLIMIT_RSS     5
#define RLIMIT_NPROC   6
#define RLIMIT_NOFILE  7
#define RLIMIT_MEMLOCK 8
#define RLIMIT_AS      9

#define RUSAGE_SELF     0
#define RUSAGE_CHILDREN (-1)
#define RUSAGE_THREAD   1

#define PRIO_PROCESS 0
#define PRIO_PGRP    1
#define PRIO_USER    2

struct rlimit {
    rlim_t rlim_cur;
    rlim_t rlim_max;
};

struct rusage {
    struct timeval ru_utime;
    struct timeval ru_stime;
    long ru_maxrss;     /* kilobytes */
    long ru_ixrss, ru_idrss, ru_isrss;
    long ru_minflt, ru_majflt, ru_nswap;
    long ru_inblock, ru_oublock;
    long ru_msgsnd, ru_msgrcv, ru_nsignals;
    long ru_nvcsw, ru_nivcsw;
};

#ifdef __cplusplus
extern "C" {
#endif
int rpc_getrlimit(int resource, struct rlimit *rl);
int rpc_setrlimit(int resource, const struct rlimit *rl);
int rpc_getrusage(int who, struct rusage *ru);
int rpc_getpriority(int which, id_t who);
int rpc_setpriority(int which, id_t who, int prio);
#ifdef __cplusplus
}
#endif

#define getrlimit   rpc_getrlimit
#define setrlimit   rpc_setrlimit
#define getrusage   rpc_getrusage
#define getpriority rpc_getpriority
#define setpriority rpc_setpriority
#endif
