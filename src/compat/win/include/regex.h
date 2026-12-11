/* regex.h -- Windows stand-in; see rp_compat.h.  MIT license.
   POSIX regcomp()/regexec() come from the vendored oniguruma's POSIX API
   (BSD-2-Clause; extern/oniguruma/src/onigposix.h), linked statically.
   Code including this needs extern/oniguruma/src on its include path and
   the `onig' library (cmake/windows/modules.cmake sets both up). */
#ifndef RPC_REGEX_H
#define RPC_REGEX_H
#include "rp_compat.h"
#ifndef ONIG_STATIC
#define ONIG_STATIC
#endif
#include <onigposix.h>
#endif
