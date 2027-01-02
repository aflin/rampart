# GraphicsMagick for rampart-graphicsmagick, built without GPL or LGPL parts.
#
# rampart-graphicsmagick.so does not link GraphicsMagick.  When it is first
# used it opens the system's GraphicsMagick if one is installed, and
# otherwise the library built here, lib/libGraphicsMagick-rampart.so, which
# needs nothing but libc and libm.  See README.rampart for what is in it,
# what is left out and the licences.
#
# Everything is built as a static, position-independent archive into one
# private prefix, then linked into a single shared library that exports
# only the functions the module calls (RP_GM_FN() lines of
# src/duktape/modules/rampart-graphicsmagick-lib.h).  The image libraries'
# own symbols stay inside it, so they cannot meet another zlib, libpng or
# FreeType loaded into the same process.
#
# Each library is an ExternalProject: their CMake files define clashing
# targets and options, and GraphicsMagick and libwebp are built with their
# configure scripts (libwebp's CMake file needs a newer CMake than rampart
# does).  Not used on native Windows (cmake/windows/graphicsmagick.cmake).

include(ExternalProject)
include(CheckCCompilerFlag)

set(GM_SRC    ${CMAKE_CURRENT_SOURCE_DIR})
set(GM_WORK   ${CMAKE_CURRENT_BINARY_DIR})
set(GM_PREFIX ${GM_WORK}/prefix)
set(GM_LIBDIR ${GM_PREFIX}/lib)

find_program(MAKE_EXE NAMES gmake make)
include(ProcessorCount)
ProcessorCount(_GM_NPROC)
if(_GM_NPROC EQUAL 0)
    set(_GM_NPROC 2)
endif()

# Flags for every part.  Hidden visibility for the image libraries (not
# GraphicsMagick: the export list below picks from its public functions).
set(_GM_CFLAGS "-O2 -fPIC")
if(SILENCE_VENDORED_WARNINGS)
    set(_GM_CFLAGS "${_GM_CFLAGS} -w")
endif()
if(APPLE)
    # as the rest of rampart: see the top CMakeLists.txt
    if(CMAKE_HOST_SYSTEM_PROCESSOR STREQUAL "arm64")
        set(_GM_CFLAGS "${_GM_CFLAGS} -mmacosx-version-min=11.0 -arch arm64")
    else()
        set(_GM_CFLAGS "${_GM_CFLAGS} -arch x86_64 -mmacosx-version-min=11.0")
    endif()
    # the configure scripts run the compiler CMake found by its full path,
    # which does not look up the SDK by itself
    if(CMAKE_OSX_SYSROOT)
        set(_GM_CFLAGS "${_GM_CFLAGS} -isysroot ${CMAKE_OSX_SYSROOT}")
    endif()
endif()
set(_GM_DELEGATE_CFLAGS "${_GM_CFLAGS} -fvisibility=hidden")

# keep the build directory out of GraphicsMagick's assert() messages
check_c_compiler_flag("-ffile-prefix-map=/a=/b" RP_GM_HAVE_FILE_PREFIX_MAP)
set(_GM_GM_CFLAGS "${_GM_CFLAGS}")
if(RP_GM_HAVE_FILE_PREFIX_MAP)
    set(_GM_GM_CFLAGS "${_GM_GM_CFLAGS} -ffile-prefix-map=${GM_SRC}/GraphicsMagick=GraphicsMagick")
endif()

