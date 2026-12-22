# Native Windows build, with llvm-mingw (clang, UCRT) -- no MSYS2/Cygwin.
#
# Included by the top-level CMakeLists.txt when building for WIN32 (and not
# Cygwin/MSYS, which keep the regular build).  It builds the rampart
# executable here and the modules in modules.cmake (not all of them yet --
# see there).  From a shell with llvm-mingw, CMake and Ninja on PATH:
#
#   cmake -S . -B build-win -G Ninja
#   cmake --build build-win
#   cmake --install build-win      (elevated: %ProgramFiles%\rampart, and its
#                                   bin on PATH -- see install.cmake)
#
# POSIX calls go through the compatibility layer in src/compat/win (see
# src/compat/win/include/rp_compat.h), which is force-included into every
# rampart C file.  Vendored third-party code (libevent, libdeflate,
# SimSIMD, upa) builds natively without it.

message("###### NATIVE WINDOWS BUILD ######")

if(NOT CMAKE_C_COMPILER_ID MATCHES "Clang")
    message(FATAL_ERROR "The native Windows build expects llvm-mingw's clang "
                        "(-DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++)")
endif()

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Build type" FORCE)
endif()
if(CMAKE_INSTALL_PREFIX_INITIALIZED_TO_DEFAULT)
    # %ProgramFiles%\\rampart (ProgramW6432: the 64-bit one, whatever runs cmake)
    set(_rp_pf "$ENV{ProgramW6432}")
    if(NOT _rp_pf)
        set(_rp_pf "$ENV{ProgramFiles}")
    endif()
    if(NOT _rp_pf)
        set(_rp_pf "C:/Program Files")
    endif()
    file(TO_CMAKE_PATH "${_rp_pf}" _rp_pf)
    set(CMAKE_INSTALL_PREFIX "${_rp_pf}/rampart" CACHE PATH "" FORCE)
endif()
message("install = ${CMAKE_INSTALL_PREFIX}")

# Link the toolchain's runtime (libc++, libunwind, winpthreads) into every
# image; none of it is shipped as a DLL.  rampart.exe has to start with
# nothing beside it (a bundle is one file), and a module has to load without
# the toolchain's DLLs being findable.  Modules get the pthread API from
# rampart.exe, not from a copy of their own: see rampart-pthread.def below.
add_link_options(-static)
# No link time in the PE header or debug directory, so that rebuilding
# unchanged sources gives identical files (mkrp publishes only what changed).
add_link_options(-Wl,--no-insert-timestamp)

set(RP_SRC        ${CMAKE_SOURCE_DIR}/src)
set(RP_EXTERN     ${CMAKE_SOURCE_DIR}/extern)
set(RP_COMPAT_INC ${RP_SRC}/compat/win/include)

# clang accepts -include joined to its argument, which keeps this a single
# option that a generator expression can scope to C.
set(RP_COMPAT_C_FLAGS
    "$<$<COMPILE_LANGUAGE:C>:-include${RP_COMPAT_INC}/rp_compat.h>")

# ---------------------------------------------------------------------------
# the compatibility layer itself

# rp_compat_flags: what code needs to compile against the layer (include
# path, force-include).  Modules use only this: they call the copy of the
# layer inside rampart.exe, so that its state (sockets, the stdio slots,
# child processes) is shared.
add_library(rp_compat_flags INTERFACE)
target_include_directories(rp_compat_flags INTERFACE ${RP_COMPAT_INC})
target_compile_options(rp_compat_flags INTERFACE ${RP_COMPAT_C_FLAGS})

add_library(rp_compat STATIC ${RP_SRC}/compat/win/compat.c)
target_compile_options(rp_compat PRIVATE -Wall -Wextra)
target_link_libraries(rp_compat PUBLIC rp_compat_flags pthread ws2_32 bcrypt crypt32 iphlpapi)

# its tests: cmake --build build-win --target rp_compat_test, then run
# build-win\rp_compat_test.exe (it writes scratch files in the current directory)
add_executable(rp_compat_test EXCLUDE_FROM_ALL ${RP_SRC}/compat/win/test/compat_test.c)
target_link_libraries(rp_compat_test rp_compat)

