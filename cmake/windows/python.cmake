# Python for rampart-python, native Windows.
#
# Wheels' extension modules (.pyd) link against python311.dll / python3.dll
# by name and against the Microsoft C runtime (vcruntime140.dll): to load
# standard win_amd64 wheels, rampart uses the official, MSVC-built CPython
# DLLs rather than embedding its own build.  They come from the Python
# Software Foundation's NuGet package `python' -- the complete Windows build
# (interpreter, Lib, DLLs, include, libs, pip via ensurepip) -- downloaded
# once at configure time and checked against a pinned SHA-256, laid out in
# modules/python (python.exe, python311.dll, Lib/, DLLs/, ...).
#
# rampart-python imports python311.dll (it cannot be delay-loaded: the C API
# exports data, Py_None and the type objects), so the runtime DLLs are also
# copied beside rampart.exe, where Windows looks first; a .pyd that asks for
# python311.dll by name then gets that same, already loaded instance.
# python.exe in modules/python (python3r, pip3r) uses its own copies.
#
# Offline: set RP_PYTHON_NUPKG to a local copy of the package.
# Updating: change the version and hash together
#   (https://www.nuget.org/packages/python; 3.11.9 is the last 3.11 release
#   with Windows binaries).

set(RP_PYTHON_VERSION 3.11.9)
set(RP_PYTHON_URL "https://api.nuget.org/v3-flatcontainer/python/${RP_PYTHON_VERSION}/python.${RP_PYTHON_VERSION}.nupkg")
set(RP_PYTHON_SHA256 9283876d58c017e0e846f95b490da3bca0fc0a6ee1134b2870677cfb7eec3c67)

set(RP_PYTHON_NUPKG "" CACHE FILEPATH "Local python.<version>.nupkg (instead of downloading it)")

set(_py_dl ${CMAKE_BINARY_DIR}/downloads)
set(_py_pkg ${_py_dl}/python.${RP_PYTHON_VERSION}.nupkg)
set(RP_PYTHON_HOME ${RP_MODULE_DIR}/python)
set(_py_stamp ${RP_PYTHON_HOME}/.python-${RP_PYTHON_VERSION})

if(NOT EXISTS ${_py_stamp})
    if(RP_PYTHON_NUPKG)
        set(_py_pkg ${RP_PYTHON_NUPKG})
    else()
        message(STATUS "Downloading Python ${RP_PYTHON_VERSION} (17 MB)")
        file(DOWNLOAD ${RP_PYTHON_URL} ${_py_pkg}
             EXPECTED_HASH SHA256=${RP_PYTHON_SHA256}
             STATUS _py_status TLS_VERIFY ON)
        list(GET _py_status 0 _py_code)
        if(NOT _py_code EQUAL 0)
            list(GET _py_status 1 _py_msg)
            file(REMOVE ${_py_pkg})
            message(FATAL_ERROR "Python download failed: ${_py_msg}\n"
                    "Download ${RP_PYTHON_URL} yourself and set RP_PYTHON_NUPKG to it.")
        endif()
    endif()
    file(REMOVE_RECURSE ${_py_dl}/python-x ${RP_PYTHON_HOME})
    file(ARCHIVE_EXTRACT INPUT ${_py_pkg} DESTINATION ${_py_dl}/python-x PATTERNS "tools/*")
    # a clean build directory has no modules/ yet
    get_filename_component(_py_parent "${RP_PYTHON_HOME}" DIRECTORY)
    file(MAKE_DIRECTORY "${_py_parent}")
    file(RENAME ${_py_dl}/python-x/tools ${RP_PYTHON_HOME})
    file(REMOVE_RECURSE ${_py_dl}/python-x)
    # pip, from the wheel ensurepip bundles (no network)
    execute_process(COMMAND ${RP_PYTHON_HOME}/python.exe -E -s -m ensurepip --default-pip
                    RESULT_VARIABLE _py_rc OUTPUT_QUIET)
    if(NOT _py_rc EQUAL 0)
        message(FATAL_ERROR "could not install pip into ${RP_PYTHON_HOME} (ensurepip)")
    endif()
    file(WRITE ${_py_stamp} "Python ${RP_PYTHON_VERSION}\n")
endif()

foreach(_dll python311.dll python3.dll vcruntime140.dll vcruntime140_1.dll)
    file(COPY ${RP_PYTHON_HOME}/${_dll} DESTINATION ${CMAKE_BINARY_DIR})
endforeach()

# python3r / pip3r, beside rampart.exe
foreach(_w python3r.cmd pip3r.cmd)
    configure_file(${CMAKE_CURRENT_LIST_DIR}/${_w} ${CMAKE_BINARY_DIR}/${_w} COPYONLY)
endforeach()

set(RP_PYTHON_INCLUDE ${RP_PYTHON_HOME}/include)
set(RP_PYTHON_IMPLIB  ${RP_PYTHON_HOME}/libs/python311.lib)
