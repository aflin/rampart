# GraphicsMagick for rampart-graphicsmagick, native Windows.
#
# As on the other platforms, GraphicsMagick itself is not shipped with
# rampart (its delegate libraries bring their own licenses): the module
# links CORE_RL_magick_.dll and CORE_RL_wand_.dll, which the user installs
# separately -- the official Windows build, "GraphicsMagick-<ver>-Q16-win64-
# dll.exe", which puts its directory on PATH.  When they are missing,
# loading the module fails and rampart-gm.js says how to install them.
#
# Building needs no GraphicsMagick binaries:
#   - headers: from the matching source release, downloaded once at
#     configure time and checked against a pinned SHA-256 (only magick/*.h
#     and wand/*.h are used), plus a magick_config.h written here;
#   - import libraries: made with llvm-dlltool from graphicsmagick/*.def,
#     the export tables of the official 1.3.46 Q16 x64 DLLs (gendef).
#
# The official build is MSVC with the UCRT, the C runtime rampart uses, and
# needs the Visual C++ 2015-2022 redistributable (vcruntime140, vcomp140).
#
# Q16: QuantumDepth must match the installed DLLs, so the Q8 build will not
# work with this module.
#
# Offline: set RP_GM_TARBALL to a local copy of the source .tar.xz.
# Updating: change the version, URL and hash together, and regenerate the
#   .def files from the new DLLs (gendef CORE_RL_magick_.dll CORE_RL_wand_.dll).

set(RP_GM_VERSION 1.3.46)
set(RP_GM_URL
    "https://sourceforge.net/projects/graphicsmagick/files/graphicsmagick/${RP_GM_VERSION}/GraphicsMagick-${RP_GM_VERSION}.tar.xz/download")
set(RP_GM_SHA256 c7c706a505e9c6c3764156bb94a0c9644d79131785df15a89c9f8721d1abd061)

set(RP_GM_TARBALL "" CACHE FILEPATH "Local GraphicsMagick source .tar.xz (instead of downloading it)")

set(_gm_dl ${CMAKE_BINARY_DIR}/downloads)
set(_gm_tar ${_gm_dl}/GraphicsMagick-${RP_GM_VERSION}.tar.xz)
set(_gm_dir ${CMAKE_BINARY_DIR}/extern/graphicsmagick)
set(_gm_stamp ${_gm_dir}/.graphicsmagick-${RP_GM_VERSION})
set(_gm_defs ${CMAKE_CURRENT_LIST_DIR}/graphicsmagick)

if(NOT EXISTS ${_gm_stamp})
    if(RP_GM_TARBALL)
        set(_gm_tar ${RP_GM_TARBALL})
    else()
        message(STATUS "Downloading GraphicsMagick ${RP_GM_VERSION} source (headers only are used)")
        file(DOWNLOAD ${RP_GM_URL} ${_gm_tar}
             EXPECTED_HASH SHA256=${RP_GM_SHA256}
             STATUS _gm_status TLS_VERIFY ON)
        list(GET _gm_status 0 _gm_code)
        if(NOT _gm_code EQUAL 0)
            list(GET _gm_status 1 _gm_msg)
            file(REMOVE ${_gm_tar})
            message(FATAL_ERROR "GraphicsMagick download failed: ${_gm_msg}\n"
                    "Download ${RP_GM_URL} yourself and set RP_GM_TARBALL to it.")
        endif()
    endif()
    file(REMOVE_RECURSE ${_gm_dir})
    file(ARCHIVE_EXTRACT INPUT ${_gm_tar} DESTINATION ${_gm_dir}/src
         PATTERNS "GraphicsMagick-${RP_GM_VERSION}/magick/*.h"
                  "GraphicsMagick-${RP_GM_VERSION}/wand/*.h")
    file(RENAME ${_gm_dir}/src/GraphicsMagick-${RP_GM_VERSION} ${_gm_dir}/include)
    file(REMOVE_RECURSE ${_gm_dir}/src)
    # what configure writes from magick_config_api.h.in for an installed
    # GraphicsMagick: the only setting <magick/api.h> needs
    file(WRITE ${_gm_dir}/include/magick/magick_config.h
         "/* GraphicsMagick ${RP_GM_VERSION} Q16, official Windows build (graphicsmagick.cmake) */\n"
         "#define QuantumDepth 16\n")

    get_filename_component(_gm_ccdir ${CMAKE_C_COMPILER} DIRECTORY)
    find_program(_gm_dlltool NAMES llvm-dlltool dlltool HINTS ${_gm_ccdir} REQUIRED NO_CACHE)
    file(MAKE_DIRECTORY ${_gm_dir}/lib)
    foreach(_gm_lib CORE_RL_magick_ CORE_RL_wand_)
        execute_process(
            COMMAND ${_gm_dlltool} -m i386:x86-64 -D ${_gm_lib}.dll
                    -d ${_gm_defs}/${_gm_lib}.def
                    -l ${_gm_dir}/lib/lib${_gm_lib}.dll.a
            RESULT_VARIABLE _gm_rc)
        if(NOT _gm_rc EQUAL 0)
            message(FATAL_ERROR "could not make the ${_gm_lib} import library (${_gm_dlltool})")
        endif()
    endforeach()
    file(WRITE ${_gm_stamp} "GraphicsMagick ${RP_GM_VERSION}\n")
endif()

set(RP_GM_INCLUDE ${_gm_dir}/include)
set(RP_GM_IMPLIBS ${_gm_dir}/lib/libCORE_RL_wand_.dll.a ${_gm_dir}/lib/libCORE_RL_magick_.dll.a)
# <magick/common.h>: on Windows (<magick/api.h> sets MSWINDOWS), _MT with
# _DLL makes MagickExport __declspec(dllimport), as for an MSVC client of
# the DLL build
set(RP_GM_DEFINITIONS _MT _DLL)
