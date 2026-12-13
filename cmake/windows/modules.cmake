# Modules for the native Windows build; included from build.cmake.
#
# A module is a DLL named rampart-<name>.so (the suffix rampart looks for on
# every platform; LoadLibrary does not mind it), written to build-win/modules,
# one of the places rampart searches.  It links against rampart.exe's import
# library: rampart's API, libdeflate, rp_vecdist and the compat layer all
# resolve from the executable, as the .so modules resolve them from the
# rampart binary on POSIX.
#
# Built: almanac, auth, cmark, crypto, curl, html, lmdb, net, redis,
# robots, server, totext, treesitter, whatwg.  Not yet: nodeshim, sql
# (texis), python, intl (ICU), graphicsmagick.

set(RP_MODULE_DIR ${CMAKE_BINARY_DIR}/modules)

# the JavaScript modules (Node's built-ins, babel, holiday data, ...) go
# beside the compiled ones, as src/CMakeLists.txt mirrors them into build/src
# Copied at build time, per file, so an edited module reaches the build
# tree without a reconfigure (CONFIGURE_DEPENDS picks up added files).
file(GLOB_RECURSE _rp_js_modules CONFIGURE_DEPENDS
     RELATIVE "${CMAKE_SOURCE_DIR}/js_modules" "${CMAKE_SOURCE_DIR}/js_modules/*")
set(_rp_js_outputs)
foreach(_f ${_rp_js_modules})
    add_custom_command(
        OUTPUT  "${RP_MODULE_DIR}/${_f}"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${CMAKE_SOURCE_DIR}/js_modules/${_f}" "${RP_MODULE_DIR}/${_f}"
        DEPENDS "${CMAKE_SOURCE_DIR}/js_modules/${_f}"
        VERBATIM)
    list(APPEND _rp_js_outputs "${RP_MODULE_DIR}/${_f}")
endforeach()
add_custom_target(rampart-js-modules ALL DEPENDS ${_rp_js_outputs})

# CA certificates for TLS (curl, net, server).  rampart takes
# <rampart dir>/etc/ca-bundle.crt first, then falls back to the Windows
# certificate store, which only holds the third-party roots Windows has
# downloaded so far.  For the build tree, use the Mozilla bundle that Git
# for Windows ships; an install should ship one the same way.
get_filename_component(_rp_git_root "${RP_GIT_USR_BIN}/../.." ABSOLUTE)
foreach(_bundle "${_rp_git_root}/ucrt64/etc/ssl/certs/ca-bundle.crt"
                "${_rp_git_root}/mingw64/etc/ssl/certs/ca-bundle.crt")
    if(EXISTS "${_bundle}" AND NOT EXISTS "${CMAKE_BINARY_DIR}/etc/ca-bundle.crt")
        file(COPY "${_bundle}" DESTINATION "${CMAKE_BINARY_DIR}/etc")
    endif()
endforeach()

# rp_module(<name> <sources...>) -- a module target named rampart-<name>
function(rp_module name)
    set(target rampart-${name})
    add_library(${target} SHARED ${ARGN} ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/module.def)
    target_compile_definitions(${target} PRIVATE ${RP_DEFINITIONS})
    target_include_directories(${target} PRIVATE ${RP_INCLUDE_DIRS} ${RP_SRC}/duktape/core)
    target_compile_options(${target} PRIVATE -Wall)
    target_link_libraries(${target} PRIVATE rampart rp_compat_flags pthread)
    # export everything, as a POSIX .so does.  Without this, one dllexport in
    # a linked library (tree-sitter grammars have them) turns off the
    # linker's automatic exports and duk_open_module goes missing.
    target_link_options(${target} PRIVATE -Wl,--export-all-symbols)
    set_target_properties(${target} PROPERTIES
        PREFIX ""
        SUFFIX ".so"
        RUNTIME_OUTPUT_DIRECTORY ${RP_MODULE_DIR}
        LIBRARY_OUTPUT_DIRECTORY ${RP_MODULE_DIR}
        ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/module-implibs)
    set_property(GLOBAL APPEND PROPERTY RP_MODULE_TARGETS ${target})   # for install.cmake
