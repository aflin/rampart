/* rp_compat_cxx.h -- force-included into the few C++ sources that need the
 * compat layer (src/compat/win) on native Windows.
 *
 * rp_compat.h maps POSIX names (remove, write, close, ...) to its own
 * functions with macros, which would also rewrite the C++ library's own
 * uses of those names (std::remove, basic_ostream::write, ...).  So the C++
 * library headers come first; their include guards keep later #includes of
 * them from seeing the macros.
 *
 * RP_CXX_TEXIS_VIEW: texis's view of the platform instead of plain compat
 * (cmake/windows/texis/rp_texis_posix.h), for C++ that includes its headers.
 */
#ifndef RP_COMPAT_CXX_H
#define RP_COMPAT_CXX_H

/* Before the C++ headers below: they reach mingw's <sys/stat.h> and
   <sys/types.h>, which fix the size of struct stat and off_t on first
   inclusion.  The compat layer is built with 64-bit file offsets, and
   rpc_stat() fills that larger struct stat; a 32-bit one here would be
   overrun (rp_compat.h sets this too, but only C sources see it first). */
#ifndef _FILE_OFFSET_BITS
#define _FILE_OFFSET_BITS 64
#endif

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cfloat>
#include <climits>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <exception>
#include <fstream>
#include <functional>
#include <iostream>
#include <istream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <ostream>
#include <random>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

/* RP_CXX_FAISS: FAISS's headers too, before the macros -- its classes have
   members named read and write */
#ifdef RP_CXX_FAISS
#include <faiss/IndexIVFPQ.h>
#include <faiss/IndexFlat.h>
#include <faiss/Clustering.h>
#include <faiss/invlists/OnDiskInvertedLists.h>
#include <faiss/impl/io.h>
#include <faiss/impl/FaissException.h>
#endif

#ifdef RP_CXX_TEXIS_VIEW
#include "rp_texis_posix.h"
#else
#include "rp_compat.h"
#endif

/* RP_CXX_MMAP_ONLY: the compat layer only for mmap/munmap/fstat and the
   like; its POSIX I/O macros (read, write, open, ...) undone, for code that
   defines members of those names */
#ifdef RP_CXX_MMAP_ONLY
#undef open
#undef read
#undef write
#undef close
#undef dup
#undef dup2
#undef remove
#undef rename
#undef access
#undef unlink
#undef truncate
#endif

/* RP_CXX_NO_RW: only read and write undone (members of those names are
   called); ::read/::write then are the C runtime's, which serve the C
   runtime fds that the compat open() returns for files */
#ifdef RP_CXX_NO_RW
#undef read
#undef write
#endif

/* std::fopen(...) and the like become std::rpc_fopen(...) under the macros
   that remain: make those names valid there too */
namespace std {
    using ::rpc_fopen;
    using ::rpc_fclose;
    using ::rpc_fflush;
}

#endif
