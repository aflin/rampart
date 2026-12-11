# OpenBLAS for FAISS (the IVFPQ vector index in rampart-sql), native Windows.
#
# The prebuilt Windows x64 release from OpenMathLib (BSD-3-Clause; the DLL
# carries the gfortran runtime, GPL-3 with the GCC Runtime Library
# Exception), downloaded once at configure time and checked against a
# pinned SHA-256.  libopenblas.dll goes beside rampart.exe.
#
# It is linked delay-loaded (-Wl,--delayload=libopenblas.dll): loading
# rampart-sql does not load it (nor start its threads); the first IVFPQ
# use does, after texis_vec_blas_probe() has checked it is there -- as on
# Linux, where rampart-sql dlopens libopenblas on first use.
#
# Offline: set RP_OPENBLAS_ZIP to a local copy of the zip.
# Updating: change the version, URL and hash together
#   (https://github.com/OpenMathLib/OpenBLAS/releases, the -x64.zip: 32-bit
#   BLAS integers, which FAISS uses -- not -x64-64).

set(RP_OPENBLAS_VERSION 0.3.34)
set(RP_OPENBLAS_URL
    "https://github.com/OpenMathLib/OpenBLAS/releases/download/v${RP_OPENBLAS_VERSION}/OpenBLAS-${RP_OPENBLAS_VERSION}-x64.zip")
set(RP_OPENBLAS_SHA256 e9cb6134541f36c27346d5fc5995652f060fba227cebbbabcbda5a5a44d7c76b)

set(RP_OPENBLAS_ZIP "" CACHE FILEPATH "Local OpenBLAS Windows x64 zip (instead of downloading it)")

set(_ob_dl ${CMAKE_BINARY_DIR}/downloads)
set(_ob_zip ${_ob_dl}/OpenBLAS-${RP_OPENBLAS_VERSION}-x64.zip)
set(RP_OPENBLAS_DIR ${CMAKE_BINARY_DIR}/extern/openblas)
set(_ob_stamp ${RP_OPENBLAS_DIR}/.openblas-${RP_OPENBLAS_VERSION})

if(NOT EXISTS ${_ob_stamp})
    if(RP_OPENBLAS_ZIP)
        set(_ob_zip ${RP_OPENBLAS_ZIP})
    else()
        message(STATUS "Downloading OpenBLAS ${RP_OPENBLAS_VERSION} (40 MB)")
        file(DOWNLOAD ${RP_OPENBLAS_URL} ${_ob_zip}
             EXPECTED_HASH SHA256=${RP_OPENBLAS_SHA256}
             STATUS _ob_status TLS_VERIFY ON)
        list(GET _ob_status 0 _ob_code)
        if(NOT _ob_code EQUAL 0)
            list(GET _ob_status 1 _ob_msg)
            file(REMOVE ${_ob_zip})
            message(FATAL_ERROR "OpenBLAS download failed: ${_ob_msg}\n"
                    "Download ${RP_OPENBLAS_URL} yourself and set RP_OPENBLAS_ZIP to it.")
        endif()
    endif()
    file(REMOVE_RECURSE ${RP_OPENBLAS_DIR})
    # the DLL, its import library and the headers (not the 60 MB static libs)
    file(ARCHIVE_EXTRACT INPUT ${_ob_zip} DESTINATION ${RP_OPENBLAS_DIR}
         PATTERNS "bin/libopenblas.dll" "lib/libopenblas.def" "include/*")
    # The release's own import library comes from GNU dlltool, whose
    # import objects lld cannot delay-load; make one from the .def file
    get_filename_component(_ob_ccdir ${CMAKE_C_COMPILER} DIRECTORY)
    find_program(_ob_dlltool NAMES llvm-dlltool dlltool HINTS ${_ob_ccdir} REQUIRED NO_CACHE)
    execute_process(
        COMMAND ${_ob_dlltool} -m i386:x86-64 -D libopenblas.dll
                -d ${RP_OPENBLAS_DIR}/lib/libopenblas.def
                -l ${RP_OPENBLAS_DIR}/lib/libopenblas.dll.a
        RESULT_VARIABLE _ob_rc)
    if(NOT _ob_rc EQUAL 0)
        message(FATAL_ERROR "could not make the OpenBLAS import library (${_ob_dlltool})")
    endif()
    file(WRITE ${_ob_stamp} "OpenBLAS ${RP_OPENBLAS_VERSION}\n")
endif()

file(COPY ${RP_OPENBLAS_DIR}/bin/libopenblas.dll DESTINATION ${CMAKE_BINARY_DIR})

# what FAISS's find_package(BLAS) would have found
set(BLAS_FOUND TRUE)
set(BLAS_LIBRARIES ${RP_OPENBLAS_DIR}/lib/libopenblas.dll.a)
set(RP_OPENBLAS_DELAYLOAD -Wl,--delayload=libopenblas.dll -ldelayimp)