# ---------------------------------------------------------------------------
# OpenSSL (built with its own Configure/make; see openssl.cmake)

include(${CMAKE_CURRENT_LIST_DIR}/openssl.cmake)

# ---------------------------------------------------------------------------
# libevent: static, native Windows backend, with libevent_openssl for the
# server and net modules

set(_rp_saved_c_flags "${CMAKE_C_FLAGS}")
if(SILENCE_VENDORED_WARNINGS)
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -w")
endif()
set(EVENT__LIBRARY_TYPE      STATIC CACHE STRING "" FORCE)
set(EVENT__DISABLE_OPENSSL   OFF CACHE BOOL "" FORCE)
set(EVENT__DISABLE_MBEDTLS   ON CACHE BOOL "" FORCE)
set(EVENT__DISABLE_TESTS     ON CACHE BOOL "" FORCE)
set(EVENT__DISABLE_REGRESS   ON CACHE BOOL "" FORCE)
set(EVENT__DISABLE_SAMPLES   ON CACHE BOOL "" FORCE)
set(EVENT__DISABLE_BENCHMARK ON CACHE BOOL "" FORCE)
add_subdirectory(${RP_EXTERN}/libevent ${CMAKE_BINARY_DIR}/extern/libevent)

# ---------------------------------------------------------------------------
# libdeflate: plain C, linked whole into rampart.exe for the modules

