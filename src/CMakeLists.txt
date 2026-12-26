set(CMAKE_BUILD_TYPE Debug)
include(CheckCSourceCompiles)

# for robotstxt on macos
set(CMAKE_CXX_STANDARD 14)
set(CMAKE_C_STANDARD 99)

# Install prefix is set in top-level CMakeLists.txt
message("install = ${CMAKE_INSTALL_PREFIX}")

execute_process (
    COMMAND bash -c "which gmake"
    OUTPUT_VARIABLE MAKE
    OUTPUT_STRIP_TRAILING_WHITESPACE
)

if (MAKE STREQUAL "")
execute_process (
        COMMAND bash -c "which make"
        OUTPUT_VARIABLE MAKE
        OUTPUT_STRIP_TRAILING_WHITESPACE
)
message("gmake NOT FOUND, using ${MAKE}")
else()
message("make = ${MAKE}")
endif()



set(LIBEVENT_TARGET_DIR ${CMAKE_BINARY_DIR}/extern/libevent)
set(OPENSSL_TARGET_DIR ${CMAKE_BINARY_DIR}/extern/openssl)
set(ONIGURUMA_TARGET_DIR ${CMAKE_BINARY_DIR}/extern/oniguruma)
set(CURL_TARGET_DIR ${CMAKE_BINARY_DIR}/extern/curl)
set(LIBEVHTP_TARGET_DIR ${CMAKE_BINARY_DIR}/extern/libevhtp_ws)

add_definitions(
    -DRP_USING_DUKTAPE
    -DDUK_RP_ALL              # enable all rampart contributions in the duktape fork
    -D_XOPEN_SOURCE
    -D_GNU_SOURCE
    -D_LARGEFILE_SOURCE
    -D_LARGEFILE64_SOURCE
    -D_FILE_OFFSET_BITS=64
    -DRP_INST_PATH="${CMAKE_INSTALL_PREFIX}/"
)

add_compile_options(-Wall -g -O2)

# RP_SANITIZE is handled once at the root CMakeLists.txt (folded into
# CMAKE_*_FLAGS before any add_subdirectory), so it now covers the entire
# in-tree build — src/ and the vendored deps — not just this directory.
# Don't re-add -fsanitize=address here or it would be passed twice.

#https://stackoverflow.com/questions/24292898/compile-date-and-time-using-cmake
make_directory(${CMAKE_BINARY_DIR}/include)
# rampart.versionDate: when version.h last changed, not the build time, so
# that rebuilding unchanged sources gives an identical binary (mkrp publishes
# only components whose bytes changed).
FILE (WRITE ${CMAKE_BINARY_DIR}/include/timestamp.cmake "FILE(TIMESTAMP \"${CMAKE_CURRENT_SOURCE_DIR}/include/version.h\" TIMEZ \"%Y-%m-%dT%H:%M:%SZ\" UTC)\n")
# Read /usr/local/rampart-build at *build* time (not configure time) so that
# editing the marker file and re-running `make` updates rampart.buildPlatform
# without needing a full `cmake .` re-configure.  Bracket-arg syntax [[ ... ]]
# embeds the block verbatim (no ${} expansion at configure time).
FILE (APPEND ${CMAKE_BINARY_DIR}/include/timestamp.cmake [[
if(EXISTS "/usr/local/rampart-build")
    file(READ "/usr/local/rampart-build" BUILD_PLATFORM)
    string(STRIP "${BUILD_PLATFORM}" BUILD_PLATFORM)
else()
    execute_process(COMMAND uname -a
        OUTPUT_VARIABLE BUILD_PLATFORM
        OUTPUT_STRIP_TRAILING_WHITESPACE)
endif()
]])
FILE (APPEND ${CMAKE_BINARY_DIR}/include/timestamp.cmake "FILE(WRITE ${CMAKE_BINARY_DIR}/include/rampart_timestamp.h \"#ifndef TIMESTAMP_H\\n\")\n")
FILE (APPEND ${CMAKE_BINARY_DIR}/include/timestamp.cmake "FILE(APPEND ${CMAKE_BINARY_DIR}/include/rampart_timestamp.h \"#define TIMESTAMP_H\\n\\n\")\n")
FILE (APPEND ${CMAKE_BINARY_DIR}/include/timestamp.cmake "FILE(APPEND ${CMAKE_BINARY_DIR}/include/rampart_timestamp.h \"#define RAMPART_VERSION_TIMESTAMP \\\"\${TIMEZ}\\\"\\n\\n\")\n")
# \${BUILD_PLATFORM} (escaped $) so the placeholder lands literally in the
# generated timestamp.cmake; it expands at build time from the file(READ) above.
FILE (APPEND ${CMAKE_BINARY_DIR}/include/timestamp.cmake "FILE(APPEND ${CMAKE_BINARY_DIR}/include/rampart_timestamp.h \"#define RAMPART_BUILD_PLATFORM \\\"\${BUILD_PLATFORM}\\\"\\n\\n\")\n")
if(DEFINED BUILD_CC_PATH_OVERRIDE)
    set(BUILD_CC_PATH "${BUILD_CC_PATH_OVERRIDE}")
elseif(CYGWIN)
    execute_process(
        COMMAND cygpath -m "${CMAKE_C_COMPILER}"
        OUTPUT_VARIABLE BUILD_CC_PATH
        OUTPUT_STRIP_TRAILING_WHITESPACE
    )
elseif(APPLE AND EXISTS "/usr/bin/cc")
    # Use the Apple shim which automatically sets the SDK sysroot
    set(BUILD_CC_PATH "/usr/bin/cc")
elseif(CMAKE_C_COMPILER MATCHES "^/opt/rh/")
    # Software-Collections toolchains (gcc-toolset/devtoolset) only exist
    # inside the RHEL-family build container (the manylinux "oven"); bake
    # the standard path instead so distributed binaries record a compiler
    # that can exist on the machines they run on.
    set(BUILD_CC_PATH "/usr/bin/cc")
else()
    set(BUILD_CC_PATH "${CMAKE_C_COMPILER}")
endif()
FILE (APPEND ${CMAKE_BINARY_DIR}/include/timestamp.cmake "FILE(APPEND ${CMAKE_BINARY_DIR}/include/rampart_timestamp.h \"#define RAMPART_BUILD_CC \\\"${BUILD_CC_PATH}\\\"\\n\\n\")\n")
FILE (APPEND ${CMAKE_BINARY_DIR}/include/timestamp.cmake "FILE(APPEND ${CMAKE_BINARY_DIR}/include/rampart_timestamp.h \"#endif // TIMESTAMP_H\\n\")\n")
ADD_CUSTOM_TARGET (
    timestamp
    COMMAND ${CMAKE_COMMAND} -P ${CMAKE_BINARY_DIR}/include/timestamp.cmake
    ADD_DEPENDENCIES ${CMAKE_BINARY_DIR}/include/timestamp.cmake
)


add_executable(rampart
    ${PROJECT_SOURCE_DIR}/extern/utf8proc/utf8proc.c
    ${PROJECT_SOURCE_DIR}/extern/tree-sitter/transpiler.c
    ${PROJECT_SOURCE_DIR}/extern/tree-sitter/minify.c
    ${PROJECT_SOURCE_DIR}/extern/tree-sitter/tree-sitter-javascript/src/parser.c
    ${PROJECT_SOURCE_DIR}/extern/tree-sitter/tree-sitter-javascript/src/scanner.c
    ${PROJECT_SOURCE_DIR}/extern/tree-sitter/lib/src/lib.c
    duktape/register.c
    duktape/core/duktape.c
    duktape/core/module.c
    ${PROJECT_SOURCE_DIR}/extern/texis/texisapi/npmp.c
    duktape/globals/rampart-utils.c
    duktape/globals/rampart-url.cpp
    # Ported into duktape fork (src-input/duk_rp_*.c) — see DUK_RP_USE_* flags.
    # Files left in tree for reference; not compiled.
    #duktape/globals/rampart-buffer.c
    #duktape/globals/rampart-textencoding.c
    #duktape/globals/rampart-console.c
    #duktape/globals/rampart-promise.c
    duktape/globals/colorspace.c
    duktape/globals/jcolor.c
    duktape/globals/rampart-event.c
    #duktape/globals/rampart-map.c
    duktape/globals/rampart-import.c
    duktape/globals/rampart-thread.c
    # SimSIMD/c/lib.c + vector-distance.c are NOT compiled here: they build
    # once into the rp_vecdist static library (extern/texis/texisapi/
    # CMakeLists.txt), which this target links below.  Compiling them here
    # as well put a second copy of rp_vector_distance/rp_runtime_caps in
    # rampart-sql.so -- an ODR violation, with the executable's copy
    # silently winning for both images via ELF interposition.
    duktape/globals/rampart-vector.c
    duktape/globals/rp_tz.c
    duktape/globals/csv_parser.c
    duktape/globals/hash_random/cityhash.c
    duktape/globals/hash_random/fast_random.c
    duktape/globals/hash_random/murmurhash.c
    duktape/globals/hash_random/hyperloglog.c
    linenoise.c
    whereami.c
    setproctitle.c
    version.c
    cmdline.c
    rp_zip.c
)

set_target_properties(rampart PROPERTIES
  ENABLE_EXPORTS 1
)

# I'm guessing given simsimd's nature, many of these warnings are unavoidable.  Let's silence them:
set(SIMSIMD_WARN "-Wno-unused-function -Wno-unknown-pragmas -Wno-unused-variable -Wno-unused-but-set-variable")

string(ASCII 27 ESC)
set(GREEN "${ESC}[32m")
set(RESET "${ESC}[0m")

# simsimd flag layout (see also extern/texis/texisapi/CMakeLists.txt for the
# duplicate detection block — keep them in sync):
#
#   SIMSIMD_FLAGS:           always includes -DSIMSIMD_DYNAMIC_DISPATCH=1, plus
#                            -DSIMSIMD_TARGET_X=0 for any kernel family the
#                            compiler can't build.  Applied to both lib.c and
#                            its consumers, so consumers don't try to inline a
#                            dispatcher referring to symbols lib.c didn't emit.
#   SIMSIMD_ENABLE_TARGETS:  -DSIMSIMD_TARGET_X=1 for each kernel family that
#                            CMake's compile-tests verified is buildable.  The
#                            kernel BODIES are scoped by the headers' per-
#                            function `#pragma GCC target("avx2,...")` blocks,
#                            so we deliberately do NOT pass -mavx2 etc. as
#                            baseline flags.  Applied only to lib.c.
#
# Why this matters: with -mavx2 baseline, the compiler may emit AVX
# instructions in lib.c's wrapper code (capabilities probe, dispatch
# scaffolding) that lives outside any pragma block.  That code would then
# crash on a deployed CPU lacking AVX.  Letting the pragmas do the scoping
# keeps the wrappers compiled for plain x86_64 — safe to invoke on any CPU
# at runtime, with the per-target kernels still emitting AVX inside their
# pragma blocks.
set(SIMSIMD_FLAGS "-DSIMSIMD_DYNAMIC_DISPATCH=1")
set(SIMSIMD_ENABLE_TARGETS "")
set(SIMSIMD_DISABLE_TARGETS "")

# RP_SIMSIMD_APPROXIMATE_SCALAR=1 opts back into upstream's approximate
# Quake-style fast-invsqrt for the serial fallback (faster but ~1.75e-3
# relative error).  Default off → libc's exact 1/sqrt (see lib.c).
if(RP_SIMSIMD_APPROXIMATE_SCALAR)
    set(SIMSIMD_FLAGS "${SIMSIMD_FLAGS} -DRP_SIMSIMD_APPROXIMATE_SCALAR=1")
    message("-- ${GREEN}SimSIMD scalar fallback: approximate (faster, ~1.75e-3 err)${RESET}")
else()
    message("-- ${GREEN}SimSIMD scalar fallback: libc exact (default)${RESET}")
endif()