endfunction()

# ---------------------------------------------------------------------------
# vendored libraries the modules use (warnings silenced, as in extern.cmake)

set(_rp_saved_c_flags   "${CMAKE_C_FLAGS}")
set(_rp_saved_cxx_flags "${CMAKE_CXX_FLAGS}")
if(SILENCE_VENDORED_WARNINGS)
    set(CMAKE_C_FLAGS   "${CMAKE_C_FLAGS} -w")
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -w")
endif()

# oniguruma: regular expressions for the server, and the POSIX regcomp()
# API behind the compat layer's <regex.h>
set(BUILD_SHARED_LIBS OFF)
set(ENABLE_POSIX_API ON CACHE BOOL "" FORCE)
add_subdirectory(${RP_EXTERN}/oniguruma ${CMAKE_BINARY_DIR}/extern/oniguruma EXCLUDE_FROM_ALL)
target_compile_definitions(onig PUBLIC ONIG_STATIC)
target_include_directories(onig INTERFACE ${RP_EXTERN}/oniguruma/src)

# tidy-html5 (rampart-html)
set(BUILD_SHARED_LIB OFF CACHE BOOL "" FORCE)
set(SUPPORT_CONSOLE_APP OFF CACHE BOOL "" FORCE)
add_subdirectory(${RP_EXTERN}/tidy-html5 ${CMAKE_BINARY_DIR}/extern/tidy-html5 EXCLUDE_FROM_ALL)

# cmark-gfm (rampart-cmark)
set(CMARK_TESTS  OFF CACHE BOOL "" FORCE)
set(CMARK_SHARED OFF CACHE BOOL "" FORCE)
set(CMARK_STATIC ON  CACHE BOOL "" FORCE)
add_subdirectory(${RP_EXTERN}/cmark-gfm ${CMAKE_BINARY_DIR}/extern/cmark-gfm EXCLUDE_FROM_ALL)

# texis (rampart-sql), which also brings abseil (robotstxt uses it) and re2
set(ABSL_PROPAGATE_CXX_STD ON CACHE BOOL "" FORCE)
set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
# thread identity through C++11 thread_local (2); abseil picks pthread keys
# under MinGW without the headers declaring them
add_compile_definitions(ABSL_FORCE_THREAD_IDENTITY_MODE=2)
# FAISS (the IVFPQ vector index): OpenMP from llvm-mingw (libomp), BLAS from
# the prebuilt OpenBLAS (openblas.cmake: downloaded, delay-loaded)
set(RP_NO_FAISS OFF CACHE INTERNAL "FAISS is built on native Windows")
include(${CMAKE_CURRENT_LIST_DIR}/openblas.cmake)
list(APPEND CMAKE_PREFIX_PATH ${RP_OPENBLAS_DIR})
add_subdirectory(${RP_EXTERN}/faiss ${CMAKE_BINARY_DIR}/extern/faiss EXCLUDE_FROM_ALL)
find_package(OpenMP REQUIRED)     # its target, for rampart-sql (below)
target_compile_options(faiss_ivfpq PRIVATE -w)
# a static library here: not __declspec(dllimport) (impl/platform_macros.h),
# in FAISS and in the texis code using it
target_compile_definitions(faiss_ivfpq PUBLIC FAISS_MAIN_LIB)
# FAISS's file I/O (fopen, mmap, truncate, ...) through the compat layer, as
# the rest of rampart: UTF-8 paths, "/tmp" mapped -- read/write undone, for
# its members of those names (rp_compat_cxx.h)
target_include_directories(faiss_ivfpq PRIVATE ${RP_COMPAT_INC})
target_compile_options(faiss_ivfpq PRIVATE
    "-include${CMAKE_CURRENT_LIST_DIR}/rp_compat_cxx.h" -DRP_CXX_NO_RW)
