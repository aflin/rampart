/* sys/file.h -- Windows stand-in; see rp_compat.h.  MIT license.
   flock() is advisory, as on POSIX: it locks one byte far past the end of
   the file with LockFileEx, so reads and writes by others are unaffected. */
#ifndef RPC_SYS_FILE_H
#define RPC_SYS_FILE_H
#include "rp_compat.h"

#define LOCK_SH 1
#define LOCK_EX 2
#define LOCK_NB 4
#define LOCK_UN 8
#endif