file(GLOB RP_LIBDEFLATE_SRCS
    ${RP_EXTERN}/libdeflate/lib/*.c
    ${RP_EXTERN}/libdeflate/lib/x86/*.c)
add_library(rp_deflate STATIC ${RP_LIBDEFLATE_SRCS})
target_include_directories(rp_deflate PUBLIC ${RP_EXTERN}/libdeflate)

# ---------------------------------------------------------------------------
# upa: WHATWG URL parser (C++17)

add_subdirectory(${RP_EXTERN}/upa ${CMAKE_BINARY_DIR}/extern/upa EXCLUDE_FROM_ALL)
set(CMAKE_C_FLAGS "${_rp_saved_c_flags}")

# ---------------------------------------------------------------------------
# tree-sitter's runtime and JavaScript grammar, and utf8proc: portable C,
# built without the compat layer (tree-sitter calls members named `read').
# rampart's own transpiler.c and minify.c are in the rampart target.

add_library(rp_treesitter STATIC
    ${RP_EXTERN}/tree-sitter/tree-sitter-javascript/src/parser.c
    ${RP_EXTERN}/tree-sitter/tree-sitter-javascript/src/scanner.c
    ${RP_EXTERN}/tree-sitter/lib/src/lib.c)
target_include_directories(rp_treesitter PRIVATE
    ${RP_EXTERN}/tree-sitter/lib/include
    ${RP_EXTERN}/tree-sitter/lib/src
    ${RP_EXTERN}/tree-sitter
    ${RP_SRC}/include)

add_library(rp_utf8proc STATIC ${RP_EXTERN}/utf8proc/utf8proc.c)
target_compile_definitions(rp_utf8proc PUBLIC UTF8PROC_STATIC)

# ---------------------------------------------------------------------------
# rp_vecdist: SimSIMD distance kernels (see extern/texis/texisapi/CMakeLists.txt).
# clang compiles every kernel family; the CPU is checked at run time.

add_library(rp_vecdist STATIC
    ${RP_EXTERN}/SimSIMD/c/lib.c
    ${RP_SRC}/duktape/globals/vector-distance.c)
target_include_directories(rp_vecdist PUBLIC ${RP_EXTERN}/SimSIMD/include)
target_compile_definitions(rp_vecdist PRIVATE
    SIMSIMD_DYNAMIC_DISPATCH=1
    SIMSIMD_TARGET_HASWELL=1 SIMSIMD_TARGET_SKYLAKE=1 SIMSIMD_TARGET_ICE=1
    SIMSIMD_TARGET_GENOA=1 SIMSIMD_TARGET_SAPPHIRE=1 SIMSIMD_TARGET_TURIN=1)
target_compile_options(rp_vecdist PRIVATE -Wno-unused-function -Wno-unknown-pragmas)

# ---------------------------------------------------------------------------
# texis configuration headers (txcoreconfig.h, sizes.h), for npmp.c.  The
# checks see the compat layer, since npmp.c is compiled with it.

set(TEXIS_SOURCE_DIR ${RP_EXTERN}/texis)
set(TEXIS_BINARY_DIR ${CMAKE_BINARY_DIR}/extern/texis)
file(MAKE_DIRECTORY ${TEXIS_BINARY_DIR})
set(CMAKE_REQUIRED_FLAGS "-I${RP_COMPAT_INC} -include${RP_COMPAT_INC}/rp_compat.h")
# Checks that link a program cannot see the compat layer's functions (it is
# not built yet at configure time); preset those it provides:
set(HAVE_GETPWUID_5 1 CACHE INTERNAL "getpwuid_r, 5 arguments (compat layer)")
# (texisapi includes txconfig.cmake again, in its own scope, and that pass
# writes txcoreconfig.h.  If this pass wrote it too -- with other text, as its
# variables differ -- the header changed twice per configure and everything
# that includes it was recompiled after every configure)
set(TX_CONFIG_SKIP_HEADER ON)
include(${TEXIS_SOURCE_DIR}/texisapi/txconfig.cmake)
unset(TX_CONFIG_SKIP_HEADER)
# txconfig.cmake normally runs in texisapi's own directory scope; included
# here, its check settings would leak into every later check (oniguruma's
# size checks then failed, which made its hash keys 32-bit -- a crash)
unset(CMAKE_REQUIRED_FLAGS)
unset(CMAKE_REQUIRED_DEFINITIONS)
unset(CMAKE_REQUIRED_LIBRARIES)
unset(CMAKE_EXTRA_INCLUDE_FILES)
# sizes measures types (pid_t among them) as rampart and texis see them
target_link_libraries(sizes rp_compat)
# version.h, for sizes.c -- on this target only: texis/include also has
# headers (zconf.h, url.h, ...) that would shadow zlib's and curl's
target_include_directories(sizes PRIVATE ${TEXIS_SOURCE_DIR}/include)

# ---------------------------------------------------------------------------
# rampart_timestamp.h

string(TIMESTAMP RP_TIMESTAMP UTC)
set(RP_BUILD_PLATFORM "Windows ${CMAKE_SYSTEM_VERSION} ${CMAKE_SYSTEM_PROCESSOR} (llvm-mingw clang ${CMAKE_C_COMPILER_VERSION})")
# A build made for distribution carries its platform name in front, as
# "NAME; description": `rampart --install' and the packaging scripts take
# the part before the semicolon (windows-x86_64) as the directory its
# packages are published under, and refuse a build without one.  As on the
# other platforms (/usr/local/rampart-build there) the name comes from a
# marker file on the build machine, here %ProgramData%\rampart-build, or
# from -DRP_BUILD_NAME=<name>.  Read at configure time.
set(RP_BUILD_NAME "" CACHE STRING "Distribution platform name (overrides %ProgramData%\\rampart-build)")
set(RP_BUILD_NAME_USED "${RP_BUILD_NAME}")
if(NOT RP_BUILD_NAME_USED AND DEFINED ENV{ProgramData})
    file(TO_CMAKE_PATH "$ENV{ProgramData}/rampart-build" _rp_marker)
    if(EXISTS "${_rp_marker}")
        file(READ "${_rp_marker}" RP_BUILD_NAME_USED)
        string(REGEX REPLACE ";.*" "" RP_BUILD_NAME_USED "${RP_BUILD_NAME_USED}")
        string(STRIP "${RP_BUILD_NAME_USED}" RP_BUILD_NAME_USED)
    endif()
endif()
if(RP_BUILD_NAME_USED)
    set(RP_BUILD_PLATFORM "${RP_BUILD_NAME_USED}; ${RP_BUILD_PLATFORM}")
endif()
file(WRITE ${CMAKE_BINARY_DIR}/include/rampart_timestamp.h
"#ifndef TIMESTAMP_H
#define TIMESTAMP_H

#define RAMPART_VERSION_TIMESTAMP \"${RP_TIMESTAMP}\"

#define RAMPART_BUILD_PLATFORM \"${RP_BUILD_PLATFORM}\"

#define RAMPART_BUILD_CC \"${CMAKE_C_COMPILER}\"

#endif // TIMESTAMP_H
")

# ---------------------------------------------------------------------------
# rampart.exe -- same sources as the rampart target in src/CMakeLists.txt

add_executable(rampart
    ${RP_EXTERN}/tree-sitter/transpiler.c
    ${RP_EXTERN}/tree-sitter/minify.c
    ${RP_SRC}/duktape/register.c
    ${RP_SRC}/duktape/core/duktape.c
    ${RP_SRC}/duktape/core/module.c
    ${RP_EXTERN}/texis/texisapi/npmp.c
    ${RP_SRC}/duktape/globals/rampart-utils.c
    ${RP_SRC}/duktape/globals/rampart-url.cpp
    ${RP_SRC}/duktape/globals/colorspace.c
    ${RP_SRC}/duktape/globals/jcolor.c
    ${RP_SRC}/duktape/globals/rampart-event.c
    ${RP_SRC}/duktape/globals/rampart-import.c
    ${RP_SRC}/duktape/globals/rampart-thread.c
    ${RP_SRC}/duktape/globals/rampart-vector.c
    ${RP_SRC}/duktape/globals/rp_tz.c
    ${RP_SRC}/duktape/globals/csv_parser.c
    ${RP_SRC}/duktape/globals/hash_random/cityhash.c
    ${RP_SRC}/duktape/globals/hash_random/fast_random.c
    ${RP_SRC}/duktape/globals/hash_random/murmurhash.c
    ${RP_SRC}/duktape/globals/hash_random/hyperloglog.c
    ${RP_SRC}/linenoise.c
    ${RP_SRC}/whereami.c
    ${RP_SRC}/setproctitle.c
    ${RP_SRC}/version.c
    ${RP_SRC}/cmdline.c
    ${RP_SRC}/rp_zip.c
    ${RP_SRC}/rp_bundle_win.c
    ${CMAKE_CURRENT_LIST_DIR}/rampart.rc       # manifest: UTF-8, long paths
)
add_dependencies(rampart sizes)

# the same definitions and include path as in src/CMakeLists.txt; the
# modules use them too (cmake/windows/modules.cmake)
set(RP_DEFINITIONS
    RP_USING_DUKTAPE
    DUK_RP_ALL
    _XOPEN_SOURCE
    _GNU_SOURCE
    _LARGEFILE_SOURCE
    _LARGEFILE64_SOURCE
    _FILE_OFFSET_BITS=64
    RP_INST_PATH="${CMAKE_INSTALL_PREFIX}/"
)
set(RP_INCLUDE_DIRS
    ${RP_COMPAT_INC}
    ${RP_SRC}/include
    ${TEXIS_BINARY_DIR}
    ${RP_EXTERN}/texis/include
    ${CMAKE_BINARY_DIR}/extern/libevent/include
    ${RP_EXTERN}/libevent/include
    ${CMAKE_BINARY_DIR}/include
    ${RP_SRC}/duktape/globals/hash_random
    ${RP_EXTERN}/tree-sitter/lib/include
    ${RP_EXTERN}/tree-sitter/lib/src
    ${RP_EXTERN}/tree-sitter
    ${RP_EXTERN}/SimSIMD/include
    ${RP_EXTERN}/upa/include
)

target_compile_definitions(rampart PRIVATE ${RP_DEFINITIONS})
target_compile_options(rampart PRIVATE -Wall)
set_source_files_properties(${RP_SRC}/duktape/globals/rampart-vector.c
    PROPERTIES COMPILE_OPTIONS "-O3;-Wno-unused-function;-Wno-unknown-pragmas;-DSIMSIMD_DYNAMIC_DISPATCH=1")
target_include_directories(rampart PRIVATE ${RP_INCLUDE_DIRS})

# Modules (DLLs) resolve rampart's API, libdeflate and rp_vecdist from the
# executable, as the .so modules do on POSIX: export everything and write
# an import library (librampart.dll.a) for them to link against.
set_target_properties(rampart PROPERTIES
    ENABLE_EXPORTS ON
    LINKER_LANGUAGE CXX)
target_link_options(rampart PRIVATE -Wl,--export-all-symbols)

# One copy of winpthreads for the whole process.  Its state (the thread
# table, keys, once-flags) lives in whichever image it is linked into, so a
# module with a copy of its own would not know the threads rampart made.
# Modules therefore take the pthread API from rampart.exe, like the rest of
# rampart's API.  The linker's automatic export leaves out symbols that come
# from the toolchain's own libraries, so they are named here: everything
# libwinpthread-1.dll exports, read from its import library.
get_filename_component(_rp_cc_dir0 ${CMAKE_C_COMPILER} DIRECTORY)
find_program(RP_LLVM_NM NAMES llvm-nm nm HINTS ${_rp_cc_dir0} REQUIRED)
find_file(RP_WINPTHREAD_IMPLIB libwinpthread.dll.a
    HINTS ${_rp_cc_dir0}/../x86_64-w64-mingw32/lib ${_rp_cc_dir0}/../lib REQUIRED)
execute_process(COMMAND ${RP_LLVM_NM} --extern-only ${RP_WINPTHREAD_IMPLIB}
    OUTPUT_VARIABLE _rp_pth_nm ERROR_QUIET)
string(REGEX MATCHALL "__imp_[A-Za-z0-9_]+" _rp_pth_syms "${_rp_pth_nm}")
list(REMOVE_DUPLICATES _rp_pth_syms)
list(SORT _rp_pth_syms)
set(_rp_pth_def "EXPORTS\n")
foreach(_s ${_rp_pth_syms})
    string(REGEX REPLACE "^__imp_" "" _s "${_s}")
    string(APPEND _rp_pth_def "    ${_s}\n")
endforeach()
list(LENGTH _rp_pth_syms _rp_pth_n)
if(_rp_pth_n LESS 50)
    message(FATAL_ERROR "could not read the winpthreads API from ${RP_WINPTHREAD_IMPLIB}")
endif()
file(GENERATE OUTPUT ${CMAKE_BINARY_DIR}/rampart-pthread.def CONTENT "${_rp_pth_def}")
target_sources(rampart PRIVATE ${CMAKE_BINARY_DIR}/rampart-pthread.def)
target_link_libraries(rampart PRIVATE
    -Wl,--whole-archive rp_deflate rp_vecdist rp_compat -Wl,--no-whole-archive
    rp_treesitter
    rp_utf8proc
    upa_url
    event_extra_static
    event_core_static
    pthread
    ws2_32 iphlpapi bcrypt advapi32 shell32
)

# The one runtime DLL still shipped: libomp (see below).  libc++, libunwind
# and winpthreads are linked in.
get_filename_component(_rp_cc_dir ${CMAKE_C_COMPILER} DIRECTORY)
set(RP_RUNTIME_DLLS)
# (and libomp, OpenMP for FAISS in rampart-sql, from the target's bin/)
foreach(_dll libomp.dll)
    foreach(_d ${_rp_cc_dir} ${_rp_cc_dir}/../x86_64-w64-mingw32/bin)
        if(EXISTS ${_d}/${_dll})
            get_filename_component(_p ${_d}/${_dll} ABSOLUTE)
            list(APPEND RP_RUNTIME_DLLS ${_p})
            break()
        endif()
    endforeach()
endforeach()
if(RP_RUNTIME_DLLS)
    add_custom_command(TARGET rampart POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different ${RP_RUNTIME_DLLS} $<TARGET_FILE_DIR:rampart>)
endif()

# ---------------------------------------------------------------------------
# the modules

include(${CMAKE_CURRENT_LIST_DIR}/modules.cmake)

# ---------------------------------------------------------------------------
# cmake --install

include(${CMAKE_CURRENT_LIST_DIR}/install.cmake)
