/* langinfo.h -- Windows stand-in; see rp_compat.h.  MIT license.
   Returns the C/POSIX locale's values; CODESET is "UTF-8" because compat
   treats all narrow strings as UTF-8. */
#ifndef RPC_LANGINFO_H
#define RPC_LANGINFO_H
#include "rp_compat.h"

typedef int nl_item;

#define CODESET    0
#define D_T_FMT    1
#define D_FMT      2
#define T_FMT      3
#define T_FMT_AMPM 4
#define AM_STR     5
#define PM_STR     6
#define RADIXCHAR  7
#define THOUSEP    8
#define YESEXPR    9
#define NOEXPR     10

#ifdef __cplusplus
extern "C" {
#endif
char *rpc_nl_langinfo(nl_item item);
#ifdef __cplusplus
}
#endif

#define nl_langinfo rpc_nl_langinfo
#endif