# every program linking it loads OpenBLAS only when FAISS first calls it
target_link_options(faiss_ivfpq INTERFACE ${RP_OPENBLAS_DELAYLOAD})
# flex and bison, for texis's SQL parser (winflexbison names them win_*)
find_program(BISON_EXECUTABLE NAMES bison win_bison
             PATHS C:/tools/winflexbison ENV WINFLEXBISON NO_CACHE)
find_program(FLEX_EXECUTABLE NAMES flex win_flex
             PATHS C:/tools/winflexbison ENV WINFLEXBISON NO_CACHE)
if(NOT BISON_EXECUTABLE OR NOT FLEX_EXECUTABLE)
    message(FATAL_ERROR "bison and flex are needed for texis: install winflexbison "
                        "(https://github.com/lexxmark/winflexbison) in C:/tools/winflexbison "
                        "or set WINFLEXBISON to its directory")
endif()
set(BISON_EXECUTABLE ${BISON_EXECUTABLE} CACHE FILEPATH "bison executable" FORCE)
set(FLEX_EXECUTABLE  ${FLEX_EXECUTABLE}  CACHE FILEPATH "flex executable" FORCE)
# texis's generator scripts (gensec.sh, genmonochar.sh, ...) are bash with
# awk, sort, tr, cut: run them with Git for Windows' bash and tools, as the
# OpenSSL build uses its sh and perl (git itself too, for gensec.sh)
get_filename_component(_rp_git_root "${RP_GIT_USR_BIN}/../.." ABSOLUTE)
file(TO_NATIVE_PATH "${RP_GIT_USR_BIN}" _rp_git_usr_bin_native)
file(TO_NATIVE_PATH "${_rp_git_root}/cmd" _rp_git_cmd_native)
# (file(GENERATE), so that its date changes only with its text: the texis
# generator steps depend on it)
file(GENERATE OUTPUT ${CMAKE_BINARY_DIR}/txsh.cmd CONTENT
"@echo off\r
rem generated by cmake/windows/modules.cmake: runs a texis generator script\r
set \"PATH=${_rp_git_usr_bin_native};${_rp_git_cmd_native};%PATH%\"\r
\"${_rp_git_usr_bin_native}\\bash.exe\" %*\r
")
set(TEXIS_SH  ${CMAKE_BINARY_DIR}/txsh.cmd)
set(TEXIS_POSIX_WIN ON)     # texis's CMake: build its POSIX sources (shell.c)
set(TEXIS_CAT ${CMAKE_COMMAND} -E cat)
# texis is POSIX C: compiled against the compat layer.  Its libraries end up
# in rampart-sql.so, which must use rampart.exe's copy of the layer (one fd
# table per process), so only the flags are added here; its programs
# (tsql, texislockd, the build-time generators) link a copy below.
# Through rp_texis_posix.h, which hides _WIN32 so that texis compiles its
# POSIX code (see that file).  rampart-sql.c uses it too.
set(RP_TEXIS_POSIX_INC ${CMAKE_CURRENT_LIST_DIR}/texis)
set(RP_TEXIS_C_FLAGS
    "$<$<COMPILE_LANGUAGE:C>:-include${RP_TEXIS_POSIX_INC}/rp_texis_posix.h>")
get_directory_property(_rp_saved_copts COMPILE_OPTIONS)
get_directory_property(_rp_saved_incs  INCLUDE_DIRECTORIES)
add_compile_options(${RP_TEXIS_C_FLAGS} $<$<COMPILE_LANGUAGE:C>:-DRP_TEXIS_AS_CYGWIN>)
include_directories(${RP_COMPAT_INC} ${RP_TEXIS_POSIX_INC})
add_subdirectory(${RP_EXTERN}/texis ${CMAKE_BINARY_DIR}/extern/texis EXCLUDE_FROM_ALL)
set_directory_properties(PROPERTIES COMPILE_OPTIONS "${_rp_saved_copts}"
                                    INCLUDE_DIRECTORIES "${_rp_saved_incs}")
target_compile_definitions(texisapi PRIVATE
    RAMPART_INCLUDE_TEXIS_USERFUNC="${RP_SRC}/duktape/modules/sql-userfunc.c")
# texis's one C++ source that includes its headers (the FAISS glue) gets
# the same view of the platform as its C sources
set_source_files_properties(${RP_EXTERN}/texis/texisapi/vecindex_ivfpq.cpp
    DIRECTORY ${RP_EXTERN}/texis/texisapi
    PROPERTIES COMPILE_OPTIONS "-include;${CMAKE_CURRENT_LIST_DIR}/rp_compat_cxx.h;-DRP_CXX_FAISS;-DRP_CXX_TEXIS_VIEW;-DRP_CXX_NO_RW;-DRP_TEXIS_AS_CYGWIN")
# usearch uses std::is_pod, std::result_of and std::uncaught_exception
# without including <type_traits>/<exception>, relying on other headers
# pulling them in, which current libc++ no longer does
foreach(_t texisapi texisbuild)
    if(TARGET ${_t})
        get_target_property(_srcs ${_t} SOURCES)
        foreach(_s ${_srcs})
            if(_s MATCHES "usearch/c/lib\\.cpp$")
                set_source_files_properties(${_s} DIRECTORY ${RP_EXTERN}/texis/texisapi
                    PROPERTIES COMPILE_OPTIONS "-include;type_traits;-include;exception")
            endif()
        endforeach()
    endif()
endforeach()
foreach(_dir ${RP_EXTERN}/texis/texisapi ${RP_EXTERN}/texis/apps)
    get_property(_tgts DIRECTORY ${_dir} PROPERTY BUILDSYSTEM_TARGETS)
    foreach(_t ${_tgts})
        get_target_property(_type ${_t} TYPE)
        if(_type STREQUAL "EXECUTABLE")
            # (as a property: the targets mix both target_link_libraries forms)
            set_property(TARGET ${_t} APPEND PROPERTY LINK_LIBRARIES rp_compat)
        endif()
    endforeach()
endforeach()

set(ROBOTS_BUILD_TESTS OFF CACHE BOOL "" FORCE)
add_subdirectory(${RP_EXTERN}/robotstxt ${CMAKE_BINARY_DIR}/extern/robotstxt EXCLUDE_FROM_ALL)

# lmdb: plain C with its own Windows support
add_library(rp_lmdb STATIC ${RP_EXTERN}/lmdb/mdb.c ${RP_EXTERN}/lmdb/midl.c)
target_include_directories(rp_lmdb PUBLIC ${RP_EXTERN}/lmdb)

# zlib (extern/zlib, Windows only: POSIX builds use the system's)
set(ZLIB_BUILD_SHARED  OFF CACHE BOOL "" FORCE)
set(ZLIB_BUILD_STATIC  ON  CACHE BOOL "" FORCE)
set(ZLIB_BUILD_TESTING OFF CACHE BOOL "" FORCE)
set(ZLIB_INSTALL       OFF CACHE BOOL "" FORCE)
add_subdirectory(${RP_EXTERN}/zlib ${CMAKE_BINARY_DIR}/extern/zlib EXCLUDE_FROM_ALL)
target_include_directories(zlibstatic INTERFACE ${RP_EXTERN}/zlib ${CMAKE_BINARY_DIR}/extern/zlib)
# for curl's find_package(ZLIB)
if(NOT TARGET ZLIB::ZLIB)
    add_library(ZLIB::ZLIB ALIAS zlibstatic)
endif()
# texis links it by its bare name
add_library(z ALIAS zlibstatic)
set(ZLIB_INCLUDE_DIR "${RP_EXTERN}/zlib" CACHE PATH "" FORCE)
set(ZLIB_LIBRARY "$<TARGET_FILE:zlibstatic>" CACHE STRING "" FORCE)

# nghttp2 and libcurl (rampart-curl); settings as extern/curl.cmake
set(EXTERN_DIR ${RP_EXTERN})
set(OPENSSL_LIB_SSL    ${OPENSSL_BUILD_DIR}/libssl.a)
set(OPENSSL_LIB_CRYPTO ${OPENSSL_BUILD_DIR}/libcrypto.a)
# FindOpenSSL's MinGW branch takes the libraries from these, not from
# OPENSSL_{SSL,CRYPTO}_LIBRARY (which curl.cmake presets)
set(SSL_EAY ${OPENSSL_LIB_SSL}    CACHE FILEPATH "" FORCE)
set(LIB_EAY ${OPENSSL_LIB_CRYPTO} CACHE FILEPATH "" FORCE)
include(${RP_EXTERN}/curl.cmake)
add_dependencies(libcurl_object openssl)     # its sources need OpenSSL's generated headers

# libevhtp_ws (rampart-server): finds libevent, OpenSSL and oniguruma at
# their build-tree paths, which this build keeps
set(LIB_WS32 ws2_32 CACHE STRING "" FORCE)      # its find_library misses llvm-mingw's
add_subdirectory(${RP_EXTERN}/libevhtp_ws ${CMAKE_BINARY_DIR}/extern/libevhtp_ws EXCLUDE_FROM_ALL)
add_dependencies(evhtp_ws openssl event_openssl_static onig)

set(CMAKE_C_FLAGS   "${_rp_saved_c_flags}")
set(CMAKE_CXX_FLAGS "${_rp_saved_cxx_flags}")

# libetpan's MIME parser subset (rampart-totext): POSIX code (mmap, getpid),
# so it is built against the compat layer
add_subdirectory(${RP_EXTERN}/libetpan ${CMAKE_BINARY_DIR}/extern/libetpan EXCLUDE_FROM_ALL)
target_link_libraries(etpan_mime PUBLIC rp_compat_flags)
target_compile_options(etpan_mime PRIVATE -w)
# its WIN32 branches include upstream's win_etpan.h, which the subset leaves
# out: a stand-in that just pulls in the POSIX headers the compat layer has
target_include_directories(etpan_mime PRIVATE ${CMAKE_CURRENT_LIST_DIR}/libetpan)

# ---------------------------------------------------------------------------
# the modules

rp_module(almanac
    ${RP_SRC}/duktape/modules/rampart-almanac.c
    ${RP_SRC}/duktape/modules/almanac.c
    ${RP_SRC}/duktape/modules/astronomy.c)

rp_module(auth ${RP_SRC}/duktape/modules/rampart-auth.c)

# crypto holds the one copy of OpenSSL in the process; server, net and
# curl link against it (as on POSIX), so OpenSSL's global state is shared
rp_module(crypto
    ${RP_SRC}/duktape/modules/rampart-crypto.c
    ${RP_SRC}/duktape/modules/rampart-crypto-passwd.c)
target_compile_options(rampart-crypto PRIVATE -Wno-deprecated-declarations)
target_include_directories(rampart-crypto PRIVATE ${OPENSSL_BUILD_DIR}/include)
target_link_libraries(rampart-crypto PRIVATE
    -Wl,--whole-archive ${OPENSSL_BUILD_DIR}/libssl.a ${OPENSSL_BUILD_DIR}/libcrypto.a -Wl,--no-whole-archive
    ws2_32 gdi32 crypt32 bcrypt)
add_dependencies(rampart-crypto openssl)

rp_module(net ${RP_SRC}/duktape/modules/rampart-net.c)
# no CA directory on Windows; the bundle comes from rp_ca_bundle (the
# Windows certificate store, see find_bundle() in rampart-utils.c)
target_compile_definitions(rampart-net PRIVATE NET_CA_PATH=NULL NET_CA_FILE="")
target_include_directories(rampart-net PRIVATE ${OPENSSL_BUILD_DIR}/include)
target_link_libraries(rampart-net PRIVATE event_openssl_static rampart-crypto ws2_32 dnsapi iphlpapi)

rp_module(server ${RP_SRC}/duktape/modules/rampart-server.c)
target_include_directories(rampart-server PRIVATE
    ${OPENSSL_BUILD_DIR}/include
    ${RP_EXTERN}/libevhtp_ws/include
    ${CMAKE_BINARY_DIR}/extern/libevhtp_ws/include
    ${RP_EXTERN}/libdeflate)
target_link_libraries(rampart-server PRIVATE evhtp_ws event_openssl_static onig rampart-crypto ws2_32)

rp_module(curl ${RP_SRC}/duktape/modules/rampart-curl.c)
target_include_directories(rampart-curl PRIVATE
    ${RP_EXTERN}/curl/include
    ${OPENSSL_BUILD_DIR}/include
    ${CMAKE_BINARY_DIR}/extern/curl/lib)
target_compile_definitions(rampart-curl PRIVATE CURL_STATICLIB)
target_link_libraries(rampart-curl PRIVATE libcurl_static nghttp2_rp rampart-crypto zlibstatic
    ws2_32 crypt32 bcrypt iphlpapi secur32)

rp_module(whatwg ${RP_SRC}/duktape/modules/rampart-whatwg.c)
target_link_libraries(rampart-whatwg PRIVATE zlibstatic)

rp_module(sql ${RP_SRC}/duktape/modules/rampart-sql.c)
# texis's view of the platform, as texis itself was built (struct layouts in
# its headers depend on it); rampart code tests RP_WINDOWS there
target_compile_options(rampart-sql PRIVATE ${RP_TEXIS_C_FLAGS})
target_include_directories(rampart-sql PRIVATE ${RP_TEXIS_POSIX_INC}
    ${CMAKE_BINARY_DIR}/extern/texis/texisapi
    ${CMAKE_BINARY_DIR}/extern/texis
    ${RP_EXTERN}/texis/include
    ${CMAKE_BINARY_DIR}/extern/texis/contrib/jansson-2.12/include)
# libtexisapi.a by path, as src/CMakeLists.txt does: the texisapi target
# would bring rp_vecdist along, which rampart-sql must take from rampart.exe
# FAISS whole-archive, as src/CMakeLists.txt does (its typeinfo-only objects
# must come along), with OpenMP and the delay-loaded OpenBLAS
target_link_libraries(rampart-sql PRIVATE
    -Wl,--whole-archive $<TARGET_FILE:faiss_ivfpq> -Wl,--no-whole-archive
    ${BLAS_LIBRARIES} ${RP_OPENBLAS_DELAYLOAD} OpenMP::OpenMP_CXX)
add_dependencies(rampart-sql faiss_ivfpq)
target_link_libraries(rampart-sql PRIVATE $<TARGET_FILE:texisapi> re2 zlibstatic
    ${CMAKE_BINARY_DIR}/extern/texis/contrib/jansson-2.12/lib/libjansson.a
    ws2_32 psapi)
add_dependencies(rampart-sql texisapi jansson-2.12 texislockd)
# texis starts its lock server from the executable's directory (%EXEDIR%)
set_target_properties(texislockd PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
set_target_properties(rampart-sql PROPERTIES LINKER_LANGUAGE CXX)

include(${CMAKE_CURRENT_LIST_DIR}/tzdata.cmake)
include(${CMAKE_CURRENT_LIST_DIR}/icu.cmake)
rp_module(intl ${RP_SRC}/duktape/modules/rampart-intl.c)
target_link_libraries(rampart-intl PRIVATE icu_i18n icu_uc icu_data)
# BEFORE: tree-sitter's lib/src/unicode/ has its own umachine.h
target_include_directories(rampart-intl BEFORE PRIVATE ${ICU_INCLUDE_DIR})
set_target_properties(rampart-intl PROPERTIES LINKER_LANGUAGE CXX)

include(${CMAKE_CURRENT_LIST_DIR}/python.cmake)
rp_module(python ${RP_SRC}/duktape/modules/rampart-python.c)
target_include_directories(rampart-python BEFORE PRIVATE ${RP_PYTHON_INCLUDE})
# python311.dll: beside rampart.exe (python.cmake)
target_link_libraries(rampart-python PRIVATE ${RP_PYTHON_IMPLIB})

# GraphicsMagick is installed separately by the user (graphicsmagick.cmake)
include(${CMAKE_CURRENT_LIST_DIR}/graphicsmagick.cmake)
rp_module(graphicsmagick ${RP_SRC}/duktape/modules/rampart-graphicsmagick.c)
target_include_directories(rampart-graphicsmagick BEFORE PRIVATE ${RP_GM_INCLUDE})
target_compile_definitions(rampart-graphicsmagick PRIVATE ${RP_GM_DEFINITIONS})
target_link_libraries(rampart-graphicsmagick PRIVATE ${RP_GM_IMPLIBS})

rp_module(nodeshim ${RP_SRC}/duktape/modules/rampart-nodeshim.c)
target_link_libraries(rampart-nodeshim PRIVATE ws2_32 iphlpapi)

rp_module(cmark ${RP_SRC}/duktape/modules/rampart-cmark.c)
target_link_libraries(rampart-cmark PRIVATE
    libcmark-gfm-extensions_static libcmark-gfm_static)
target_include_directories(rampart-cmark PRIVATE
    ${RP_EXTERN}/cmark-gfm/src
    ${CMAKE_BINARY_DIR}/extern/cmark-gfm/src
    ${RP_EXTERN}/cmark-gfm/extensions
    ${CMAKE_BINARY_DIR}/extern/cmark-gfm/extensions)
target_compile_definitions(rampart-cmark PRIVATE
    CMARK_GFM_STATIC_DEFINE CMARK_GFM_EXTENSIONS_STATIC_DEFINE)

rp_module(html ${RP_SRC}/duktape/modules/rampart-html.c)
target_link_libraries(rampart-html PRIVATE tidy-static)
# BEFORE: tidy's lexer.h, not tree-sitter's
target_include_directories(rampart-html BEFORE PRIVATE
    ${RP_EXTERN}/tidy-html5/include
    ${RP_EXTERN}/tidy-html5/src)

rp_module(lmdb ${RP_SRC}/duktape/modules/rampart-lmdb.c)
target_link_libraries(rampart-lmdb PRIVATE rp_lmdb)

rp_module(redis
    ${RP_SRC}/duktape/modules/rampart-redis.c
    ${RP_SRC}/redis/resp_client.c
    ${RP_SRC}/redis/resp_protocol.c)
target_link_libraries(rampart-redis PRIVATE ws2_32)

rp_module(robots
    ${RP_SRC}/duktape/modules/robot-wrapper.cc
    ${RP_SRC}/duktape/modules/rampart-robots.c)
target_link_libraries(rampart-robots PRIVATE robots-static absl::strings absl::base)
target_include_directories(rampart-robots PRIVATE
    ${RP_EXTERN}/robotstxt
    ${RP_SRC}
    ${RP_EXTERN}/texis/thirdparty/abseil-cpp)
# C++14 like robotstxt and abseil (src/CMakeLists.txt sets it globally):
# under C++17 absl::string_view becomes std::string_view and the names no
# longer match the library's
set_target_properties(rampart-robots PROPERTIES LINKER_LANGUAGE CXX CXX_STANDARD 14)

rp_module(totext ${RP_SRC}/duktape/modules/rampart-totext.c)
target_link_libraries(rampart-totext PRIVATE etpan_mime)
target_include_directories(rampart-totext PRIVATE ${RP_EXTERN}/libdeflate)

set(_rp_ts ${RP_EXTERN}/tree-sitter)
set(_rp_ts_grammars
    ${_rp_ts}/tree-sitter-c/src/parser.c
    ${_rp_ts}/tree-sitter-python/src/parser.c
    ${_rp_ts}/tree-sitter-python/src/scanner.c
    ${_rp_ts}/tree-sitter-java/src/parser.c
    ${_rp_ts}/tree-sitter-cpp/src/parser.c
    ${_rp_ts}/tree-sitter-cpp/src/scanner.c
    ${_rp_ts}/tree-sitter-go/src/parser.c
    ${_rp_ts}/tree-sitter-rust/src/parser.c
    ${_rp_ts}/tree-sitter-rust/src/scanner.c
    ${_rp_ts}/tree-sitter-typescript/typescript/src/parser.c
    ${_rp_ts}/tree-sitter-typescript/typescript/src/scanner.c
    ${_rp_ts}/tree-sitter-typescript/tsx/src/parser.c
    ${_rp_ts}/tree-sitter-typescript/tsx/src/scanner.c
    ${_rp_ts}/tree-sitter-c-sharp/src/parser.c
    ${_rp_ts}/tree-sitter-c-sharp/src/scanner.c
    ${_rp_ts}/tree-sitter-ruby/src/parser.c
    ${_rp_ts}/tree-sitter-ruby/src/scanner.c
    ${_rp_ts}/tree-sitter-bash/src/parser.c
    ${_rp_ts}/tree-sitter-bash/src/scanner.c
    ${_rp_ts}/tree-sitter-kotlin/src/parser.c
    ${_rp_ts}/tree-sitter-kotlin/src/scanner.c
    ${_rp_ts}/tree-sitter-php/php_only/src/parser.c
    ${_rp_ts}/tree-sitter-php/php_only/src/scanner.c
    ${_rp_ts}/tree-sitter-swift/src/parser.c
    ${_rp_ts}/tree-sitter-swift/src/scanner.c
    ${_rp_ts}/tree-sitter-lua/src/parser.c
    ${_rp_ts}/tree-sitter-lua/src/scanner.c
    ${_rp_ts}/tree-sitter-dart/src/parser.c
    ${_rp_ts}/tree-sitter-dart/src/scanner.c
    ${_rp_ts}/tree-sitter-scala/src/parser.c
    ${_rp_ts}/tree-sitter-scala/src/scanner.c
    ${_rp_ts}/tree-sitter-elixir/src/parser.c
    ${_rp_ts}/tree-sitter-elixir/src/scanner.c
    ${_rp_ts}/tree-sitter-haskell/src/parser.c
    ${_rp_ts}/tree-sitter-haskell/src/scanner.c
    ${_rp_ts}/tree-sitter-ocaml/grammars/ocaml/src/parser.c
    ${_rp_ts}/tree-sitter-ocaml/grammars/ocaml/src/scanner.c
    ${_rp_ts}/tree-sitter-css/src/parser.c
    ${_rp_ts}/tree-sitter-css/src/scanner.c
    ${_rp_ts}/tree-sitter-toml/src/parser.c
    ${_rp_ts}/tree-sitter-toml/src/scanner.c
    ${_rp_ts}/tree-sitter-yaml/src/parser.c
    ${_rp_ts}/tree-sitter-yaml/src/scanner.cc
    ${_rp_ts}/tree-sitter-markdown/tree-sitter-markdown/src/parser.c
    ${_rp_ts}/tree-sitter-markdown/tree-sitter-markdown/src/scanner.c
    ${_rp_ts}/tree-sitter-markdown/tree-sitter-markdown-inline/src/parser.c
    ${_rp_ts}/tree-sitter-markdown/tree-sitter-markdown-inline/src/scanner.c)
# the grammars are generated tables, built without the compat layer
add_library(rp_ts_grammars STATIC ${_rp_ts_grammars})
target_include_directories(rp_ts_grammars PRIVATE
    ${_rp_ts}/lib/include
    ${_rp_ts}/tree-sitter-yaml/src)
set_target_properties(rp_ts_grammars PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_compile_options(rp_ts_grammars PRIVATE -w)
rp_module(treesitter ${RP_SRC}/duktape/modules/rampart-treesitter.c)
target_link_libraries(rampart-treesitter PRIVATE rp_ts_grammars onig)
set_target_properties(rampart-treesitter PROPERTIES LINKER_LANGUAGE CXX)
