/* sys/sem.h -- Windows stand-in; see rp_compat.h and sys/ipc.h.
   MIT license.  Declarations only: no System V semaphores on Windows. */
#ifndef RPC_SYS_SEM_H
#define RPC_SYS_SEM_H
#include <sys/ipc.h>

struct sembuf {
    unsigned short sem_num;
    short          sem_op;
    short          sem_flg;
};
#define SEM_UNDO 0x1000
#define GETVAL   12
#define SETVAL   16
#endif