# libjpeg-turbo's x86 SIMD code is assembler and needs nasm (or yasm)
if(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|amd64|AMD64|i[3-6]86")
    find_program(RP_GM_NASM NAMES nasm yasm)
    if(NOT RP_GM_NASM)
        message(WARNING "nasm not found: the bundled GraphicsMagick reads and "
                        "writes JPEG without SIMD (several times slower). "
                        "Install nasm and configure again.")
    endif()
endif()

# --- the image libraries -----------------------------------------------------

set(_GM_CMAKE_ARGS
    -DCMAKE_BUILD_TYPE=Release
    -DCMAKE_C_COMPILER=${CMAKE_C_COMPILER}
    -DCMAKE_C_FLAGS=${_GM_DELEGATE_CFLAGS}
    -DCMAKE_INSTALL_PREFIX=${GM_PREFIX}
    -DCMAKE_INSTALL_LIBDIR=lib
    -DCMAKE_POSITION_INDEPENDENT_CODE=ON
    -DBUILD_SHARED_LIBS=OFF
    # find the libraries built here, never the system's
    -DCMAKE_PREFIX_PATH=${GM_PREFIX}
    -DCMAKE_FIND_USE_PACKAGE_REGISTRY=OFF
    -DCMAKE_FIND_USE_SYSTEM_PACKAGE_REGISTRY=OFF
    -DZLIB_ROOT=${GM_PREFIX}
    -DZLIB_LIBRARY=${GM_LIBDIR}/libz.a
    -DZLIB_INCLUDE_DIR=${GM_PREFIX}/include
)

function(rp_gm_cmake_part name srcdir archive)
    ExternalProject_Add(${name}
        PREFIX            ${GM_WORK}/${name}
        SOURCE_DIR        ${srcdir}
        BINARY_DIR        ${GM_WORK}/${name}/build
        CMAKE_ARGS        ${_GM_CMAKE_ARGS} ${ARGN}
        LOG_CONFIGURE     1
        LOG_BUILD         1
        LOG_INSTALL       1
        BUILD_BYPRODUCTS  ${GM_LIBDIR}/${archive}
    )
endfunction()

# zlib: rampart's vendored copy (extern/zlib), private to this library
rp_gm_cmake_part(rp_gm_zlib ${EXTERN_DIR}/zlib libz.a
    -DZLIB_BUILD_SHARED=OFF -DZLIB_BUILD_STATIC=ON -DZLIB_BUILD_TESTING=OFF)

rp_gm_cmake_part(rp_gm_jpeg ${GM_SRC}/libjpeg-turbo libjpeg.a
    -DENABLE_SHARED=OFF -DENABLE_STATIC=ON -DWITH_TURBOJPEG=OFF
    -DWITH_TOOLS=OFF -DWITH_TESTS=OFF -DWITH_JAVA=OFF -DWITH_FUZZ=OFF)

rp_gm_cmake_part(rp_gm_png ${GM_SRC}/libpng libpng16.a
    -DPNG_SHARED=OFF -DPNG_STATIC=ON -DPNG_TESTS=OFF -DPNG_TOOLS=OFF
    -DPNG_FRAMEWORK=OFF)
add_dependencies(rp_gm_png rp_gm_zlib)

# TIFF with its built-in codecs, zlib and JPEG: no jbig (GPL), lzma, zstd,
# lerc, libdeflate or webp
rp_gm_cmake_part(rp_gm_tiff ${GM_SRC}/tiff libtiff.a
    -Dtiff-tools=OFF -Dtiff-tests=OFF -Dtiff-contrib=OFF -Dtiff-docs=OFF
    -Dtiff-opengl=OFF -Dtiff-cxx=OFF
    -Djbig=OFF -Dlzma=OFF -Dzstd=OFF -Dwebp=OFF -Dlerc=OFF -Dlibdeflate=OFF
    -Djpeg12=OFF -Dzlib=ON -Djpeg=ON
    -DJPEG_LIBRARY=${GM_LIBDIR}/libjpeg.a -DJPEG_INCLUDE_DIR=${GM_PREFIX}/include)
add_dependencies(rp_gm_tiff rp_gm_zlib rp_gm_jpeg)

# lcms2 without its fast-float and threaded plug-ins (GPL-3; not vendored)
rp_gm_cmake_part(rp_gm_lcms2 ${GM_SRC}/lcms2 liblcms2.a
    -DLCMS2_BUILD_SHARED=OFF -DLCMS2_BUILD_STATIC=ON
    -DLCMS2_BUILD_TOOLS=OFF -DLCMS2_BUILD_TESTS=OFF
    -DLCMS2_WITH_JPEG=OFF -DLCMS2_WITH_TIFF=OFF -DLCMS2_WITH_ZLIB=OFF
    -DLCMS2_WITH_FASTFLOAT=OFF -DLCMS2_WITH_THREADED_PLUGIN=OFF)

rp_gm_cmake_part(rp_gm_freetype ${GM_SRC}/freetype libfreetype.a
    -DFT_DISABLE_BZIP2=ON -DFT_DISABLE_HARFBUZZ=ON -DFT_DISABLE_BROTLI=ON
    -DFT_REQUIRE_ZLIB=ON -DFT_REQUIRE_PNG=ON
    -DPNG_LIBRARY=${GM_LIBDIR}/libpng16.a -DPNG_PNG_INCLUDE_DIR=${GM_PREFIX}/include)
add_dependencies(rp_gm_freetype rp_gm_zlib rp_gm_png)

# libwebp: the library directories only (no tools, so no image libraries)
ExternalProject_Add(rp_gm_webp
    PREFIX            ${GM_WORK}/rp_gm_webp
    SOURCE_DIR        ${GM_SRC}/libwebp
    BINARY_DIR        ${GM_WORK}/rp_gm_webp/build
    CONFIGURE_COMMAND ${CMAKE_COMMAND} -E env
                        "CC=${CMAKE_C_COMPILER}"
                        "CFLAGS=${_GM_DELEGATE_CFLAGS}"
                        ${GM_SRC}/libwebp/configure
                        --prefix=${GM_PREFIX} --libdir=${GM_LIBDIR}
                        --disable-shared --enable-static --with-pic
                        --disable-dependency-tracking
                        --enable-libwebpmux --disable-libwebpdemux
                        --disable-libwebpdecoder --disable-libwebpextras
                        --disable-gl --disable-sdl --disable-png
                        --disable-jpeg --disable-tiff --disable-gif
                        --disable-wic
    BUILD_COMMAND     ${MAKE_EXE} -j${_GM_NPROC} -C sharpyuv
              COMMAND ${MAKE_EXE} -j${_GM_NPROC} -C src
    INSTALL_COMMAND   ${MAKE_EXE} -C sharpyuv install
              COMMAND ${MAKE_EXE} -C src install
    LOG_CONFIGURE     1
    LOG_BUILD         1
    LOG_INSTALL       1
    BUILD_BYPRODUCTS  ${GM_LIBDIR}/libwebp.a ${GM_LIBDIR}/libwebpmux.a
                      ${GM_LIBDIR}/libsharpyuv.a
)

# --- GraphicsMagick ----------------------------------------------------------
#
# Q16, as the module's headers and every system build it can load.  Coders
# built in (no libltdl).  Every optional library is named, on or off:
# configure otherwise takes what the build machine happens to have.
#
# The prefix is a place that does not exist.  GraphicsMagick reads its
# configuration files (delegates.mgk, which names programs to run; type.mgk,
# the fonts) from there, so it finds none and runs no outside program.  An
# "uninstalled" build (--disable-installed) would look for them in the
# current directory.  MAGICK_CONFIGURE_PATH still names a directory to use.
set(GM_BUILD ${GM_WORK}/rp_gm_graphicsmagick/build)
ExternalProject_Add(rp_gm_graphicsmagick
    PREFIX            ${GM_WORK}/rp_gm_graphicsmagick
    SOURCE_DIR        ${GM_SRC}/GraphicsMagick
    BINARY_DIR        ${GM_BUILD}
    CONFIGURE_COMMAND ${CMAKE_COMMAND} -E env
                        "CC=${CMAKE_C_COMPILER}"
                        "CFLAGS=${_GM_GM_CFLAGS}"
                        "CPPFLAGS=-I${GM_PREFIX}/include -I${GM_PREFIX}/include/freetype2"
                        "LDFLAGS=-L${GM_LIBDIR}"
                        "PKG_CONFIG_LIBDIR=${GM_LIBDIR}/pkgconfig"
                        "PKG_CONFIG_PATH="
                        ${GM_SRC}/GraphicsMagick/configure
                        --prefix=/nonexistent/rampart-graphicsmagick
                        --disable-shared --enable-static --with-pic
                        --with-quantum-depth=16 --without-modules
                        --disable-openmp --disable-dependency-tracking
                        --without-magick-plus-plus --without-perl
                        --without-x --without-gs --without-fpx
                        --without-jbig --without-heif --without-jp2
                        --without-jxl --without-lzma --without-zstd
                        --without-bzlib --without-wmf --without-xml
                        --without-libzip --without-trio --without-gdi32
                        --with-zlib --with-jpeg --with-png --with-tiff
                        --with-webp --with-lcms2 --with-ttf
    BUILD_COMMAND     ${MAKE_EXE} -j${_GM_NPROC}
                        magick/libGraphicsMagick.la wand/libGraphicsMagickWand.la
    # the public headers, for the module
    INSTALL_COMMAND   ${MAKE_EXE} topincludedir=${GM_PREFIX}/include/GraphicsMagick
                        install-magickincHEADERS install-wandincHEADERS
                        magick-install-data-local
    LOG_CONFIGURE     1
    LOG_BUILD         1
    LOG_INSTALL       1
    BUILD_BYPRODUCTS  ${GM_BUILD}/magick/.libs/libGraphicsMagick.a
                      ${GM_BUILD}/wand/.libs/libGraphicsMagickWand.a
)
add_dependencies(rp_gm_graphicsmagick
    rp_gm_zlib rp_gm_jpeg rp_gm_png rp_gm_tiff rp_gm_lcms2 rp_gm_freetype rp_gm_webp)

# the headers rampart-graphicsmagick.c is compiled with
set(RP_GM_INCLUDE_DIR ${GM_PREFIX}/include/GraphicsMagick CACHE INTERNAL "")

# --- the one shared library --------------------------------------------------

# the functions to export: the module's own list
file(READ ${CMAKE_SOURCE_DIR}/src/duktape/modules/rampart-graphicsmagick-lib.h _gm_hdr)
string(REGEX MATCHALL "RP_GM_FN\\([A-Z][A-Za-z0-9_]+\\)" _gm_fn_calls "${_gm_hdr}")
set(_gm_fns "")
foreach(_l ${_gm_fn_calls})
    string(REGEX REPLACE "RP_GM_FN\\(([A-Za-z0-9_]+)\\)" "\\1" _f "${_l}")
    list(APPEND _gm_fns ${_f})
endforeach()
list(LENGTH _gm_fns _gm_nfns)
if(_gm_nfns LESS 10)
    message(FATAL_ERROR "no function list read from rampart-graphicsmagick-lib.h")
endif()

# Each is named to the linker as wanted (-u), which pulls it and all it
# needs out of the archives, and as exported; everything else stays local.
set(_gm_link_opts "")
if(APPLE)
    set(_gm_exports ${GM_WORK}/rp_gm_exports.txt)
    set(_gm_text "")
    foreach(_f ${_gm_fns})
        set(_gm_text "${_gm_text}_${_f}\n")
        list(APPEND _gm_link_opts "-Wl,-u,_${_f}")
    endforeach()
    file(WRITE ${_gm_exports} "${_gm_text}")
    list(APPEND _gm_link_opts "-Wl,-exported_symbols_list,${_gm_exports}")
else()
    set(_gm_exports ${GM_WORK}/rp_gm_exports.map)
    set(_gm_text "{\n  global:\n")
    foreach(_f ${_gm_fns})
        set(_gm_text "${_gm_text}    ${_f};\n")
        list(APPEND _gm_link_opts "-Wl,-u,${_f}")
    endforeach()
    set(_gm_text "${_gm_text}  local:\n    *;\n};\n")
    file(WRITE ${_gm_exports} "${_gm_text}")
    # -Bsymbolic: its own calls bind to itself, whatever else is loaded
    list(APPEND _gm_link_opts "-Wl,--version-script=${_gm_exports}"
                              "-Wl,-Bsymbolic" "-Wl,--no-undefined")
endif()

file(WRITE ${GM_WORK}/rp_gm_empty.c
     "/* libGraphicsMagick-rampart is linked from archives (extern/graphicsmagick) */\n")

add_library(rp_gm_lib SHARED ${GM_WORK}/rp_gm_empty.c)
add_dependencies(rp_gm_lib rp_gm_graphicsmagick)
set_target_properties(rp_gm_lib PROPERTIES
    OUTPUT_NAME "GraphicsMagick-rampart"
    SUFFIX ".so"                 # on macOS too, as rampart's modules are
    # beside the modules in the build tree; installed to <prefix>/lib
    LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/src
    LINK_DEPENDS "${_gm_exports}"
)
# its configuration files go beside it (graphicsmagick-rampart/): the module
# points the library there.  See config-rampart/delegates.mgk.
set(RP_GM_CONFIG_SRC ${GM_SRC}/config-rampart CACHE INTERNAL "")
add_custom_command(TARGET rp_gm_lib POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory
            ${GM_SRC}/config-rampart ${CMAKE_BINARY_DIR}/src/graphicsmagick-rampart)
find_package(Threads REQUIRED)
# archives by full path, so a system library of the same name is never taken
target_link_libraries(rp_gm_lib PRIVATE
    ${_gm_link_opts}
    ${GM_BUILD}/wand/.libs/libGraphicsMagickWand.a
    ${GM_BUILD}/magick/.libs/libGraphicsMagick.a
    ${GM_LIBDIR}/libtiff.a
    ${GM_LIBDIR}/libwebpmux.a
    ${GM_LIBDIR}/libwebp.a
    ${GM_LIBDIR}/libsharpyuv.a
    ${GM_LIBDIR}/libfreetype.a
    ${GM_LIBDIR}/libpng16.a
    ${GM_LIBDIR}/libjpeg.a
    ${GM_LIBDIR}/liblcms2.a
    ${GM_LIBDIR}/libz.a
    m Threads::Threads
)
