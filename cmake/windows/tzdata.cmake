# Time-zone data for native Windows, which has no /usr/share/zoneinfo.
#
# rampart reads compiled (TZif) zone files.  They come from the `tzdata'
# package on PyPI -- IANA's tz database (public domain) compiled, packaged
# under Apache-2.0 -- downloaded once at configure time, checked against a
# pinned SHA-256, and copied to <build>/share/zoneinfo, where rampart looks
# on Windows (src/duktape/globals/rp_tz.c; $TZDIR overrides it).
#
# Offline: set RP_TZDATA_WHEEL to a local copy of the wheel.
# Updating: change the version, URL and hash together (https://pypi.org/project/tzdata/).

set(RP_TZDATA_VERSION 2026.6)
set(RP_TZDATA_URL
    "https://files.pythonhosted.org/packages/0a/66/9a06c2227fedfd4919f0eaaa8b94377d9730882a7e4f95823c9a331ab5e1/tzdata-2026.6-py2.py3-none-any.whl")
set(RP_TZDATA_SHA256 0a10eec6e13ef16b627fabed9a5f2ba61a62b1c67f327305f4e7e412a70b4aec)

set(RP_TZDATA_WHEEL "" CACHE FILEPATH "Local tzdata wheel (instead of downloading it)")

set(_tz_dl ${CMAKE_BINARY_DIR}/downloads)
set(_tz_whl ${_tz_dl}/tzdata-${RP_TZDATA_VERSION}-py2.py3-none-any.whl)
set(_tz_out ${CMAKE_BINARY_DIR}/share/zoneinfo)
set(_tz_stamp ${_tz_out}/.tzdata-${RP_TZDATA_VERSION})

if(NOT EXISTS ${_tz_stamp})
    if(RP_TZDATA_WHEEL)
        set(_tz_whl ${RP_TZDATA_WHEEL})
    else()
        message(STATUS "Downloading tzdata ${RP_TZDATA_VERSION}")
        file(DOWNLOAD ${RP_TZDATA_URL} ${_tz_whl}
             EXPECTED_HASH SHA256=${RP_TZDATA_SHA256}
             STATUS _tz_status TLS_VERIFY ON)
        list(GET _tz_status 0 _tz_code)
        if(NOT _tz_code EQUAL 0)
            list(GET _tz_status 1 _tz_msg)
            file(REMOVE ${_tz_whl})
            message(FATAL_ERROR "tzdata download failed: ${_tz_msg}\n"
                    "Download ${RP_TZDATA_URL} yourself and set RP_TZDATA_WHEEL to it.")
        endif()
    endif()
    file(REMOVE_RECURSE ${_tz_dl}/tzdata-x ${_tz_out})
    file(ARCHIVE_EXTRACT INPUT ${_tz_whl} DESTINATION ${_tz_dl}/tzdata-x
         PATTERNS "tzdata/zoneinfo/*" "tzdata-*.dist-info/*")
    # the zone files, without the Python package's own files
    file(COPY ${_tz_dl}/tzdata-x/tzdata/zoneinfo/ DESTINATION ${_tz_out}
         PATTERN "__init__.py" EXCLUDE PATTERN "__pycache__" EXCLUDE PATTERN "*.pyc" EXCLUDE)
    file(REMOVE_RECURSE ${_tz_dl}/tzdata-x)
    file(WRITE ${_tz_stamp} "tzdata ${RP_TZDATA_VERSION}\n")
endif()