if(CMAKE_C_COMPILER_ID STREQUAL "GNU" AND CMAKE_C_COMPILER_VERSION VERSION_LESS "4.9")
    message(STATUS "GCC ${CMAKE_C_COMPILER_VERSION} too old, disabling all SIMD targets")
    set(SIMSIMD_DISABLE_TARGETS
      "-DSIMSIMD_TARGET_HASWELL=0 -DSIMSIMD_TARGET_SKYLAKE=0 -DSIMSIMD_TARGET_ICE=0 -DSIMSIMD_TARGET_GENOA=0 -DSIMSIMD_TARGET_SAPPHIRE=0 -DSIMSIMD_TARGET_TURIN=0")
    set(SIMSIMD_FLAGS "${SIMSIMD_FLAGS} ${SIMSIMD_DISABLE_TARGETS}")
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "(i686|i386)")
  message(STATUS "32 bit system, disabling all SIMD targets")
  set(SIMSIMD_DISABLE_TARGETS
    "-DSIMSIMD_TARGET_HASWELL=0 -DSIMSIMD_TARGET_SKYLAKE=0 -DSIMSIMD_TARGET_ICE=0 -DSIMSIMD_TARGET_GENOA=0 -DSIMSIMD_TARGET_SAPPHIRE=0 -DSIMSIMD_TARGET_TURIN=0")
  set(SIMSIMD_FLAGS "${SIMSIMD_FLAGS} ${SIMSIMD_DISABLE_TARGETS}")
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "(x86_64|AMD64|i686|i386)")
    message(WARNING "Testing x86_64 instruction set support...")

    # Test Haswell (AVX2, FMA, F16C).  The compile-test still passes -m
    # flags because the test program isn't pragma-scoped — it just verifies
    # the compiler can produce these intrinsics at all.  Once verified, we
    # rely on simsimd's per-kernel pragma blocks at actual build time.
    set(CMAKE_REQUIRED_FLAGS "-mavx2 -mfma -mf16c")
    check_c_source_compiles("
        #include <immintrin.h>
        int main() {
            __m256 a = _mm256_setzero_ps();
            __m256d b = _mm256_setzero_pd();
            __m128 c = _mm_setzero_ps();
            __m256d d = _mm256_cvtps_pd(c);
            __m256 e = _mm256_fmadd_ps(a, a, a);
            __m128i f = _mm_setzero_si128();
            __m256 g = _mm256_cvtph_ps(f);
            __m128i h = _mm_lddqu_si128((__m128i const *)&f);
          __m256 result = _mm256_cvtph_ps(h);
            return 0;
        }
    " HAVE_HASWELL)

    if(HAVE_HASWELL)
        message("-- ${GREEN}Haswell (AVX2)${RESET}")
        set(SIMSIMD_ENABLE_TARGETS "${SIMSIMD_ENABLE_TARGETS} -DSIMSIMD_TARGET_HASWELL=1")
    else()
        message(WARNING "Haswell - disabling all SIMD")
        set(SIMSIMD_DISABLE_TARGETS "-DSIMSIMD_TARGET_HASWELL=0 -DSIMSIMD_TARGET_SKYLAKE=0 -DSIMSIMD_TARGET_ICE=0 -DSIMSIMD_TARGET_GENOA=0 -DSIMSIMD_TARGET_SAPPHIRE=0 -DSIMSIMD_TARGET_TURIN=0")
    endif()

    if(HAVE_HASWELL AND NOT CMAKE_CXX_COMPILER_ID STREQUAL "AppleClang")
        # Test Skylake (AVX512F, AVX512DQ, AVX512BW, AVX512VL)
        set(CMAKE_REQUIRED_FLAGS "-mavx2 -mfma -mf16c -mavx512f -mavx512dq -mavx512bw -mavx512vl")
        check_c_source_compiles("
            #include <immintrin.h>
            int main() {
                __m512 a = _mm512_setzero_ps();
                __m512 b = _mm512_fmadd_ps(a, a, a);

                // Test _mm512_loadu_epi8 which is used in SIMSIMD binary.h
                unsigned char data[64] = {0};
                __m512i vec = _mm512_loadu_epi8(data);

                // Test other common operations
                __m512i ivec = _mm512_setzero_si512();
                __mmask64 mask = _mm512_cmpneq_epi8_mask(vec, ivec);

                return 0;
            }
        " HAVE_SKYLAKE)

        if(NOT HAVE_SKYLAKE)
            message(WARNING "Skylake (AVX512) - disabling Skylake/Ice/Genoa/Sapphire/Turin")
            set(SIMSIMD_DISABLE_TARGETS "${SIMSIMD_DISABLE_TARGETS} -DSIMSIMD_TARGET_SKYLAKE=0 -DSIMSIMD_TARGET_ICE=0 -DSIMSIMD_TARGET_GENOA=0 -DSIMSIMD_TARGET_SAPPHIRE=0 -DSIMSIMD_TARGET_TURIN=0")
        else()
            set(SIMSIMD_ENABLE_TARGETS "${SIMSIMD_ENABLE_TARGETS} -DSIMSIMD_TARGET_SKYLAKE=1")
            message("-- ${GREEN}Skylake (AVX512)${RESET}")
        endif()
    else()
        set(SIMSIMD_DISABLE_TARGETS "-DSIMSIMD_TARGET_SKYLAKE=0 -DSIMSIMD_TARGET_ICE=0 -DSIMSIMD_TARGET_GENOA=0 -DSIMSIMD_TARGET_SAPPHIRE=0 -DSIMSIMD_TARGET_TURIN=0")
    endif()

    if(HAVE_HASWELL AND HAVE_SKYLAKE)
        # Test Ice Lake (AVX512VNNI, AVX512VBMI2, AVX512BITALG)
        set(CMAKE_REQUIRED_FLAGS "-mavx2 -mfma -mf16c -mavx512f -mavx512dq -mavx512bw -mavx512vl -mavx512vnni -mavx512vbmi2 -mavx512bitalg -mavx512vp2intersect")
        check_c_source_compiles("
            #include <immintrin.h>
            int main() {
                __m512i a = _mm512_setzero_si512();
                __m512i b = _mm512_dpbusd_epi32(a, a, a);
                return 0;
            }
        " HAVE_ICE)

        if(NOT HAVE_ICE)
            message(WARNING "Ice Lake - disabling Ice/Genoa/Sapphire/Turin")
            set(SIMSIMD_DISABLE_TARGETS "${SIMSIMD_DISABLE_TARGETS} -DSIMSIMD_TARGET_ICE=0 -DSIMSIMD_TARGET_GENOA=0 -DSIMSIMD_TARGET_SAPPHIRE=0 -DSIMSIMD_TARGET_TURIN=0")
        else()
            set(SIMSIMD_ENABLE_TARGETS "${SIMSIMD_ENABLE_TARGETS} -DSIMSIMD_TARGET_ICE=1")
            message("-- ${GREEN}Ice Lake${RESET}")
        endif()
    endif()

    if(HAVE_HASWELL AND HAVE_SKYLAKE AND HAVE_ICE)
        # Test Sapphire Rapids (VP2INTERSECT)
        set(CMAKE_REQUIRED_FLAGS "-mavx2 -mfma -mf16c -mavx512f -mavx512dq -mavx512bw -mavx512vl -mavx512vnni -mavx512vbmi2 -mavx512bitalg -mavx512vp2intersect -mavx512fp16")
        set(CMAKE_REQUIRED_FLAGS
             "-mavx2 -mfma -mf16c -mavx512f -mavx512dq -mavx512bw -mavx512vl -mavx512vnni -mavx512vbmi2 -mavx512bitalg -mavx512vp2intersect -mavx512fp16")
        check_c_source_compiles("
            #include <immintrin.h>
            int main() {
                // VP2INTERSECT
                __m512i a = _mm512_setzero_si512();
                __mmask16 m1, m2;
                _mm512_2intersect_epi32(a, a, &m1, &m2);

                // FP16
                __m512h h = _mm512_setzero_ph();
                __m512h h2 = _mm512_fmadd_ph(h, h, h);

                return 0;
            }
        " HAVE_SAPPHIRE)

        if(NOT HAVE_SAPPHIRE)
            message(WARNING "Sapphire Rapids - disabling Sapphire")
            set(SIMSIMD_DISABLE_TARGETS "${SIMSIMD_DISABLE_TARGETS} -DSIMSIMD_TARGET_SAPPHIRE=0")
        else()
            set(SIMSIMD_ENABLE_TARGETS "${SIMSIMD_ENABLE_TARGETS} -DSIMSIMD_TARGET_SAPPHIRE=1")
            message("-- ${GREEN}Sapphire Rapids${RESET}")
        endif()

        # Test Turin/Genoa (AVX512BF16)
        set(CMAKE_REQUIRED_FLAGS "-mavx512bf16")
        check_c_source_compiles("
            #include <immintrin.h>
            int main() {
                __m512bh a = (__m512bh)_mm512_setzero_si512();
                __m512 b = _mm512_dpbf16_ps(_mm512_setzero_ps(), a, a);
                return 0;
            }
        " HAVE_BF16)

        if(NOT HAVE_BF16)
            message(WARNING "BF16 - disabling Turin/Genoa")
            set(SIMSIMD_DISABLE_TARGETS "${SIMSIMD_DISABLE_TARGETS} -DSIMSIMD_TARGET_TURIN=0 -DSIMSIMD_TARGET_GENOA=0")
        else()
            set(SIMSIMD_ENABLE_TARGETS "${SIMSIMD_ENABLE_TARGETS} -DSIMSIMD_TARGET_GENOA=1 -DSIMSIMD_TARGET_TURIN=1")
            message("-- ${GREEN}BF16 (Turin/Genoa)${RESET}")
        endif()
    endif()
endif()

set(SIMSIMD_FLAGS "${SIMSIMD_FLAGS} ${SIMSIMD_DISABLE_TARGETS}")
message("-- ${GREEN}Consumer flags: ${SIMSIMD_FLAGS}${RESET}")
message("-- ${GREEN}lib.c enable flags: ${SIMSIMD_ENABLE_TARGETS}${RESET}")

# lib.c: enables for built kernels + dispatcher define + disables.  No -m
# flags so the wrapper functions outside the pragma blocks stay plain
# x86_64.  The kernel bodies still emit AVX inside their `#pragma GCC
# target(...)` blocks.
# Consumers: SIMSIMD_DYNAMIC_DISPATCH=1 routes simsimd_capabilities and
# simsimd_find_kernel_punned through lib.c's runtime dispatcher rather than
# inlining a serial-only fallback.  This is what makes vector.distance() and
# vecdist() actually use AVX kernels at runtime when the host CPU has them.

set_source_files_properties(
  ${CMAKE_SOURCE_DIR}/src/duktape/globals/rampart-vector.c
  PROPERTIES
    COMPILE_FLAGS "-O3 ${SIMSIMD_WARN} ${SIMSIMD_FLAGS}"
)



add_dependencies(rampart texisapi timestamp)

if (CMAKE_CXX_COMPILER_ID STREQUAL "AppleClang")

target_link_libraries(rampart LINK_PUBLIC
    -Wl,-all_load
    ${LIBEVENT_TARGET_DIR}/lib/libevent_core.a
    ${LIBEVENT_TARGET_DIR}/lib/libevent_pthreads.a
    ${LIBEVENT_TARGET_DIR}/lib/libevent_extra.a
    m dl pthread
)

elseif (CMAKE_SYSTEM_NAME STREQUAL "FreeBSD")

# FreeBSD: link libutil STATICALLY.
#
# forkpty() lives in libutil (see rampart-utils.c), but FreeBSD bumps
# the base libutil soname across major releases -- 14 ships
# libutil.so.9, 15 ships a newer one.  A dynamically linked 14 build
# therefore dies at exec on a FreeBSD 15 host with:
#
#   ld-elf.so.1: Shared object "libutil.so.9" not found
#
# and since install-testing.sh routes every FreeBSD >= 14 to the
# FreeBSD-14 bundle, that hits every 15 user.  Pulling in the archive
# drops the soname dependency so one FreeBSD build serves 14 and 15.
# libutil is BSD-licensed base code, so there is no static-linking
# licence concern here (unlike libstdc++/libgcc, which must stay
# dynamic).
target_link_libraries(rampart LINK_PUBLIC
    -Wl,--whole-archive
    ${LIBEVENT_TARGET_DIR}/lib/libevent_core.a
    ${LIBEVENT_TARGET_DIR}/lib/libevent_pthreads.a
    ${LIBEVENT_TARGET_DIR}/lib/libevent_extra.a
    -Wl,--no-whole-archive
    m dl pthread
    -Wl,--whole-archive /usr/lib/libutil.a -Wl,--no-whole-archive
)

else()

target_link_libraries(rampart LINK_PUBLIC
    -Wl,--whole-archive
    ${LIBEVENT_TARGET_DIR}/lib/libevent_core.a
    ${LIBEVENT_TARGET_DIR}/lib/libevent_pthreads.a
    ${LIBEVENT_TARGET_DIR}/lib/libevent_extra.a
    -Wl,--no-whole-archive
    m dl pthread util
)

endif()

add_dependencies(rampart timestamp)

target_include_directories(rampart PRIVATE
    ${PROJECT_SOURCE_DIR}/extern/tree-sitter/lib/include/
    ${PROJECT_SOURCE_DIR}/extern/tree-sitter/lib/src/
    ${PROJECT_SOURCE_DIR}/extern/tree-sitter/
    ${PROJECT_SOURCE_DIR}/extern/SimSIMD/include
)

include_directories(
    ${PROJECT_SOURCE_DIR}/src/include
    ${PROJECT_BINARY_DIR}/extern/texis/texisapi
    ${PROJECT_BINARY_DIR}/extern/texis
    ${PROJECT_SOURCE_DIR}/extern/texis/include
    ${LIBEVENT_TARGET_DIR}/include
    ${PROJECT_SOURCE_DIR}/extern/libevent/include
    ${PROJECT_BINARY_DIR}/extern/texis/contrib/jansson-2.12/include/
    ${PROJECT_BINARY_DIR}/include/
    ${PROJECT_SOURCE_DIR}/src/duktape/globals/hash_random/
)
########### ADD MODULES HERE ###############

## allow linked rampart-crypto.so to be loaded from rampart-server.so in the same dir
SET(CMAKE_SKIP_BUILD_RPATH FALSE)
SET(CMAKE_BUILD_WITH_INSTALL_RPATH TRUE)
SET(CMAKE_INSTALL_RPATH "")
#SET(CMAKE_INSTALL_RPATH "./;${CMAKE_INSTALL_PREFIX}/modules/")

###ROBOTS###
add_library(rampart-robots SHARED
   duktape/modules/robot-wrapper.cc
   duktape/modules/rampart-robots.c
)

target_link_libraries(rampart-robots

    ${PROJECT_BINARY_DIR}/extern/robotstxt/librobots.a
    ${PROJECT_BINARY_DIR}/extern/texis/thirdparty/abseil-cpp/absl/strings/libabsl_strings.a
    ${PROJECT_BINARY_DIR}/extern/texis/thirdparty/abseil-cpp/absl/base/libabsl_base.a
    ${PROJECT_BINARY_DIR}/extern/texis/thirdparty/abseil-cpp/absl/base/libabsl_spinlock_wait.a
#    ${PROJECT_BINARY_DIR}/extern/texis/thirdparty/abseil-cpp/absl/strings/libabsl_string_view.a
    pthread
    ${PROJECT_BINARY_DIR}/extern/texis/thirdparty/abseil-cpp/absl/strings/libabsl_strings_internal.a
    ${PROJECT_BINARY_DIR}/extern/texis/thirdparty/abseil-cpp/absl/numeric/libabsl_int128.a
    ${PROJECT_BINARY_DIR}/extern/texis/thirdparty/abseil-cpp/absl/base/libabsl_throw_delegate.a
    ${PROJECT_BINARY_DIR}/extern/texis/thirdparty/abseil-cpp/absl/base/libabsl_raw_logging_internal.a
    ${PROJECT_BINARY_DIR}/extern/texis/thirdparty/abseil-cpp/absl/base/libabsl_log_severity.a
)

target_include_directories(rampart-robots PRIVATE
     ${PROJECT_SOURCE_DIR}/extern/robotstxt/
     ${PROJECT_SOURCE_DIR}/src/duktape/core
     ${PROJECT_SOURCE_DIR}/src
     ${PROJECT_SOURCE_DIR}/extern/texis/thirdparty/abseil-cpp/
)

set_target_properties(rampart-robots PROPERTIES LINKER_LANGUAGE CXX )

add_dependencies(rampart-robots robots robots-static robots-main)


###ALMANAC###
add_library(rampart-almanac SHARED
    duktape/modules/rampart-almanac.c
    duktape/modules/almanac.c
    duktape/modules/astronomy.c
)

###CMARK###
add_library(rampart-cmark SHARED
    duktape/modules/rampart-cmark.c
)
target_link_libraries(rampart-cmark
    ${PROJECT_BINARY_DIR}/extern/cmark-gfm/extensions/libcmark-gfm-extensions.a
    ${PROJECT_BINARY_DIR}/extern/cmark-gfm/src/libcmark-gfm.a
)

###INTL###
# rampart-intl.so — Intl runtime backed by vendored ICU4C 76.1.
# Static-links libicui18n.a + libicuuc.a + libicudata.a so the
# module is self-contained. Big .so (~35MB with data) but no
# runtime dep on system libicu.
add_library(rampart-intl SHARED
    duktape/modules/rampart-intl.c
)
add_dependencies(rampart-intl icu4c)
target_include_directories(rampart-intl PRIVATE
    ${ICU_INCLUDE_DIR}
)
target_link_libraries(rampart-intl
    icu_i18n icu_uc icu_data
)
# ICU itself is C++; link the C++ runtime.
set_target_properties(rampart-intl PROPERTIES
    LINKER_LANGUAGE CXX
)

###WHATWG###
add_library(rampart-whatwg SHARED
    duktape/modules/rampart-whatwg.c
    # rampart-blob.c ported into duktape fork (DUK_RP_USE_BLOB).
    # Blob is auto-installed at heap-create; no longer needs to be a
    # rampart-whatwg.so source.
    #duktape/globals/rampart-blob.c
)
# zlib (libz.so.1) — dynamically linked.  Provides the streaming
# (de)flate state machine used by WHATWG CompressionStream /
# DecompressionStream.  Available by default on Linux/macOS/FreeBSD;
# rampart-sql.so already depends on it.  libdeflate (vendored, in
# rampart core) stays for the one-shot path; zlib is only for streams.
target_link_libraries(rampart-whatwg PRIVATE z)

###NODESHIM###
add_library(rampart-nodeshim SHARED
    duktape/modules/rampart-nodeshim.c
)
target_include_directories(rampart-cmark PRIVATE
    ${PROJECT_SOURCE_DIR}/extern/cmark-gfm/src/
    ${PROJECT_BINARY_DIR}/extern/cmark-gfm/src/
    ${PROJECT_SOURCE_DIR}/extern/cmark-gfm/extensions/
    ${PROJECT_BINARY_DIR}/extern/cmark-gfm/extensions/
)
target_compile_definitions(rampart-cmark PRIVATE CMARK_GFM_STATIC_DEFINE CMARK_GFM_EXTENSIONS_STATIC_DEFINE)
add_dependencies(rampart-cmark libcmark-gfm_static libcmark-gfm-extensions_static)

###HTML###
add_library(rampart-html SHARED
    duktape/modules/rampart-html.c
)
target_link_libraries(rampart-html
    ${PROJECT_BINARY_DIR}/extern/tidy-html5/libtidys.a
)
target_include_directories(rampart-html PRIVATE
    ${PROJECT_SOURCE_DIR}/extern/tidy-html5/include/
    ${PROJECT_SOURCE_DIR}/extern/tidy-html5/src/
)
add_dependencies(rampart-html tidy)

###TOTEXT###
add_library(rampart-totext SHARED
    duktape/modules/rampart-totext.c
)
# libdeflate is linked into the main rampart executable; rampart-totext.so
# resolves libdeflate symbols from the rampart process at dlopen time.
target_include_directories(rampart-totext PRIVATE
    ${PROJECT_BINARY_DIR}/extern/libdeflate/
)
add_dependencies(rampart-totext libdeflate)

# libetpan's MIME/IMF parser subset, for .eml and mbox.  Static and
# PIC, so it links straight into the .so; rp_charconv.c inside it calls
# rp_charset_to_utf8(), which like libdeflate is resolved from the rampart
# process at dlopen time.
target_link_libraries(rampart-totext LINK_PUBLIC etpan_mime)

###LMDB###

add_library(rampart-lmdb SHARED
 duktape/modules/rampart-lmdb.c
)
target_link_libraries(rampart-lmdb
    ${PROJECT_BINARY_DIR}/extern/lmdb/liblmdb.a
)

###AUTH###

add_library(rampart-auth SHARED
 duktape/modules/rampart-auth.c
)

if(CYGWIN)
    # Cygwin/MSYS pthreads lack robust mutex support
    set(LMDB_XCFLAGS "-fPIC -DMDB_USE_ROBUST=0 ${CMAKE_C_FLAGS}")
else()
    set(LMDB_XCFLAGS "-fPIC ${CMAKE_C_FLAGS}")
endif()

add_custom_command(
    OUTPUT ${PROJECT_BINARY_DIR}/extern/lmdb/liblmdb.a
    # literal $(MAKE) (not ${MAKE}) so the sub-make inherits the parent
    # jobserver — avoids "jobserver unavailable: using -j1" and serial builds
    COMMAND $(MAKE) "XCFLAGS=${LMDB_XCFLAGS}"
    WORKING_DIRECTORY ${PROJECT_BINARY_DIR}/extern/lmdb/
)

add_custom_target(liblmdb
    DEPENDS ${PROJECT_BINARY_DIR}/extern/lmdb/liblmdb.a
)

add_custom_command(
    OUTPUT ${PROJECT_BINARY_DIR}/extern/lmdb/
    COMMAND cp -a ${PROJECT_SOURCE_DIR}/extern/lmdb ${PROJECT_BINARY_DIR}/extern/
)

add_custom_target(lmdb_dir
    DEPENDS ${PROJECT_BINARY_DIR}/extern/lmdb/
)

add_dependencies(liblmdb lmdb_dir)
add_dependencies(rampart-lmdb liblmdb)

###SQL###
add_library(rampart-sql SHARED
 duktape/modules/rampart-sql.c
)

# FAISS_IVFPQ_LINK: vendored FAISS subset linked with --whole-archive so
# that .o files defining only weak C++ typeinfo (e.g. FaissException.cpp.o
# emitting `_ZTIN5faiss14FaissExceptionE`) are pulled into rampart-sql.so.
# Without --whole-archive the linker drops those .o's and the .so fails
# to load with "undefined symbol".  See vec-ivfpq-integration-plan.md
# §1 (build/visibility decisions).
#
# RP_NO_FAISS is set on 32-bit ARM (see extern/extern.cmake) — FAISS
# isn't built there, so the link-line drops faiss_ivfpq entirely.
if (RP_NO_FAISS)
    set(FAISS_IVFPQ_LINK)
    set(FAISS_IVFPQ_LIB)
elseif (APPLE)
    set(FAISS_IVFPQ_LINK -Wl,-force_load,$<TARGET_FILE:faiss_ivfpq>)
    set(FAISS_IVFPQ_LIB faiss_ivfpq)
else()
    set(FAISS_IVFPQ_LINK -Wl,--whole-archive $<TARGET_FILE:faiss_ivfpq> -Wl,--no-whole-archive)
    set(FAISS_IVFPQ_LIB faiss_ivfpq)
endif()

if (CMAKE_CXX_COMPILER_ID STREQUAL "AppleClang")

    target_link_libraries(rampart-sql
        ${PROJECT_BINARY_DIR}/extern/texis/texisapi/libtexisapi.a
        ${FAISS_IVFPQ_LINK}
        ${FAISS_IVFPQ_LIB}          # transitive deps: openblas, openmp, threads
        z
        re2
        pthread
        m
        ${PROJECT_BINARY_DIR}/extern/texis/jansson-2.12/src/jansson-2.12-build/lib/libjansson.a
    )

elseif(CMAKE_SYSTEM_NAME STREQUAL "FreeBSD")

    # FreeBSD bundle build.  Mirrors the Linux branch below: do NOT add
    # `${FAISS_IVFPQ_LIB}` as a target dep, which would propagate
    # libopenblas.so.0 (port openblas) and libgfortran.so.5 / libquadmath.so.0
    # (port gcc14, transitive) into rampart-sql.so's DT_NEEDED — breaking
    # vanilla FreeBSD installs where the openblas package isn't installed.
    # libomp.so is FreeBSD base (LLVM is the system toolchain) so it stays
    # in DT_NEEDED naturally and needs no special handling.
    #
    # See vec_blas_probe.h for the runtime dlopen strategy that recovers
    # the BLAS chain on first IVFPQ use.
    target_link_libraries(rampart-sql
        ${PROJECT_BINARY_DIR}/extern/texis/texisapi/libtexisapi.a
        ${FAISS_IVFPQ_LINK}
        z
        re2
        pthread
        m
        kvm
        omp                         # FreeBSD base /usr/lib/libomp.so —
                                    # always present, link explicitly
                                    # (we dropped ${FAISS_IVFPQ_LIB} so
                                    # the OpenMP::OpenMP_CXX target's
                                    # PUBLIC interface no longer drags it).
        ${PROJECT_BINARY_DIR}/extern/texis/jansson-2.12/src/jansson-2.12-build/lib/libjansson.a
    )

    # ${FAISS_IVFPQ_LINK} is a file-path reference; explicit build-order
    # dep so faiss_ivfpq.a exists before rampart-sql links.
    if(NOT RP_NO_FAISS)
        add_dependencies(rampart-sql faiss_ivfpq)
    endif()

else()

    # Linux bundle build.  We do NOT add `${FAISS_IVFPQ_LIB}` as a target
    # dependency here: that would propagate faiss_ivfpq's PUBLIC link
    # interface (libopenblas.so.0, libgomp.so.1, libgfortran.so.5,
    # libquadmath.so.0 — see extern/faiss/CMakeLists.txt) into rampart-sql.so's
    # DT_NEEDED, which would break on a vanilla Debian/Ubuntu install where
    # those libraries aren't `Priority: required`.
    #
    # Instead, link the .a file directly via ${FAISS_IVFPQ_LINK} (which is
    # `-Wl,--whole-archive <file> -Wl,--no-whole-archive`).  The BLAS / OpenMP
    # / Fortran symbol references inside the .a remain unresolved at link
    # time; the runtime loader leaves them unresolved when rampart-sql.so
    # is dlopen'd (default behavior for shared objects).  On first IVFPQ
    # touch, vec_blas_probe() in texisapi dlopens libopenblas+libgomp+
    # libgfortran with RTLD_GLOBAL, after which lazy binding resolves the
    # references.  On a vanilla install the probe fails fast with a clear
    # "install libopenblas..." SQL error; HNSW (usearch) never touches
    # the probe and works without the libs.
    target_link_libraries(rampart-sql LINK_PUBLIC
        ${PROJECT_BINARY_DIR}/extern/texis/texisapi/libtexisapi.a
        ${FAISS_IVFPQ_LINK}
        z
        re2
        pthread
        m
        rt
        dl                          # vec_blas_probe needs libdl
        ${PROJECT_BINARY_DIR}/extern/texis/jansson-2.12/src/jansson-2.12-build/lib/libjansson.a
    )

    # ${FAISS_IVFPQ_LINK} is a file-path reference, not a target dep, so
    # we still need an explicit build-order dep to ensure faiss_ivfpq.a
    # exists before rampart-sql links.
    if(NOT RP_NO_FAISS)
        add_dependencies(rampart-sql faiss_ivfpq)
    endif()

    # CMake 3.16 (Buster Pi) doesn't propagate OpenMP / BLAS /
    # LAPACK from faiss_ivfpq's INTERFACE_LINK_LIBRARIES through to
    # rampart-sql via the static-archive chain (faiss_ivfpq ->
    # texisapi -> rampart-sql), so the link drops -lgomp / -lopenblas
    # entirely and the .so fails to link with undefined GOMP_/omp_/
    # cblas_ refs.  Wire them directly on the armhf+GCC<9 workaround
    # path; modern CMake on Linux/FreeBSD/macOS carries them
    # transitively without this block.
    if(RP_ARMHF_GCC8_FAISS_WORKAROUND)
        find_package(OpenMP)
        if(OpenMP_CXX_FOUND)
            find_package(BLAS REQUIRED)
            find_package(LAPACK)
            target_link_libraries(rampart-sql PRIVATE
                OpenMP::OpenMP_CXX ${BLAS_LIBRARIES} ${LAPACK_LIBRARIES})
        endif()
    endif()

endif()

# The vendored faiss is renamed to rp_sql_faiss (extern/faiss/CMakeLists.txt).
# Any faiss:: symbol left in rampart-sql.so means a source missed the rename
# and would bind to rampart-faiss's copy at run time: fail the build.
if(NOT RP_NO_FAISS AND NOT APPLE AND NOT WIN32)
    add_custom_command(TARGET rampart-sql POST_BUILD
        COMMAND sh -c "if nm -D $<TARGET_FILE:rampart-sql> | grep -q 5faiss; then echo 'rampart-sql.so: faiss:: symbols not renamed' >&2; rm -f $<TARGET_FILE:rampart-sql>; exit 1; fi"
        VERBATIM)
endif()

add_custom_command(
    OUTPUT ${CMAKE_BINARY_DIR}/src/texislockd
    COMMENT "Copying texislockd"
    COMMAND cp "${PROJECT_BINARY_DIR}/extern/texis/apps/texislockd" ${CMAKE_BINARY_DIR}/src
    DEPENDS "${PROJECT_BINARY_DIR}/extern/texis/apps/texislockd"
)

add_custom_target(texislockd-cp
    DEPENDS ${CMAKE_BINARY_DIR}/src/texislockd
)
add_dependencies(rampart texislockd-cp)
if(CYGWIN)
  # Avoid circular dependency: rampart -> texislockd-cp -> rampart-sql -> rampart
  # texislockd-cp only needs texisapi built (to produce the texislockd binary)
  add_dependencies(texislockd-cp texisapi)
else()
  add_dependencies(texislockd-cp rampart-sql)
endif()

add_dependencies(rampart-sql texisapi)


# libre2 needs to be linked by c++.
# RPATH "$ORIGIN/../lib" lets vec_blas_probe()'s runtime dlopen find the
# bundled libopenblas/libgomp/libgfortran/libquadmath when the user
# installs from the rampart-install bundle (which extracts them to
# <prefix>/lib/).  When those bundled copies are absent the dlopen
# falls back to the system loader cache as before.
set_target_properties(rampart-sql PROPERTIES
    LINKER_LANGUAGE CXX
    INSTALL_RPATH   "\$ORIGIN/../lib"
    BUILD_RPATH     "\$ORIGIN/../lib"
)

# rampart-sql.so does NOT link rp_vecdist: rp_vector_distance() resolves
# from the rampart binary at dlopen (ENABLE_EXPORTS), so there is exactly
# one copy per process instead of one here and one in the executable.
# macOS will not link a shared library with an unresolved symbol unless
# told to look it up at load time -- the same flag every other rampart
# module already carries (see the block near the end of this file).
if (APPLE)
    set_property(TARGET rampart-sql APPEND_STRING
        PROPERTY LINK_FLAGS " -undefined dynamic_lookup")
endif()

###REDIS###
add_library(rampart-redis SHARED
    duktape/modules/rampart-redis.c
    redis/resp_client.c
    redis/resp_protocol.c
)

##CRYPTO##
add_library(rampart-crypto SHARED
  duktape/modules/rampart-crypto.c
  duktape/modules/rampart-crypto-passwd.c
)
# The legacy RSA*/PEM_*_RSA* paths are deprecated in OpenSSL 3.0+ but
# we still rely on them; silence -Wdeprecated-declarations for this target.
if (NOT MSVC)
  target_compile_options(rampart-crypto PRIVATE -Wno-deprecated-declarations)
endif()
if (CMAKE_CXX_COMPILER_ID STREQUAL "AppleClang")

target_link_libraries(rampart-crypto PRIVATE
    -Wl,-all_load
    ${OPENSSL_TARGET_DIR}/ssl/libssl.a
    ${OPENSSL_TARGET_DIR}/crypto/libcrypto.a
)

else()

target_link_libraries(rampart-crypto PRIVATE
    -Wl,--whole-archive
    ${OPENSSL_TARGET_DIR}/ssl/libssl.a
    ${OPENSSL_TARGET_DIR}/crypto/libcrypto.a
    -Wl,--no-whole-archive
)

endif()

target_include_directories(rampart-crypto PRIVATE
  ${PROJECT_BINARY_DIR}/extern/openssl/include/
)

add_dependencies(rampart-crypto openssl)

###SERVER###
add_library(rampart-server SHARED
 duktape/modules/rampart-server.c
)
# libdeflate is linked into the main rampart executable; rampart-server.so
# resolves libdeflate symbols from the rampart process at dlopen time.
target_link_libraries(rampart-server
    ${LIBEVHTP_TARGET_DIR}/libevhtp_ws.a
    ${LIBEVENT_TARGET_DIR}/lib/libevent_openssl.a
      rampart-crypto
    ${ONIGURUMA_TARGET_DIR}/libonig.a
)

# libevhtp_ws.a is linked by path above, which gives no target-level ordering.
# Without this, a parallel build can link rampart-server.so against a stale
# archive (the link step racing ahead of the evhtp_ws build), silently
# producing a .so that lacks any just-made evhtp.c change.
add_dependencies(rampart-server evhtp_ws)

set_property(TARGET rampart-server PROPERTY IMPORTED_LOCATION "./rampart-crypto.so")

target_include_directories(rampart-server PRIVATE
    ${PROJECT_BINARY_DIR}/extern/openssl/include/
    ${PROJECT_SOURCE_DIR}/extern/libevent/include/
    ${PROJECT_BINARY_DIR}/extern/libevent/include/
    ${PROJECT_SOURCE_DIR}/extern/libevhtp_ws/include/
    ${PROJECT_BINARY_DIR}/extern/libevhtp_ws/include/
    ${PROJECT_BINARY_DIR}/extern/libdeflate/
)



#add_custom_command(
#    OUTPUT ${PROJECT_BINARY_DIR}/extern/libdeflate/libdeflate.a
#    COMMAND ${MAKE}
#    COMMAND mkdir -p ${PROJECT_BINARY_DIR}/extern/libdeflate
#    COMMAND find './' -type f  -perm 0755 -regex '.*[^\.b][^sa][^ht]' -exec mv {} "${PROJECT_BINARY_DIR}/extern/libdeflate" "\;"
#    COMMAND mv libdeflate.a ${PROJECT_BINARY_DIR}/extern/libdeflate/
#    COMMAND cp libdeflate.h ${PROJECT_BINARY_DIR}/extern/libdeflate/
#    COMMAND ${MAKE} clean
#    WORKING_DIRECTORY ${PROJECT_SOURCE_DIR}/extern/libdeflate/
#)

add_custom_command(
    OUTPUT ${PROJECT_BINARY_DIR}/extern/libdeflate
    COMMAND mkdir -p ${PROJECT_BINARY_DIR}/extern
    COMMAND cp -a ${PROJECT_SOURCE_DIR}/extern/libdeflate ${PROJECT_BINARY_DIR}/extern
    # Drop -fvisibility=hidden so libdeflate API symbols can be exported
    # from the main rampart executable for dlopen'd .so's to resolve against.
    COMMAND sed -i.bak "s/-fvisibility=hidden//" ${PROJECT_BINARY_DIR}/extern/libdeflate/Makefile
)

add_custom_target(cp_libdeflate
    DEPENDS ${PROJECT_BINARY_DIR}/extern/libdeflate/
)


add_custom_command(
    OUTPUT ${PROJECT_BINARY_DIR}/extern/libdeflate/libdeflate.a
    # literal $(MAKE): see liblmdb note above
    COMMAND $(MAKE) "CFLAGS=${CMAKE_C_FLAGS} -g" "CPPFLAGS=${CMAKE_CXX_FLAGS} -g" "LDFLAGS=${CMAKE_C_FLAGS}"
    WORKING_DIRECTORY ${PROJECT_BINARY_DIR}/extern/libdeflate/
)

add_custom_target(libdeflate
    DEPENDS ${PROJECT_BINARY_DIR}/extern/libdeflate/libdeflate.a
)

add_dependencies(rampart-server libdeflate openssl)
add_dependencies(libdeflate cp_libdeflate)

# libdeflate centralized in main rampart binary; ENABLE_EXPORTS (above)
# makes its API symbols available to dlopen'd .so's.  Whole-archive is
# required because rampart's own translation units don't reference libdeflate
# directly — only the dlopen'd .so's do — so the linker would otherwise drop
# the archive as unreferenced.  Same pattern as FAISS_IVFPQ_LINK above.
if (APPLE)
    set(LIBDEFLATE_LINK -Wl,-force_load,${PROJECT_BINARY_DIR}/extern/libdeflate/libdeflate.a)
else()
    set(LIBDEFLATE_LINK -Wl,--whole-archive ${PROJECT_BINARY_DIR}/extern/libdeflate/libdeflate.a -Wl,--no-whole-archive)
endif()
target_link_libraries(rampart LINK_PUBLIC ${LIBDEFLATE_LINK})
target_include_directories(rampart PRIVATE
    ${PROJECT_BINARY_DIR}/extern/libdeflate/
)
add_dependencies(rampart libdeflate)

# iconv, for the charset conversion in rampart-utils.c (rp_charset_*).
# In libc on Linux (glibc since 2.2.5 -- verified on the manylinux 2_17
# floor) and on FreeBSD (verified on 14.3), so nothing to link there.
# macOS needs the system libiconv explicitly -- verified on the 11.7
# floor, where the link fails on _iconv / _iconv_close without it.
# DYNAMIC ONLY: that libiconv is LGPL.
if (APPLE)
    target_link_libraries(rampart LINK_PUBLIC iconv)
endif()

# rp_vecdist: the ONE copy of the simsimd distance layer (SimSIMD/c/lib.c +
# vector-distance.c), defined in extern/texis/texisapi/CMakeLists.txt.
# rampart-vector.c here and aufunx.c/fldops.c/vecindex.c inside texis both
# call into it.  --whole-archive because ENABLE_EXPORTS is what lets
# rampart-sql.so resolve rp_vector_distance from this binary at dlopen:
# without it the linker would drop any member this binary does not itself
# reference, and the module would fail to load.  Same reasoning as
# LIBDEFLATE_LINK just above.
if (APPLE)
    target_link_libraries(rampart LINK_PUBLIC
        -Wl,-force_load,$<TARGET_FILE:rp_vecdist>)
else()
    target_link_libraries(rampart LINK_PUBLIC
        -Wl,--whole-archive $<TARGET_FILE:rp_vecdist> -Wl,--no-whole-archive)
endif()
add_dependencies(rampart rp_vecdist)
target_include_directories(rampart PRIVATE
    ${CMAKE_SOURCE_DIR}/extern/SimSIMD/include
)

# upa-url static lib (WHATWG URL parser + UTS #46 IDN). C++17.
# Linking it into the rampart binary requires CXX linker driver so
# libstdc++ comes in for free.
target_link_libraries(rampart LINK_PUBLIC upa_url)
target_include_directories(rampart PRIVATE
    ${CMAKE_SOURCE_DIR}/extern/upa/include
)
set_target_properties(rampart PROPERTIES LINKER_LANGUAGE CXX)

###NET###

set(SEARCH_CA_BUNDLE_FILES
    /etc/ssl/certs/ca-certificates.crt
    /etc/pki/tls/certs/ca-bundle.crt
    /usr/share/ssl/certs/ca-bundle.crt
    /usr/local/share/certs/ca-root-nss.crt
    /etc/ssl/cert.pem
)

set(NET_CA_FILE "")
set(NET_CA_PATH "")

foreach(SEARCH_CA_BUNDLE ${SEARCH_CA_BUNDLE_FILES})
  if(EXISTS "${SEARCH_CA_BUNDLE}")
    message(STATUS "Found CA bundle file: ${SEARCH_CA_BUNDLE}")
    set(NET_CA_FILE "${SEARCH_CA_BUNDLE}")
    break()
  endif()
endforeach()

if(EXISTS "/etc/ssl/certs")
  set(NET_CA_PATH "/etc/ssl/certs")
  message(STATUS "Found CA path at /etc/ssl/certs")
endif()


if("${NET_CA_PATH}" EQUAL "")
    message( FATAL_ERROR "Cannot find a suitable path for certificate authority file")
endif()

add_library(rampart-net SHARED
 duktape/modules/rampart-net.c
)

target_compile_options(rampart-net PRIVATE
    "-DNET_CA_PATH=\"${NET_CA_PATH}\""
    "-DNET_CA_FILE=\"${NET_CA_FILE}\""
)

target_link_libraries(rampart-net
    ${LIBEVENT_TARGET_DIR}/lib/libevent_openssl.a
      rampart-crypto
)
if(CYGWIN)
    target_link_libraries(rampart-net dl)
elseif(NOT CMAKE_SYSTEM_NAME STREQUAL "FreeBSD")
    target_link_libraries(rampart-net resolv)
endif()

set_property(TARGET rampart-net PROPERTY IMPORTED_LOCATION "./rampart-crypto.so")

target_include_directories(rampart-net PRIVATE
    ${PROJECT_BINARY_DIR}/extern/openssl/include/
    ${PROJECT_SOURCE_DIR}/extern/libevent/include/
    ${PROJECT_BINARY_DIR}/extern/libevent/include/
)
add_dependencies(rampart-net openssl)


###CURL###
add_library(rampart-curl SHARED
 duktape/modules/rampart-curl.c
)
target_link_libraries(rampart-curl PRIVATE
    ${CURL_TARGET_DIR}/lib/libcurl.a
    nghttp2_rp
    ${RP_CURL_SYSLIBS}
    rampart-crypto
    z
)
target_include_directories(rampart-curl PRIVATE
    ${PROJECT_SOURCE_DIR}/extern/curl/include/
    ${PROJECT_BINARY_DIR}/extern/openssl/include/
    ${PROJECT_BINARY_DIR}/extern/curl/lib/
)

add_dependencies(rampart-curl libcurl_static rampart-crypto)

###PYTHON###

set(PYTHON_MINOR "11")
set(PYTHON_PATCH "2")
set(PYTHON_DIR_NAME "Python-3.${PYTHON_MINOR}.${PYTHON_PATCH}")
set(PYTHON_BIN_DIR "${PROJECT_BINARY_DIR}/extern/${PYTHON_DIR_NAME}")

add_custom_command(
    OUTPUT ${PYTHON_BIN_DIR}
    COMMAND mkdir -p ${PROJECT_BINARY_DIR}/extern
    COMMAND cp -a ${PROJECT_SOURCE_DIR}/extern/${PYTHON_DIR_NAME} ${PROJECT_BINARY_DIR}/extern
)

add_custom_target(cp_python
    DEPENDS ${PYTHON_BIN_DIR}
)


# Python (autotools, PGO) must stay uninstrumented under RP_SANITIZE: pymalloc
# defeats ASan anyway, and configure bakes these CFLAGS into CONFIGURE_CFLAGS
# in its generated Makefile, applied to every compile (and to host tools like
# _freeze_module, whose link then fails on __asan_*).  Strip sanitizer flags
# from everything forwarded to the Python build.
string(REGEX REPLACE "-fsanitize=[a-z,_-]+ ?" "" PYTHON_SAFE_C_FLAGS "${CMAKE_C_FLAGS}")
set(PYFLAGS "-I/usr/local/include -fPIC ${PYTHON_SAFE_C_FLAGS}")
set(PYLDFLAGS "-L /usr/local/lib")
set(PYPKG "")

# static libffi for _ctypes (a system libffi.so pins a soname); macOS uses the SDK's
if(NOT APPLE AND NOT CYGWIN)
    set(LIBFFI_DIR_NAME "libffi-3.4.8")
    set(LIBFFI_BIN_DIR "${PROJECT_BINARY_DIR}/extern/${LIBFFI_DIR_NAME}")
    set(LIBFFI_PREFIX "${LIBFFI_BIN_DIR}/build")
    set(LIBFFI_LIB "${LIBFFI_PREFIX}/lib/libffi.a")

    add_custom_command(
        OUTPUT ${LIBFFI_LIB}
        COMMAND mkdir -p ${PROJECT_BINARY_DIR}/extern
        COMMAND rm -rf ${LIBFFI_BIN_DIR}
        COMMAND cp -a ${PROJECT_SOURCE_DIR}/extern/${LIBFFI_DIR_NAME} ${PROJECT_BINARY_DIR}/extern
        COMMAND ${CMAKE_COMMAND} -E chdir ${LIBFFI_BIN_DIR}
            env "CFLAGS=-O2 -fPIC ${PYTHON_SAFE_C_FLAGS}"
            ./configure --disable-shared --enable-static --with-pic --disable-docs
                        --disable-multi-os-directory --prefix=${LIBFFI_PREFIX}
        COMMAND ${CMAKE_COMMAND} -E chdir ${LIBFFI_BIN_DIR} $(MAKE)
        COMMAND ${CMAKE_COMMAND} -E chdir ${LIBFFI_BIN_DIR} $(MAKE) install
    )
    # rebuild python from extern/ if an existing build uses the system libffi
    set(PY_CTYPES_GLOB "${PYTHON_BIN_DIR}/build/lib/python3.${PYTHON_MINOR}/lib-dynload/_ctypes.*.so")
    add_custom_target(libffi_check
        DEPENDS ${LIBFFI_LIB}
        COMMAND bash -c "stale=; if [ -e ${PYTHON_BIN_DIR}/Makefile ] && ! grep -q '${LIBFFI_PREFIX}' ${PYTHON_BIN_DIR}/Makefile; then stale=1; fi; for f in ${PY_CTYPES_GLOB}; do if [ -e $f ] && grep -qa 'libffi[.]so[.]' $f; then stale=1; fi; done; if [ -n \"$stale\" ]; then echo 'Python build predates vendored libffi -- rebuilding python from extern/'; rm -rf ${PYTHON_BIN_DIR} && cp -a ${PROJECT_SOURCE_DIR}/extern/${PYTHON_DIR_NAME} ${PROJECT_BINARY_DIR}/extern; fi"
        VERBATIM
    )
    add_dependencies(libffi_check cp_python)

    # ours first, so -lffi finds only libffi.a
    set(PYFLAGS "-I${LIBFFI_PREFIX}/include ${PYFLAGS}")
    set(PYLDFLAGS "-L${LIBFFI_PREFIX}/lib ${PYLDFLAGS}")
    set(PYPKG "${LIBFFI_PREFIX}/lib/pkgconfig")
endif()

# 32-bit ARM (Raspberry Pi, etc): GCC doesn't auto-link libatomic for
# 8-byte atomic intrinsics like __atomic_fetch_sub_8 that Python's
# _hashlib / _ssl etc. pull in transitively.  Without -latomic, those
# extension modules build but fail to load with "undefined symbol:
# __atomic_fetch_sub_8".  Add libatomic to the link line.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux"
   AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(arm|armhf|armv6|armv7|armv7l)$")
    set(PYLDFLAGS "${PYLDFLAGS} -latomic")
endif()

if(SILENCE_VENDORED_WARNINGS)
    # Silence all warnings on Python's build.  Python is vendored
    # upstream code; per-category suppression turned into whack-a-mole
    # across CPython, distutils, and the PGO training stage.  Note: this
    # also hides _cursesmodule.c's macOS 14 'is_pad' warning — a real
    # macOS 11 compat concern.  Drop the toggle to OFF if you ever want
    # to audit the curses/availability issues.
    set(PYFLAGS "${PYFLAGS} -w")
endif()

if (CMAKE_CXX_COMPILER_ID STREQUAL "AppleClang")

    execute_process(COMMAND brew --prefix gdbm OUTPUT_VARIABLE GDBM_PREF OUTPUT_STRIP_TRAILING_WHITESPACE)
    execute_process(COMMAND brew --prefix xz OUTPUT_VARIABLE XZ_PREF OUTPUT_STRIP_TRAILING_WHITESPACE)
    execute_process(COMMAND brew --prefix tcl-tk OUTPUT_VARIABLE PYTK_PREF OUTPUT_STRIP_TRAILING_WHITESPACE)
    execute_process(COMMAND brew --prefix readline OUTPUT_VARIABLE RL_PREF OUTPUT_STRIP_TRAILING_WHITESPACE)

    foreach(PREF IN ITEMS ${GDBM_PREF} ${XZ_PREF} ${PYTK_PREF} ${RL_PREF})
        if(NOT "${PREF}" STREQUAL "")
            set(PYFLAGS "${PYFLAGS} -I${PREF}/include")
            set(PYLDFLAGS "${PYLDFLAGS} -L${PREF}/lib")
        endif()
    endforeach()

    set(PYPKG "${PYTK_PREF}/lib/pkgconfig")

endif()

message("Configuration for python build:")
#message("    RAMPART_SSL_DIR=${PROJECT_BINARY_DIR}/extern/openssl PKG_CONFIG_PATH=\"${PYPKG}\" LDFLAGS=\"${PYLDFLAGS}\" CFLAGS=\"${PYFLAGS}\" TCLTK_LIBS=\"-ltk -ltcl\" ./configure --enable-optimizations --prefix=\"${PROJECT_BINARY_DIR}/extern/${PYTHON_DIR_NAME}/build\"")

if(CYGWIN)
  # MSYS platform name (e.g. msys_nt-10.0-17763) contains periods that break
  # Python's _sysconfigdata module import. Set MACHDEP=msys for a clean name.
  # Pass -std=gnu11 via CFLAGS to configure so Python uses it throughout (GCC 15 C23 compat).
  # Disable --enable-optimizations: PGO requires _testembed which fails to link on Cygwin.
  # Use --disable-shared: Cygwin's DLL model causes __imp_ symbol errors in _testembed and
  # shared extension modules. Static build embeds all modules into libpython3.11.a.
  set(PYTHON_EXTRA_ENV "MACHDEP=msys CFLAGS=-std=gnu11")
  set(PYTHON_MAKE_FLAGS "")
  set(PYTHON_CONFIGURE_OPTS "--disable-shared --prefix=\"${PROJECT_BINARY_DIR}/extern/${PYTHON_DIR_NAME}/build\"")
else()
  set(PYTHON_EXTRA_ENV "")
  # PYTHON_SAFE_C_FLAGS: CMAKE_C_FLAGS minus sanitizers — see PYFLAGS above.
  set(PYTHON_MAKE_FLAGS "CFLAGS=${PYTHON_SAFE_C_FLAGS}")
  set(PYTHON_CONFIGURE_OPTS "--enable-optimizations --prefix=\"${PROJECT_BINARY_DIR}/extern/${PYTHON_DIR_NAME}/build\"")
endif()

if(CYGWIN)
  # Use MSYS2's bash explicitly — Git for Windows' bash has an incompatible
  # msys-2.0.dll that prevents configure test programs from executing.
  set(BASH_CMD /usr/bin/bash)
else()
  set(BASH_CMD bash)
endif()

add_custom_command(
    OUTPUT ${PYTHON_BIN_DIR}/Makefile
    DEPENDS rampart-crypto
    COMMAND ${BASH_CMD} -c "if [ ! -e ${PYTHON_BIN_DIR}/Makefile ]; then ${PYTHON_EXTRA_ENV} RAMPART_SSL_DIR=${PROJECT_BINARY_DIR}/extern/openssl PKG_CONFIG_PATH=\"${PYPKG}\" LDFLAGS=\"${PYLDFLAGS}\" CFLAGS=\"${PYFLAGS}\" CPPFLAGS=\"${PYFLAGS}\" TCLTK_LIBS=\"-ltk -ltcl\" ./configure ${PYTHON_CONFIGURE_OPTS};fi"
    WORKING_DIRECTORY ${PYTHON_BIN_DIR}
    VERBATIM
)

if(CYGWIN)
# On Cygwin, Python's build_all target includes _testembed and shared extension
# modules that fail to link (no shared libpython). Use a helper script to build
# only what we need: the static library, the python binary, and install.
add_custom_command(
    DEPENDS ${PYTHON_BIN_DIR}/Makefile
    OUTPUT ${PYTHON_BIN_DIR}/libpython3.${PYTHON_MINOR}.a
    COMMAND ${BASH_CMD} ${PROJECT_SOURCE_DIR}/src/build_python_cygwin.sh ${PYTHON_MINOR} ${CMAKE_MAKE_PROGRAM}
    WORKING_DIRECTORY ${PYTHON_BIN_DIR}
)
else()
add_custom_command(
    DEPENDS ${PYTHON_BIN_DIR}/Makefile
    OUTPUT ${PYTHON_BIN_DIR}/libpython3.${PYTHON_MINOR}.a
    # $(MAKE) (literal, not a CMake var) gets jobserver-passthrough
    # semantics from gmake, so the parent make's -jN is inherited by
    # Python's recursive sub-makes.  Same trick as the OpenSSL build.
    COMMAND $(MAKE) ${PYTHON_MAKE_FLAGS}
    COMMAND $(MAKE) ${PYTHON_MAKE_FLAGS} install
    WORKING_DIRECTORY ${PYTHON_BIN_DIR}
)
endif()

add_custom_target(libpython
    DEPENDS ${PYTHON_BIN_DIR}/libpython3.${PYTHON_MINOR}.a
    COMMAND bash -c "rm -rf ${PROJECT_BINARY_DIR}/src/python3-lib"
    COMMAND bash -c "ln -s ${PYTHON_BIN_DIR}/build/lib/python3.${PYTHON_MINOR} ${PROJECT_BINARY_DIR}/src/python3-lib"
    # PYTHONHOME prefix, like the installed modules/python
    COMMAND bash -c "rm -rf ${PROJECT_BINARY_DIR}/src/python"
    COMMAND bash -c "ln -s ${PYTHON_BIN_DIR}/build ${PROJECT_BINARY_DIR}/src/python"
)
if(TARGET libffi_check)
    add_dependencies(libpython libffi_check)
endif()

add_library(rampart-python SHARED
    duktape/modules/rampart-python.c
)

if (CMAKE_CXX_COMPILER_ID STREQUAL "AppleClang")

    execute_process(COMMAND brew --prefix gettext OUTPUT_VARIABLE GTXT_PREF OUTPUT_STRIP_TRAILING_WHITESPACE)

    if("${GTXT_PREF}" STREQUAL "")
        message( FATAL_ERROR "gettext library not found. Try 'brew install gettext'")
    endif()

    target_link_libraries(rampart-python PRIVATE
        ${GTXT_PREF}/lib/libintl.a
        ${PYTHON_BIN_DIR}/libpython3.${PYTHON_MINOR}.a
        pthread dl util m iconv
        "-framework CoreFoundation"
    )

elseif(CMAKE_SYSTEM_NAME STREQUAL "FreeBSD")

    if(EXISTS "/usr/local/lib/libintl.so")
        set(GTXT "/usr/local/lib/libintl.so")
    else()
        message( FATAL_ERROR "gettext library not found. Try 'pkg install gettext'")
    endif()

    # NOTE: deliberately NO -lutil here.
    #
    # It cannot be linked statically -- FreeBSD's base /usr/lib/libutil.a
    # is not built -fPIC, so pulling it into a shared object fails with
    #   relocation R_X86_64_PC32 cannot be used against '__stack_chk_guard'
    # And linking it dynamically would put libutil.so.9 in this module's
    # DT_NEEDED, which is exactly the thing that breaks on FreeBSD 15.
    #
    # Instead the main rampart executable links the WHOLE libutil archive
    # (see the FreeBSD branch of the `rampart` link above) and exports its
    # symbols -- the target has ENABLE_EXPORTS set.  openpty/forkpty/
    # login_tty therefore resolve out of the executable when this module
    # is dlopen'd, with no libutil soname recorded anywhere.
    target_link_libraries(rampart-python PRIVATE
        ${PYTHON_BIN_DIR}/libpython3.${PYTHON_MINOR}.a
        pthread dl m
        /usr/local/lib/libintl.so
        "-Wl,-z,notext"
    )

elseif(CYGWIN)
        # On Cygwin, Python extension modules are statically linked into
        # libpython3.x.a (shared modules can't be built without shared libpython).
        # We must link the supporting libraries that those static modules need.
        target_link_libraries(rampart-python PRIVATE
                ${PYTHON_BIN_DIR}/libpython3.${PYTHON_MINOR}.a
                ${PYTHON_BIN_DIR}/Modules/_decimal/libmpdec/libmpdec.a
                ${PYTHON_BIN_DIR}/Modules/expat/libexpat.a
                ${OPENSSL_TARGET_DIR}/ssl/libssl.a
                ${OPENSSL_TARGET_DIR}/crypto/libcrypto.a
                pthread dl util m z sqlite3 intl
        )
else()
        target_link_libraries(rampart-python PRIVATE
                ${PYTHON_BIN_DIR}/libpython3.${PYTHON_MINOR}.a
                pthread dl util m
        )
endif()
target_include_directories(rampart-python PRIVATE
    ${PYTHON_BIN_DIR}/build/include/python3.${PYTHON_MINOR}
)

add_dependencies(rampart-python libpython)
add_dependencies(libpython cp_python)
add_dependencies(rampart-python openssl)


##############  GRAPHICSMAGICK MODULE (optional)  ##############

# Try brew --prefix first (needed on x86_64 macOS where bin may not be in PATH)
set(GM_CONFIG "")
if(APPLE)
    execute_process(
        COMMAND brew --prefix graphicsmagick
        OUTPUT_VARIABLE GM_BREW_PREFIX
        OUTPUT_STRIP_TRAILING_WHITESPACE
        RESULT_VARIABLE GM_BREW_RESULT
        ERROR_QUIET
    )
    if(GM_BREW_RESULT EQUAL 0 AND NOT "${GM_BREW_PREFIX}" STREQUAL "")
        set(GM_CONFIG "${GM_BREW_PREFIX}/bin/GraphicsMagickWand-config")
        if(NOT EXISTS "${GM_CONFIG}")
            # config tool may be in the Cellar, not symlinked
            file(GLOB GM_CONFIG_GLOB "${GM_BREW_PREFIX}/../graphicsmagick/*/bin/GraphicsMagickWand-config")
            if(GM_CONFIG_GLOB)
                list(GET GM_CONFIG_GLOB 0 GM_CONFIG)
            else()
                set(GM_CONFIG "")
            endif()
        endif()
    endif()
endif()

# Fall back to PATH lookup
if("${GM_CONFIG}" STREQUAL "")
    find_program(GM_CONFIG_PATH
        NAMES GraphicsMagickWand-config
        PATHS /usr/local/bin /usr/bin /opt/homebrew/bin
    )
    if(GM_CONFIG_PATH)
        set(GM_CONFIG "${GM_CONFIG_PATH}")
    endif()
endif()

if("${GM_CONFIG}" STREQUAL "")
    execute_process(
        COMMAND bash -c "which GraphicsMagickWand-config"
        OUTPUT_VARIABLE GM_CONFIG
        OUTPUT_STRIP_TRAILING_WHITESPACE
        RESULT_VARIABLE GM_CONFIG_RESULT
    )
    if(NOT GM_CONFIG_RESULT EQUAL 0)
        set(GM_CONFIG "")
    endif()
endif()

if(NOT "${GM_CONFIG}" STREQUAL "")
    # Query compile flags and link flags separately.  Combining them and
    # feeding the merged list to both target_compile_options and
    # target_link_libraries makes clang warn that -l/-L args are unused
    # at compile time.
    execute_process(
        COMMAND bash -c "${GM_CONFIG} --cppflags"
        OUTPUT_VARIABLE GM_CPPFLAGS
        OUTPUT_STRIP_TRAILING_WHITESPACE
    )
    execute_process(
        COMMAND bash -c "${GM_CONFIG} --ldflags --libs"
        OUTPUT_VARIABLE GM_LDFLAGS
        OUTPUT_STRIP_TRAILING_WHITESPACE
    )

    add_library(rampart-graphicsmagick SHARED
        duktape/modules/rampart-graphicsmagick.c
    )

    separate_arguments(GM_CPPFLAGS_LIST UNIX_COMMAND "${GM_CPPFLAGS}")
    separate_arguments(GM_LDFLAGS_LIST  UNIX_COMMAND "${GM_LDFLAGS}")

    # On macOS, add libtool path for ltdl
    if(APPLE)
        execute_process(
            COMMAND brew --prefix libtool
            OUTPUT_VARIABLE LIBTOOL_PREFIX
            OUTPUT_STRIP_TRAILING_WHITESPACE
            RESULT_VARIABLE LIBTOOL_RESULT
            ERROR_QUIET
        )
        if(LIBTOOL_RESULT EQUAL 0 AND NOT "${LIBTOOL_PREFIX}" STREQUAL "")
            list(APPEND GM_LDFLAGS_LIST "-L${LIBTOOL_PREFIX}/lib")
        endif()
    endif()

    target_compile_options(rampart-graphicsmagick PRIVATE ${GM_CPPFLAGS_LIST})
    target_link_libraries(rampart-graphicsmagick ${GM_LDFLAGS_LIST})

    # RPATH so the rampart-graphicsmagick package can ship
    # libGraphicsMagickWand + its transitive deps in <prefix>/lib/ and
    # rampart-graphicsmagick.so finds them there on a vanilla install.
    # On macOS the loader-relative token is @loader_path; on ELF
    # platforms it's $ORIGIN.
    if(APPLE)
        set(GM_RPATH "@loader_path/../lib")
    else()
        set(GM_RPATH "\$ORIGIN/../lib")
    endif()
    set_target_properties(rampart-graphicsmagick PROPERTIES
        INSTALL_RPATH "${GM_RPATH}"
        BUILD_RPATH   "${GM_RPATH}"
    )

    if(CMAKE_SYSTEM_NAME STREQUAL "FreeBSD")
          string(REGEX REPLACE "^-I" "" GM_INCLUDE_DIR "${GM_CPPFLAGS}")
          target_include_directories(rampart-graphicsmagick PRIVATE
              ${PROJECT_SOURCE_DIR}/src/include
              ${GM_INCLUDE_DIR}
          )
    else()
          target_include_directories(rampart-graphicsmagick PRIVATE
              ${PROJECT_SOURCE_DIR}/src/include
          )
    endif()

    set(HAVE_GRAPHICSMAGICK TRUE)
    message("-- GraphicsMagick found: ${GM_CONFIG}")
else()
    set(HAVE_GRAPHICSMAGICK FALSE)
    message("")
    message("  ************************************************************")
    message("  *  WARNING: GraphicsMagick libraries not found.            *")
    message("  *  rampart-graphicsmagick module will NOT be built.        *")
    message("  *                                                          *")
    message("  *  To install:                                             *")
    message("  *    Debian/Ubuntu: sudo apt install libgraphicsmagick1-dev*")
    message("  *    macOS:        brew install graphicsmagick             *")
    message("  *    FreeBSD:      pkg install GraphicsMagick              *")
    message("  ************************************************************")
    message("")
endif()

###TREE-SITTER###
# Grammars live INSIDE this module's .so, not in the main rampart binary.
# Main only contains:
#   - the tree-sitter runtime (lib.c), which the transpiler needs anyway
#   - the JavaScript grammar (already there for the transpiler)
# The module resolves the runtime symbols (ts_parser_new, ts_node_*, etc.)
# and the JS grammar's tree_sitter_javascript() from the main process at
# dlopen — same pattern rampart-totext.so uses for libdeflate.
# Every OTHER grammar (C, Python, Rust, ...) is statically linked into
# this .so, so main stays small and users who don't load this module
# pay zero.
#
# Adding a new grammar later: vendor it under
# extern/tree-sitter/tree-sitter-<lang>/ (mirroring the JS grammar's
# layout at extern/tree-sitter/tree-sitter-javascript/), add its
# parser.c (and scanner.c if present) to the source list below, and
# add an entry to LANGUAGES[] in rampart-treesitter.c. No changes to
# the main rampart binary's add_executable().
add_library(rampart-treesitter SHARED
    duktape/modules/rampart-treesitter.c
    ${PROJECT_SOURCE_DIR}/extern/tree-sitter/tree-sitter-c/src/parser.c
    ${PROJECT_SOURCE_DIR}/extern/tree-sitter/tree-sitter-python/src/parser.c
    ${PROJECT_SOURCE_DIR}/extern/tree-sitter/tree-sitter-python/src/scanner.c
    ${PROJECT_SOURCE_DIR}/extern/tree-sitter/tree-sitter-java/src/parser.c
    ${PROJECT_SOURCE_DIR}/extern/tree-sitter/tree-sitter-cpp/src/parser.c
    ${PROJECT_SOURCE_DIR}/extern/tree-sitter/tree-sitter-cpp/src/scanner.c
    ${PROJECT_SOURCE_DIR}/extern/tree-sitter/tree-sitter-go/src/parser.c
    ${PROJECT_SOURCE_DIR}/extern/tree-sitter/tree-sitter-rust/src/parser.c
    ${PROJECT_SOURCE_DIR}/extern/tree-sitter/tree-sitter-rust/src/scanner.c
    ${PROJECT_SOURCE_DIR}/extern/tree-sitter/tree-sitter-typescript/typescript/src/parser.c
    ${PROJECT_SOURCE_DIR}/extern/tree-sitter/tree-sitter-typescript/typescript/src/scanner.c
    ${PROJECT_SOURCE_DIR}/extern/tree-sitter/tree-sitter-typescript/tsx/src/parser.c
    ${PROJECT_SOURCE_DIR}/extern/tree-sitter/tree-sitter-typescript/tsx/src/scanner.c
    ${PROJECT_SOURCE_DIR}/extern/tree-sitter/tree-sitter-c-sharp/src/parser.c
    ${PROJECT_SOURCE_DIR}/extern/tree-sitter/tree-sitter-c-sharp/src/scanner.c
    # Tier-2 programming grammars
    ${PROJECT_SOURCE_DIR}/extern/tree-sitter/tree-sitter-ruby/src/parser.c
    ${PROJECT_SOURCE_DIR}/extern/tree-sitter/tree-sitter-ruby/src/scanner.c
    ${PROJECT_SOURCE_DIR}/extern/tree-sitter/tree-sitter-bash/src/parser.c
    ${PROJECT_SOURCE_DIR}/extern/tree-sitter/tree-sitter-bash/src/scanner.c
    ${PROJECT_SOURCE_DIR}/extern/tree-sitter/tree-sitter-kotlin/src/parser.c
    ${PROJECT_SOURCE_DIR}/extern/tree-sitter/tree-sitter-kotlin/src/scanner.c
    ${PROJECT_SOURCE_DIR}/extern/tree-sitter/tree-sitter-php/php_only/src/parser.c
    ${PROJECT_SOURCE_DIR}/extern/tree-sitter/tree-sitter-php/php_only/src/scanner.c
    ${PROJECT_SOURCE_DIR}/extern/tree-sitter/tree-sitter-swift/src/parser.c
    ${PROJECT_SOURCE_DIR}/extern/tree-sitter/tree-sitter-swift/src/scanner.c
    # Tier-3 programming grammars
    ${PROJECT_SOURCE_DIR}/extern/tree-sitter/tree-sitter-lua/src/parser.c
    ${PROJECT_SOURCE_DIR}/extern/tree-sitter/tree-sitter-lua/src/scanner.c
    ${PROJECT_SOURCE_DIR}/extern/tree-sitter/tree-sitter-dart/src/parser.c
    ${PROJECT_SOURCE_DIR}/extern/tree-sitter/tree-sitter-dart/src/scanner.c
    ${PROJECT_SOURCE_DIR}/extern/tree-sitter/tree-sitter-scala/src/parser.c
    ${PROJECT_SOURCE_DIR}/extern/tree-sitter/tree-sitter-scala/src/scanner.c
    ${PROJECT_SOURCE_DIR}/extern/tree-sitter/tree-sitter-elixir/src/parser.c
    ${PROJECT_SOURCE_DIR}/extern/tree-sitter/tree-sitter-elixir/src/scanner.c
    ${PROJECT_SOURCE_DIR}/extern/tree-sitter/tree-sitter-haskell/src/parser.c
    ${PROJECT_SOURCE_DIR}/extern/tree-sitter/tree-sitter-haskell/src/scanner.c
    ${PROJECT_SOURCE_DIR}/extern/tree-sitter/tree-sitter-ocaml/grammars/ocaml/src/parser.c
    ${PROJECT_SOURCE_DIR}/extern/tree-sitter/tree-sitter-ocaml/grammars/ocaml/src/scanner.c
    # Markup / config grammars — bundled for general rampart use; not
    # currently exposed in extractSymbols (no LANGUAGES[] entry). Future
    # parse() API can use these.
    ${PROJECT_SOURCE_DIR}/extern/tree-sitter/tree-sitter-css/src/parser.c
    ${PROJECT_SOURCE_DIR}/extern/tree-sitter/tree-sitter-css/src/scanner.c
    ${PROJECT_SOURCE_DIR}/extern/tree-sitter/tree-sitter-toml/src/parser.c
    ${PROJECT_SOURCE_DIR}/extern/tree-sitter/tree-sitter-toml/src/scanner.c
    ${PROJECT_SOURCE_DIR}/extern/tree-sitter/tree-sitter-yaml/src/parser.c
    # scanner.cc already #include's schema.generated.cc inline, so we
    # don't add schema.generated.cc as a separate compile unit (would
    # produce duplicate-symbol link errors).
    ${PROJECT_SOURCE_DIR}/extern/tree-sitter/tree-sitter-yaml/src/scanner.cc
    ${PROJECT_SOURCE_DIR}/extern/tree-sitter/tree-sitter-markdown/tree-sitter-markdown/src/parser.c
    ${PROJECT_SOURCE_DIR}/extern/tree-sitter/tree-sitter-markdown/tree-sitter-markdown/src/scanner.c
    ${PROJECT_SOURCE_DIR}/extern/tree-sitter/tree-sitter-markdown/tree-sitter-markdown-inline/src/parser.c
    ${PROJECT_SOURCE_DIR}/extern/tree-sitter/tree-sitter-markdown/tree-sitter-markdown-inline/src/scanner.c
)
target_include_directories(rampart-treesitter PRIVATE
    ${PROJECT_SOURCE_DIR}/extern/tree-sitter/lib/include/
    # tree-sitter-yaml uses angle-bracketed <tree_sitter/parser.h>
    # (most grammars use quoted form which resolves relative to their
    # own src/). Adding yaml's src/ to the include path makes the
    # angle-form resolve. parser.h files across grammars are generated
    # from the same template, so picking any one for the global -I
    # search is fine.
    ${PROJECT_SOURCE_DIR}/extern/tree-sitter/tree-sitter-yaml/src/
)
# tree-sitter-cpp's scanner.c uses `static_assert` (C11 macro from
# <assert.h>). Linux GCC defaults to gnu11+ which picks it up; macOS
# clang and some older toolchains default to C99/gnu99 where the
# macro isn't defined. Pin C11 explicitly so the build works
# everywhere without modifying vendored sources.
set_target_properties(rampart-treesitter PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
)
# rampart-treesitter.c calls pthread_atfork, which glibc < 2.34 provides only
# in libpthread_nonshared.a; without -lpthread it stays unresolved (fatal on arm64)
if(NOT APPLE AND NOT WIN32 AND NOT CYGWIN)
  target_link_libraries(rampart-treesitter pthread)
endif()
# The vendored/generated grammar sources (parser.c/scanner.c) trip a few
# -Wunused-* warnings we won't fix upstream. Silence them on those sources
# only, so rampart-treesitter.c keeps full warnings. All three flags are
# accepted by both gcc and clang.
get_target_property(_ts_grammar_srcs rampart-treesitter SOURCES)
list(FILTER _ts_grammar_srcs INCLUDE REGEX "extern/tree-sitter/tree-sitter-")
set_source_files_properties(${_ts_grammar_srcs} PROPERTIES
    COMPILE_OPTIONS "-Wno-unused-value;-Wno-unused-function;-Wno-unused-but-set-variable"
)


###### EXAMPLE USER MODULE######
#add_library(example_name SHARED
# example.c
#)
#target_link_libraries(example_name
#    /path/to/library/file.a
#)
#target_include_directories(example_name PRIVATE
#    /path/to/include1
#    /path/to/include2
#)



##############  ADD MODULE NAMES HERE  ##############

if (CMAKE_CXX_COMPILER_ID STREQUAL "AppleClang")
  set_target_properties(
        rampart-curl rampart-server rampart-sql
        rampart-redis rampart-crypto rampart-html
        rampart-cmark rampart-intl rampart-robots rampart-lmdb
        rampart-net rampart-python rampart-almanac
        rampart-totext rampart-auth rampart-treesitter
        rampart-nodeshim rampart-whatwg
        #example_name
          PROPERTIES
          LINK_FLAGS   "-undefined dynamic_lookup -Wl,-rpath,./"
          SUFFIX       ".so"
          PREFIX ""
  )
elseif(CYGWIN)
  # On Cygwin, shared modules must link against the rampart executable's
  # import library to resolve duktape and other symbols at link time.
  # cmake doesn't register the import library as a build output for executables,
  # so we link against the file directly and add explicit dependencies.
  set(RAMPART_IMPLIB "${CMAKE_CURRENT_BINARY_DIR}/librampart.dll.a")
  # Targets using plain signature (match existing target_link_libraries form)
  target_link_libraries(rampart-almanac ${RAMPART_IMPLIB})
  target_link_libraries(rampart-cmark ${RAMPART_IMPLIB})
  target_link_libraries(rampart-html ${RAMPART_IMPLIB})
  target_link_libraries(rampart-lmdb ${RAMPART_IMPLIB})
  target_link_libraries(rampart-net ${RAMPART_IMPLIB})
  target_link_libraries(rampart-redis ${RAMPART_IMPLIB})
  target_link_libraries(rampart-robots ${RAMPART_IMPLIB})
  target_link_libraries(rampart-server ${RAMPART_IMPLIB})
  target_link_libraries(rampart-totext ${RAMPART_IMPLIB})
  target_link_libraries(rampart-auth ${RAMPART_IMPLIB})
  target_link_libraries(rampart-treesitter ${RAMPART_IMPLIB})
  target_link_libraries(rampart-nodeshim ${RAMPART_IMPLIB})
  target_link_libraries(rampart-whatwg ${RAMPART_IMPLIB})
  # Targets using keyword signature (match existing target_link_libraries form)
  target_link_libraries(rampart-crypto PRIVATE ${RAMPART_IMPLIB})
  target_link_libraries(rampart-curl PRIVATE ${RAMPART_IMPLIB})
  target_link_libraries(rampart-python PRIVATE ${RAMPART_IMPLIB})
  target_link_libraries(rampart-sql PRIVATE ${RAMPART_IMPLIB})
  # Ensure modules are built after rampart (which generates the import library)
  foreach(_mod rampart-almanac rampart-cmark rampart-html rampart-lmdb
               rampart-net rampart-redis rampart-robots rampart-server
               rampart-crypto rampart-curl rampart-python rampart-sql
               rampart-totext rampart-auth rampart-treesitter
               rampart-nodeshim rampart-whatwg)
    add_dependencies(${_mod} rampart)
  endforeach()
  set_target_properties(
        rampart-curl rampart-server rampart-sql
        rampart-redis rampart-crypto rampart-html
        rampart-cmark rampart-intl rampart-robots rampart-lmdb
        rampart-net rampart-python rampart-almanac
        rampart-totext rampart-auth rampart-treesitter
        rampart-nodeshim rampart-whatwg
        #example_name
          PROPERTIES
          LINK_FLAGS "-Wl,-rpath,./"
          SUFFIX       ".so"
          PREFIX ""
  )
else()
  set_target_properties(
        rampart-curl rampart-server rampart-sql
        rampart-redis rampart-crypto rampart-html
        rampart-cmark rampart-intl rampart-robots rampart-lmdb
        rampart-net rampart-python rampart-almanac
        rampart-totext rampart-auth rampart-treesitter
        rampart-nodeshim rampart-whatwg
        #example_name
          PROPERTIES
          LINK_FLAGS "-Wl,-rpath,./"
          SUFFIX       ".so"
          PREFIX ""
  )
endif()

if(HAVE_GRAPHICSMAGICK)
  if (CMAKE_CXX_COMPILER_ID STREQUAL "AppleClang")
    set_target_properties(rampart-graphicsmagick PROPERTIES
        LINK_FLAGS "-undefined dynamic_lookup -Wl,-rpath,./"
        SUFFIX ".so"
        PREFIX ""
    )
  elseif(CYGWIN)
    target_link_libraries(rampart-graphicsmagick ${RAMPART_IMPLIB})
    add_dependencies(rampart-graphicsmagick rampart)
    set_target_properties(rampart-graphicsmagick PROPERTIES
        LINK_FLAGS "-Wl,-rpath,./"
        SUFFIX ".so"
        PREFIX ""
    )
  else()
    set_target_properties(rampart-graphicsmagick PROPERTIES
        LINK_FLAGS "-Wl,-rpath,./"
        SUFFIX ".so"
        PREFIX ""
    )
  endif()
endif()

## tests and js_mods into build/src dir as well (temporary)
file(GLOB TEST_FILES
    "${CMAKE_SOURCE_DIR}/test/*.js"
    "${CMAKE_SOURCE_DIR}/test/wiki_00"
    "${CMAKE_SOURCE_DIR}/src/run_tests.sh"
)
foreach(TEST_FILE ${TEST_FILES})
file(COPY ${TEST_FILE} DESTINATION ${CMAKE_BINARY_DIR}/src)
endforeach()
file(COPY "${CMAKE_SOURCE_DIR}/test/convtest" DESTINATION ${CMAKE_BINARY_DIR}/src)
file(COPY "${CMAKE_SOURCE_DIR}/test/treesitter-tests" DESTINATION ${CMAKE_BINARY_DIR}/src)

## Mirror js_modules/ into build/src/ preserving subdirectory structure so
## require('fs/promises'), require('path/posix'), require('util/types'),
## etc. resolve at test time the same way they do from the installed
## /usr/local/rampart/modules/ location (see install(DIRECTORY ...
## js_modules/ ...) rule at the bottom of this file).
file(COPY "${CMAKE_SOURCE_DIR}/js_modules/"
     DESTINATION "${CMAKE_BINARY_DIR}/src/"
     FILES_MATCHING PATTERN "*.js")



install(TARGETS rampart DESTINATION "${CMAKE_INSTALL_PREFIX}/bin")

install(TARGETS
    rampart-server
    rampart-crypto
    rampart-curl
    rampart-sql
    rampart-redis
    rampart-html
    rampart-cmark
    rampart-net
    rampart-robots
    rampart-lmdb
    rampart-python
    rampart-almanac
    rampart-totext
    rampart-auth
    rampart-treesitter
    rampart-nodeshim
    rampart-whatwg
    rampart-intl
    DESTINATION "${CMAKE_INSTALL_PREFIX}/modules/"
)

if(HAVE_GRAPHICSMAGICK)
    install(TARGETS rampart-graphicsmagick DESTINATION "${CMAKE_INSTALL_PREFIX}/modules/")
endif()

install(
    DIRECTORY ${PROJECT_SOURCE_DIR}/js_modules/
    DESTINATION ${CMAKE_INSTALL_PREFIX}/modules/
    FILES_MATCHING PATTERN "*.js"
)

install(CODE "execute_process( \
    COMMAND ${CMAKE_COMMAND} -E copy \
    \"${PROJECT_SOURCE_DIR}/src/install.sh\" \
    \"${CMAKE_INSTALL_PREFIX}/\"   \
    )"
)

install(CODE "execute_process( \
    COMMAND ${CMAKE_COMMAND} -E copy \
    \"${PROJECT_SOURCE_DIR}/src/install-helper.js\" \
    \"${CMAKE_INSTALL_PREFIX}/\"   \
    )"
)

install(CODE "execute_process( \
    COMMAND ${CMAKE_COMMAND} -E copy \
    \"${PROJECT_SOURCE_DIR}/src/run_tests.sh\" \
    \"${CMAKE_INSTALL_PREFIX}/\"   \
    )"
)

# Single-file installer bundler: build-installer.sh + its entry_script
# driver land at the install prefix so the normal workflow is:
#     make install
#     cd /usr/local/rampart && ./build-installer.sh
# Using install(PROGRAMS)/install(FILES) so mode bits are always 755/644
# at the destination regardless of the source perms or invoking umask.
install(PROGRAMS
    "${PROJECT_SOURCE_DIR}/build-installer.sh"
    DESTINATION "${CMAKE_INSTALL_PREFIX}"
)
install(FILES
    "${PROJECT_SOURCE_DIR}/install/entry_script.js"
    "${PROJECT_SOURCE_DIR}/install/uninstall.js"
    "${PROJECT_SOURCE_DIR}/install/rampart-install.js"
    "${PROJECT_SOURCE_DIR}/install/packages.js"
    "${PROJECT_SOURCE_DIR}/install/build-packages.js"
    DESTINATION "${CMAKE_INSTALL_PREFIX}/install"
)

# Mirror the bundle install layout: entry_script.js stages
# rampart-install.js + packages.js at <prefix>/bin/ so the rampart
# binary's `--install` flag can find them.  We do the same on dev
# installs so the source tree's `make install` produces the same
# runtime layout the bundle does.
install(FILES
    "${PROJECT_SOURCE_DIR}/install/rampart-install.js"
    "${PROJECT_SOURCE_DIR}/install/packages.js"
    DESTINATION "${CMAKE_INSTALL_PREFIX}/bin"
)

# Per-platform release notes: relnotes/<buildPlatform>.txt in the source
# tree -> <prefix>/release-notes.txt, which build-installer.sh bakes into
# the SFX payload for entry_script.js to print after an install.
#
# The platform comes from /usr/local/rampart-build -- the same marker
# that defines rampart.buildPlatform -- so the notes can never disagree
# with the binary shipping beside them.
#
# BOTH values are captured at CONFIGURE time, deliberately:
#   - PROJECT_SOURCE_DIR is empty at install time and
#     CMAKE_CURRENT_LIST_DIR then points at the BUILD dir, so the tree
#     path has to be baked in here.
#   - the marker is written by docker/build-in-oven.sh in its `build`
#     stage and is CONTAINER-LOCAL.  The oven's `install` stage is a
#     separate `docker run`, so at install time the marker does not
#     exist at all -- reading it there yielded an empty platform and
#     silently installed no notes.  Configure runs inside the build
#     container moments after the marker is written, so it is readable
#     here.  An install-time marker, if one happens to exist (native
#     builds), still wins.
if(EXISTS "/usr/local/rampart-build")
    file(READ "/usr/local/rampart-build" _rn_cfg_raw)
    string(REGEX REPLACE ";.*" "" RN_PLAT_CFG "${_rn_cfg_raw}")
    string(STRIP "${RN_PLAT_CFG}" RN_PLAT_CFG)
else()
    set(RN_PLAT_CFG "")
endif()
install(CODE "set(RN_TREE \"${PROJECT_SOURCE_DIR}/relnotes\")")
install(CODE "set(RN_PLAT_CFG \"${RN_PLAT_CFG}\")")
install(CODE [[
  set(_rn_plat "${RN_PLAT_CFG}")
  if(EXISTS "/usr/local/rampart-build")
    file(READ "/usr/local/rampart-build" _rn_raw)
    string(REGEX REPLACE ";.*" "" _rn_plat "${_rn_raw}")
    string(STRIP "${_rn_plat}" _rn_plat)
  endif()
  set(_rn_src "${RN_TREE}/${_rn_plat}.txt")
  set(_rn_dst "$ENV{DESTDIR}${CMAKE_INSTALL_PREFIX}/release-notes.txt")
  if(_rn_plat AND EXISTS "${_rn_src}")
    file(INSTALL "${_rn_src}" DESTINATION "$ENV{DESTDIR}${CMAKE_INSTALL_PREFIX}"
         RENAME "release-notes.txt")
  else()
    file(REMOVE "${_rn_dst}")
    if(NOT _rn_plat)
      message(WARNING "release notes: no /usr/local/rampart-build marker; none installed")
    else()
      message(WARNING "release notes: no relnotes/${_rn_plat}.txt; none installed for this platform")
    endif()
  endif()
]])

if(CYGWIN)
    install(CODE "execute_process( \
        COMMAND ${CMAKE_COMMAND} -E copy \
        \"${PROJECT_SOURCE_DIR}/src/run_tests.ps1\" \
        \"${CMAKE_INSTALL_PREFIX}/\"   \
        )"
    )
    install(CODE "execute_process( \
        COMMAND ${CMAKE_COMMAND} -E copy \
        \"${PROJECT_SOURCE_DIR}/src/run_tests.bat\" \
        \"${CMAKE_INSTALL_PREFIX}/\"   \
        )"
    )
    install(CODE "execute_process( \
        COMMAND ${CMAKE_COMMAND} -E copy \
        \"${PROJECT_SOURCE_DIR}/src/install.bat\" \
        \"${CMAKE_INSTALL_PREFIX}/\"   \
        )"
    )
    install(CODE "execute_process( \
        COMMAND ${CMAKE_COMMAND} -E copy \
        \"${PROJECT_SOURCE_DIR}/src/install.ps1\" \
        \"${CMAKE_INSTALL_PREFIX}/\"   \
        )"
    )
endif()

# unsupported dir
install(
    DIRECTORY ${PROJECT_SOURCE_DIR}/unsupported_extras/
    DESTINATION "${CMAKE_INSTALL_PREFIX}/unsupported_extras"
    # what a demo run in the source tree leaves behind (its user database among it)
    REGEX "/llm-demo/(data|logs|server\\.pid)$" EXCLUDE
)

# include files
install(DIRECTORY DESTINATION "${CMAKE_INSTALL_PREFIX}/include")
install(CODE "execute_process( \
    COMMAND ${CMAKE_COMMAND} -E copy \
    \"${PROJECT_SOURCE_DIR}/src/include/duktape.h\" \
    \"${PROJECT_SOURCE_DIR}/src/include/duk_config.h\" \
    \"${PROJECT_SOURCE_DIR}/src/include/rampart.h\" \
    \"${PROJECT_SOURCE_DIR}/src/include/rp_string.h\" \
    \"${PROJECT_SOURCE_DIR}/src/include/rp_server.h\" \
    \"${CMAKE_INSTALL_PREFIX}/include\"   \
    )"
)

# test files
install(DIRECTORY DESTINATION "${CMAKE_INSTALL_PREFIX}/test")

# CONFIGURE_DEPENDS: re-glob on every build, so a new test file is installed
file(GLOB TEST_FILES CONFIGURE_DEPENDS
    "${CMAKE_SOURCE_DIR}/test/*.js"
    "${CMAKE_SOURCE_DIR}/test/wiki_00"
)

foreach(TEST_FILE ${TEST_FILES})
  install(CODE "execute_process( \
      COMMAND ${CMAKE_COMMAND} -E copy \
      \"${TEST_FILE}\" \
      \"${CMAKE_INSTALL_PREFIX}/test\"   \
      )"
  )
endforeach()

install(CODE "execute_process( \
    COMMAND ${CMAKE_COMMAND} -E copy_directory \
    \"${CMAKE_SOURCE_DIR}/test/convtest\" \
    \"${CMAKE_INSTALL_PREFIX}/test/convtest\"   \
    )"
)

install(CODE "execute_process( \
    COMMAND ${CMAKE_COMMAND} -E copy_directory \
    \"${CMAKE_SOURCE_DIR}/test/treesitter-tests\" \
    \"${CMAKE_INSTALL_PREFIX}/test/treesitter-tests\"   \
    )"
)

install(CODE "execute_process ( \
    COMMAND bash -c \"chmod 777 '${CMAKE_INSTALL_PREFIX}/test'\"
 )"
)

#Rampart License and the texis/rampart-sql license
install(FILES
    "${PROJECT_SOURCE_DIR}/LICENSE"
    "${PROJECT_SOURCE_DIR}/LICENSE-tsal.txt"
    DESTINATION "${CMAKE_INSTALL_PREFIX}"
)

# tsql etc.  Use install(PROGRAMS) rather than `cmake -E copy` so the
# installed mode bits are 755 regardless of the source's perms or the
# invoking shell's umask -- otherwise a build run from a session with
# umask 077 produces 700-root-owned binaries that nothing else can read.
install(PROGRAMS
    "${PROJECT_BINARY_DIR}/extern/texis/apps/tsql"
    "${PROJECT_BINARY_DIR}/extern/texis/apps/metamorph"
    "${PROJECT_BINARY_DIR}/extern/texis/apps/rex"
    "${PROJECT_BINARY_DIR}/extern/texis/apps/addtable"
    "${PROJECT_BINARY_DIR}/extern/texis/apps/kdbfchk"
    "${PROJECT_BINARY_DIR}/extern/texis/apps/texislockd"
    "${PROJECT_BINARY_DIR}/extern/texis/apps/backref"
    DESTINATION "${CMAKE_INSTALL_PREFIX}/bin"
)

# example dirs
install(DIRECTORY DESTINATION "${CMAKE_INSTALL_PREFIX}/examples")
install(CODE "execute_process( \
    COMMAND ${CMAKE_COMMAND} -E copy_directory \
    \"${PROJECT_SOURCE_DIR}/examples\" \
    \"${CMAKE_INSTALL_PREFIX}/examples\"   \
    )"
)

#python stuff

#somehow python file isn't always installed in Python3.11/build/bin
install(CODE "\
    if(NOT EXISTS ${PYTHON_BIN_DIR}/build/bin/python3.${PYTHON_MINOR} )
        if(EXISTS ${PYTHON_BIN_DIR}/python)
            execute_process(COMMAND bash -c \"cp ${PYTHON_BIN_DIR}/python.exe ${PYTHON_BIN_DIR}/build/bin/python3.${PYTHON_MINOR}\")
        elseif(EXISTS ${PYTHON_BIN_DIR}/python.exe)
            execute_process(COMMAND bash -c \"cp ${PYTHON_BIN_DIR}/python ${PYTHON_BIN_DIR}/build/bin/python3.${PYTHON_MINOR}\")
        else()
            message(FATAL_ERROR, \"Could not find the python executable\")
        endif()
    endif()
    "
)


install(CODE "execute_process( \
    COMMAND bash -c \"chmod 755 ${PYTHON_BIN_DIR}/build/bin/python3.${PYTHON_MINOR} \"\
    )"
)
install(CODE "execute_process( \
    COMMAND bash -c \"chmod 755 ${PYTHON_BIN_DIR}/build/bin/pip3 \"\
    )"
)

install(CODE "execute_process( \
    COMMAND bash -c \"mkdir -p \
    '${CMAKE_INSTALL_PREFIX}/modules/python' \"\
    )"
)

install(CODE "execute_process( \
    COMMAND ${CMAKE_COMMAND} -E copy \
    \"${PROJECT_SOURCE_DIR}/src/rebase-python.sh\" \
    \"${CMAKE_INSTALL_PREFIX}/modules/python/\"   \
    )"
)

install(DIRECTORY DESTINATION "${PYTHON_BIN_DIR}/build/lib")

# Only copy python bin/lib if the build is newer than the installed copy.
# This avoids re-copying thousands of files on every 'make install'.
install(CODE "execute_process( \
    COMMAND bash -c \" \
    BUILD='${PYTHON_BIN_DIR}/libpython3.${PYTHON_MINOR}.a'; \
    INSTALLED='${CMAKE_INSTALL_PREFIX}/modules/python/bin/python3'; \
    if [ -f \\\"\\$INSTALLED\\\" ] && [ ! \\\"\\$BUILD\\\" -nt \\\"\\$INSTALLED\\\" ]; then \
        echo 'Python install is up to date -- skipping copy'; \
    else \
        echo 'Copying Python installation...'; \
        cp -a '${PYTHON_BIN_DIR}/build/bin' '${PYTHON_BIN_DIR}/build/lib' '${PYTHON_BIN_DIR}/build/include' \
            '${CMAKE_INSTALL_PREFIX}/modules/python/'; \
        bash '${CMAKE_INSTALL_PREFIX}/modules/python/rebase-python.sh'; \
    fi \
    \" \
    WORKING_DIRECTORY \"${CMAKE_INSTALL_PREFIX}/modules/python\" \
    )"
)

install(CODE "execute_process( \
    COMMAND bash -c \"rm -rf \
    '${CMAKE_INSTALL_PREFIX}/modules/python3-lib' \
    '${CMAKE_INSTALL_PREFIX}/bin/python3r' \
    '${CMAKE_INSTALL_PREFIX}/bin/pip3r' \"\
    )"
)

if(CYGWIN)
    # Use copies instead of symlinks on Cygwin (symlinks may not work on vanilla Windows)
    install(CODE "execute_process( \
        COMMAND bash -c \"cp -a \
        '${CMAKE_INSTALL_PREFIX}/modules/python/lib/python3.${PYTHON_MINOR}' \
        '${CMAKE_INSTALL_PREFIX}/modules/python3-lib' \"\
        )"
    )
else()
    install(CODE "execute_process( \
        COMMAND bash -c \"ln -s \
        python/lib/python3.${PYTHON_MINOR} \
        '${CMAKE_INSTALL_PREFIX}/modules/python3-lib' \"\
        )"
    )
endif()

# pip3r/python3r are static, self-locating wrapper scripts (they find the
# rampart binary and ask it for process.modulesPath), so the same file works
# on every platform, from any prefix, and in both the legacy tarball and
# packages.js installs.  They also default PYTHONUSERBASE to
# ~/.rampart/modules/python3-lib so non-root pip installs land there
# (searched by rampart-python.c).
install(PROGRAMS
    "${PROJECT_SOURCE_DIR}/src/pip3r"
    "${PROJECT_SOURCE_DIR}/src/python3r"
    DESTINATION bin
)


install(CODE "execute_process( \
    COMMAND bash -c \"chmod 755 '${CMAKE_INSTALL_PREFIX}/modules/python/bin/python3.${PYTHON_MINOR}' \"\
    )"
)
install(CODE "execute_process( \
    COMMAND bash -c \"chmod 755 '${CMAKE_INSTALL_PREFIX}/modules/python/bin/pip3' \"\
    )"
)


# web_server, minus files the Mini IDE generates or keeps at run time: AGENTS.md
# and CLAUDE.md, the built docs and search index, its settings (password hash),
# pid files (the server's and the IDE's) and the request/error logs of whatever
# server last ran in the source tree.  file(COPY) keeps symlinks such as
# entry_script.js as links.
set(RP_WS_SRC "${PROJECT_SOURCE_DIR}/web_server")
install(DIRECTORY DESTINATION "${CMAKE_INSTALL_PREFIX}/web_server")
install(CODE "file(COPY \"${RP_WS_SRC}/\" DESTINATION \"${CMAKE_INSTALL_PREFIX}/web_server\"
    REGEX \"^${RP_WS_SRC}/(AGENTS|CLAUDE)\\\\.md$\" EXCLUDE
    REGEX \"^${RP_WS_SRC}/ide/(data|html)/docs$\" EXCLUDE
    REGEX \"^${RP_WS_SRC}/ide/data/ide-settings\\\\.json$\" EXCLUDE
    REGEX \"^${RP_WS_SRC}/(ide/)?[^/]*\\\\.pid$\" EXCLUDE
    REGEX \"^${RP_WS_SRC}/logs/.*\\\\.log.*$\" EXCLUDE
    )"
)

# licenses
install(DIRECTORY DESTINATION "${CMAKE_INSTALL_PREFIX}/licenses")
install(CODE "execute_process( \
    COMMAND ${CMAKE_COMMAND} -E copy_directory \
    \"${PROJECT_SOURCE_DIR}/licenses\" \
    \"${CMAKE_INSTALL_PREFIX}/licenses\"   \
    )"
)
# LICENSE and LICENSE-tsal.txt (top level) are the only copies; drop the
# old duplicates from this or an earlier install
install(CODE "file(REMOVE \
    \"${CMAKE_INSTALL_PREFIX}/licenses/rampart-license.txt\" \
    \"${CMAKE_INSTALL_PREFIX}/licenses/rampart-sql-license.txt\")")

# derivations
install(DIRECTORY DESTINATION "${CMAKE_INSTALL_PREFIX}/derivations")
install(CODE "execute_process( COMMAND bash -c \"cp -a '${PROJECT_SOURCE_DIR}/derivations'/* '${CMAKE_INSTALL_PREFIX}/derivations/'\")" )

if (CMAKE_UID EQUAL 0)
    install(CODE "execute_process ( \
        COMMAND bash -c \"chown -R nobody '${CMAKE_INSTALL_PREFIX}/web_server'\"
      )"
    )
endif()

# Platform-appropriate strip flags.  macOS's strip(1) defaults are too
# aggressive for .so/.dylib loaded via dlopen -- it tries to remove
# globals referenced by the indirect symbol table and fails with
# "symbols referenced by indirect symbol table entries that can't be
# stripped".  `-x` strips local symbols only; `-S` strips debug info.
# On Linux/FreeBSD plain `strip` is fine (default --strip-all keeps
# the dynamic-linker symbols by design for shared objects).
if(APPLE)
    set(RP_STRIP "strip -x -S")
else()
    set(RP_STRIP "strip")
endif()

install(CODE "execute_process(COMMAND ${RP_STRIP} \"${CMAKE_INSTALL_PREFIX}/modules/rampart-cmark.so\")")
install(CODE "execute_process(COMMAND ${RP_STRIP} \"${CMAKE_INSTALL_PREFIX}/modules/rampart-curl.so\")")
install(CODE "execute_process(COMMAND ${RP_STRIP} \"${CMAKE_INSTALL_PREFIX}/modules/rampart-crypto.so\")")
install(CODE "execute_process(COMMAND ${RP_STRIP} \"${CMAKE_INSTALL_PREFIX}/modules/rampart-html.so\")")
install(CODE "execute_process(COMMAND ${RP_STRIP} \"${CMAKE_INSTALL_PREFIX}/modules/rampart-lmdb.so\")")
install(CODE "execute_process(COMMAND ${RP_STRIP} \"${CMAKE_INSTALL_PREFIX}/modules/rampart-net.so\")")
install(CODE "execute_process(COMMAND ${RP_STRIP} \"${CMAKE_INSTALL_PREFIX}/modules/rampart-python.so\")")
install(CODE "execute_process(COMMAND ${RP_STRIP} \"${CMAKE_INSTALL_PREFIX}/modules/rampart-redis.so\")")
install(CODE "execute_process(COMMAND ${RP_STRIP} \"${CMAKE_INSTALL_PREFIX}/modules/rampart-robots.so\")")
install(CODE "execute_process(COMMAND ${RP_STRIP} \"${CMAKE_INSTALL_PREFIX}/modules/rampart-server.so\")")
install(CODE "execute_process(COMMAND ${RP_STRIP} \"${CMAKE_INSTALL_PREFIX}/modules/rampart-sql.so\")")
install(CODE "execute_process(COMMAND ${RP_STRIP} \"${CMAKE_INSTALL_PREFIX}/modules/rampart-almanac.so\")")
install(CODE "execute_process(COMMAND ${RP_STRIP} \"${CMAKE_INSTALL_PREFIX}/modules/rampart-totext.so\")")
install(CODE "execute_process(COMMAND ${RP_STRIP} \"${CMAKE_INSTALL_PREFIX}/modules/rampart-treesitter.so\")")
install(CODE "execute_process(COMMAND ${RP_STRIP} \"${CMAKE_INSTALL_PREFIX}/modules/rampart-nodeshim.so\")")
install(CODE "execute_process(COMMAND ${RP_STRIP} \"${CMAKE_INSTALL_PREFIX}/modules/rampart-whatwg.so\")")
install(CODE "execute_process(COMMAND ${RP_STRIP} \"${CMAKE_INSTALL_PREFIX}/modules/rampart-intl.so\")")
install(CODE "execute_process(COMMAND ${RP_STRIP} \"${CMAKE_INSTALL_PREFIX}/modules/rampart-graphicsmagick.so\")")
install(CODE "execute_process(COMMAND ${RP_STRIP} \"${CMAKE_INSTALL_PREFIX}/bin/rampart\")")
install(CODE "execute_process(COMMAND ${RP_STRIP} \"${CMAKE_INSTALL_PREFIX}/bin/tsql\")")
install(CODE "execute_process(COMMAND ${RP_STRIP} \"${CMAKE_INSTALL_PREFIX}/bin/addtable\")")
install(CODE "execute_process(COMMAND ${RP_STRIP} \"${CMAKE_INSTALL_PREFIX}/bin/kdbfchk\")")
install(CODE "execute_process(COMMAND ${RP_STRIP} \"${CMAKE_INSTALL_PREFIX}/bin/metamorph\")")
install(CODE "execute_process(COMMAND ${RP_STRIP} \"${CMAKE_INSTALL_PREFIX}/bin/rex\")")
install(CODE "execute_process(COMMAND ${RP_STRIP} \"${CMAKE_INSTALL_PREFIX}/bin/texislockd\")")
install(CODE "execute_process(COMMAND ${RP_STRIP} \"${CMAKE_INSTALL_PREFIX}/bin/backref\")")
install(CODE "execute_process(COMMAND ${RP_STRIP} \"${CMAKE_INSTALL_PREFIX}/modules/python/bin/python3\")")

# Bundle MSYS2 runtime DLLs for standalone Windows operation
if(CYGWIN)
    set(MSYS_DLLS
        msys-2.0.dll
        msys-gcc_s-seh-1.dll
        msys-stdc++-6.dll
        msys-z.dll
        msys-intl-8.dll
        msys-iconv-2.dll
        msys-sqlite3-0.dll
    )
    foreach(DLL ${MSYS_DLLS})
        if(EXISTS "/usr/bin/${DLL}")
            install(CODE "execute_process(COMMAND ${CMAKE_COMMAND} -E copy \"/usr/bin/${DLL}\" \"${CMAKE_INSTALL_PREFIX}/bin/${DLL}\")")
        else()
            message(WARNING "MSYS2 DLL not found: /usr/bin/${DLL}")
        endif()
    endforeach()

    # The relocated msys-2.0.dll computes the Cygwin root as two levels
    # up from its location (<prefix>/bin/msys-2.0.dll -> <prefix>/..).
    # POSIX semaphores and shared memory require /dev/shm to exist
    # relative to that root.  Create it so rampart works standalone.
    cmake_path(GET CMAKE_INSTALL_PREFIX PARENT_PATH _MSYS_ROOT)
    install(CODE "execute_process(COMMAND ${CMAKE_COMMAND} -E make_directory \"${_MSYS_ROOT}/dev/shm\")")

    # Bundle MSYS2 CA certificate bundle so HTTPS works standalone.
    # The find_bundle() fallback checks <installdir>/etc/ca-bundle.crt.
    if(EXISTS "/usr/ssl/certs/ca-bundle.crt")
        install(CODE "execute_process(COMMAND ${CMAKE_COMMAND} -E make_directory \"${CMAKE_INSTALL_PREFIX}/etc\")")
        install(CODE "execute_process(COMMAND ${CMAKE_COMMAND} -E copy \"/usr/ssl/certs/ca-bundle.crt\" \"${CMAKE_INSTALL_PREFIX}/etc/ca-bundle.crt\")")
    else()
        message(WARNING "MSYS2 CA bundle not found at /usr/ssl/certs/ca-bundle.crt")
    endif()
endif()
