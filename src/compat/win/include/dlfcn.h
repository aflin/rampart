/* dlfcn.h -- Windows stand-in; see rp_compat.h.  MIT license.
   dlopen(NULL) returns the executable; dlsym(RTLD_DEFAULT, ...) searches
   the executable and then every loaded module.  Symbols are found in the
   executable only if it was linked with its symbols exported. */
#ifndef RPC_DLFCN_H
#define RPC_DLFCN_H
#include "rp_compat.h"

#define RTLD_LAZY     0x001
#define RTLD_NOW      0x002
#define RTLD_NOLOAD   0x004
#define RTLD_GLOBAL   0x100
#define RTLD_LOCAL    0x000
#define RTLD_NODELETE 0x1000
#define RTLD_DEFAULT  ((void *)0)
#define RTLD_NEXT     ((void *)-1)

typedef struct {
    const char *dli_fname;
    void       *dli_fbase;
    const char *dli_sname;
    void       *dli_saddr;
} Dl_info;

#ifdef __cplusplus
extern "C" {
#endif
void *rpc_dlopen(const char *file, int mode);
void *rpc_dlsym(void *handle, const char *name);
int   rpc_dlclose(void *handle);
char *rpc_dlerror(void);
int   rpc_dladdr(const void *addr, Dl_info *info);
#ifdef __cplusplus
}
#endif

#define dlopen  rpc_dlopen
#define dlsym   rpc_dlsym
#define dlclose rpc_dlclose
#define dlerror rpc_dlerror
#define dladdr  rpc_dladdr
#endif
