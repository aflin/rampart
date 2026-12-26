# `cmake --install .' for the native Windows build (included at the end of
# build.cmake).
#
# The layout is the one the other platforms install, so rampart finds its
# parts the same way (the directory above bin/ is process.installPath):
#
#   <prefix>/bin        rampart.exe, the DLLs it and its modules load (Windows
#                       looks for a module's DLLs beside the executable),
#                       texislockd.exe, tsql.exe and the other texis tools,
#                       python3r.cmd, pip3r.cmd
#   <prefix>/modules    the C modules (.so), the JS modules, python/
#   <prefix>/include    what a C module is compiled against: rampart's headers,
#                       compat/ (the POSIX layer, force-included as
#                       compat/rp_compat.h) and libevent's headers
#   <prefix>/lib        librampart.dll.a, the import library modules link
#   <prefix>/etc, share CA bundle (when the build has one), time-zone data
#   <prefix>/test, examples, web_server, licenses, unsupported_extras, derivations
#
# The prefix is %ProgramFiles%\rampart unless CMAKE_INSTALL_PREFIX is given
# (at configure time, or `cmake --install . --prefix <dir>'), and <prefix>\bin
# is added to PATH: the machine's when run elevated -- which writing to
# Program Files needs anyway -- otherwise the user's.  -DRP_INSTALL_PATH=OFF
# leaves PATH alone; so does a staged install (DESTDIR set).
#
# <prefix>/run_tests.bat and run_tests.ps1 run the *-test.js files where they
# are installed.  The tests write their temporary files beside themselves, and
# under Program Files only an elevated process may, so the install gives the
# user who ran it -- that user alone, not Users -- modify rights on
# <prefix>/test (the other platforms make it mode 777).  -DRP_INSTALL_TEST_ACL=OFF
# leaves the permissions alone; so does a staged install.
#
# The module repositories (rampart-langtools, -iroh, -webview) build against
# this tree and install into <prefix>/modules: with rampart on PATH they find
# it by themselves, or pass -DRP_PATH=<prefix>.

option(RP_INSTALL_PATH "On install, add <prefix>/bin to PATH" ON)
option(RP_INSTALL_STRIP "On install, strip debug information from the installed binaries" ON)
option(RP_INSTALL_TEST_ACL "On install, let the installing user write in <prefix>/test" ON)

# ---- bin ------------------------------------------------------------------
# texislockd, the SQL lock daemon, stays up for a minute after the last
# database closes, and Windows will not overwrite a program that is running --
# but it will rename one.  Move an installed copy aside so that installing
# over a rampart that was just used does not fail; the copy moved aside by
# the install before this one is removed here.
install(CODE "
    set(_rp_ld \"\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}/bin/texislockd.exe\")
    file(REMOVE \"\${_rp_ld}.old\")
    if(EXISTS \"\${_rp_ld}\" AND NOT EXISTS \"\${_rp_ld}.old\")
        file(RENAME \"\${_rp_ld}\" \"\${_rp_ld}.old\")
    endif()")
install(PROGRAMS $<TARGET_FILE:rampart> $<TARGET_FILE:texislockd>
        DESTINATION bin)
# the texis command-line tools, as the other platforms install them.  They are
# not part of the default build otherwise (texis is added EXCLUDE_FROM_ALL),
# so an install would find them missing or left over from an older build.
set(_rp_texis_tools tsql metamorph rex addtable kdbfchk backref)
add_custom_target(rp_texis_tools ALL DEPENDS ${_rp_texis_tools})
foreach(_t ${_rp_texis_tools})
    install(PROGRAMS $<TARGET_FILE:${_t}> DESTINATION bin)
endforeach()
# every DLL the build put beside rampart.exe (libomp, OpenBLAS, python3xx,
# the VC runtime python needs), as they are there now
install(CODE "
    file(GLOB _rp_dlls \"${CMAKE_BINARY_DIR}/*.dll\")
    file(INSTALL \${_rp_dlls} DESTINATION \"\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}/bin\")")
install(PROGRAMS
        ${CMAKE_CURRENT_LIST_DIR}/python3r.cmd
        ${CMAKE_CURRENT_LIST_DIR}/pip3r.cmd
        DESTINATION bin)

# ---- modules --------------------------------------------------------------
get_property(_rp_mod_targets GLOBAL PROPERTY RP_MODULE_TARGETS)
foreach(_t ${_rp_mod_targets})
    # (the file, not install(TARGETS): that would also install an import
    # library for each module)
    install(PROGRAMS $<TARGET_FILE:${_t}> DESTINATION modules)
endforeach()
install(DIRECTORY ${CMAKE_SOURCE_DIR}/js_modules/ DESTINATION modules
        FILES_MATCHING PATTERN "*.js")
if(EXISTS ${RP_MODULE_DIR}/python)
    install(DIRECTORY ${RP_MODULE_DIR}/python DESTINATION modules USE_SOURCE_PERMISSIONS
            PATTERN "__pycache__" EXCLUDE)
endif()

# ---- include, lib: for building modules ------------------------------------
install(FILES
        ${RP_SRC}/include/duktape.h
        ${RP_SRC}/include/duk_config.h
        ${RP_SRC}/include/rampart.h
        ${RP_SRC}/include/rp_string.h
        ${RP_SRC}/include/rp_server.h
        DESTINATION include)
install(DIRECTORY ${RP_COMPAT_INC}/ DESTINATION include/compat)
install(FILES ${CMAKE_CURRENT_LIST_DIR}/rp_compat_cxx.h DESTINATION include/compat)
install(DIRECTORY ${RP_EXTERN}/libevent/include/ DESTINATION include
        FILES_MATCHING PATTERN "*.h")
install(FILES ${CMAKE_BINARY_DIR}/extern/libevent/include/event2/event-config.h
        DESTINATION include/event2)
install(FILES $<TARGET_LINKER_FILE:rampart> DESTINATION lib)

# ---- data rampart reads at run time ----------------------------------------
install(DIRECTORY ${CMAKE_BINARY_DIR}/share/ DESTINATION share OPTIONAL)
install(DIRECTORY ${CMAKE_BINARY_DIR}/etc/ DESTINATION etc OPTIONAL)

# ---- the rest, as on the other platforms -----------------------------------
install(FILES ${CMAKE_SOURCE_DIR}/LICENSE ${CMAKE_SOURCE_DIR}/LICENSE-tsal.txt DESTINATION .)
install(DIRECTORY ${CMAKE_SOURCE_DIR}/licenses/ DESTINATION licenses
        PATTERN "rampart-license.txt" EXCLUDE
        PATTERN "rampart-sql-license.txt" EXCLUDE)
install(DIRECTORY ${CMAKE_SOURCE_DIR}/examples/ DESTINATION examples)
install(DIRECTORY ${CMAKE_SOURCE_DIR}/derivations/ DESTINATION derivations)
install(DIRECTORY ${CMAKE_SOURCE_DIR}/unsupported_extras/ DESTINATION unsupported_extras
        REGEX "/llm-demo/(data|logs|server\\.pid)$" EXCLUDE)
# web_server, minus what a server or the Mini IDE run in the source tree left
set(_rp_ws "${CMAKE_SOURCE_DIR}/web_server")
install(DIRECTORY ${_rp_ws}/ DESTINATION web_server
        REGEX "^${_rp_ws}/(AGENTS|CLAUDE)\\.md$" EXCLUDE
        REGEX "^${_rp_ws}/ide/(data|html)/docs$" EXCLUDE
        REGEX "^${_rp_ws}/ide/data/ide-settings\\.json$" EXCLUDE
        REGEX "^${_rp_ws}/(ide/)?[^/]*\\.pid$" EXCLUDE
        REGEX "^${_rp_ws}/logs/.*\\.log.*$" EXCLUDE)
# tests: the scripts and their data, not what a run in the source tree left
# CONFIGURE_DEPENDS: re-glob on every build, so a new test file is installed
file(GLOB _rp_test_files CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/test/*.js ${CMAKE_SOURCE_DIR}/test/wiki_00)
list(FILTER _rp_test_files EXCLUDE REGEX "\\.(transpiled|babel)\\.js$")
install(FILES ${_rp_test_files} DESTINATION test)
install(DIRECTORY ${CMAKE_SOURCE_DIR}/test/convtest ${CMAKE_SOURCE_DIR}/test/treesitter-tests
        DESTINATION test)
install(PROGRAMS ${CMAKE_SOURCE_DIR}/src/run_tests.bat ${CMAKE_SOURCE_DIR}/src/run_tests.ps1
        DESTINATION .)

# ---- what the packaging step (mkrp) works from ------------------------------
# As on the other platforms: build-installer.sh at the prefix makes the
# single-file installer from this tree, install/ holds its drivers and the
# package list, and bin/ gets the two files `rampart --install' reads.
install(PROGRAMS ${CMAKE_SOURCE_DIR}/build-installer.sh DESTINATION .)
install(FILES ${CMAKE_SOURCE_DIR}/install/entry_script_win.js
              ${CMAKE_SOURCE_DIR}/install/uninstall_win.js
              ${CMAKE_SOURCE_DIR}/install/rampart-install.js
              ${CMAKE_SOURCE_DIR}/install/packages.js
              ${CMAKE_SOURCE_DIR}/install/build-packages.js
        DESTINATION install)
install(FILES ${CMAKE_SOURCE_DIR}/cmake/windows/install-path.ps1
        DESTINATION install RENAME rampart-path.ps1)
install(FILES ${CMAKE_SOURCE_DIR}/install/rampart-install.js
              ${CMAKE_SOURCE_DIR}/install/packages.js
        DESTINATION bin)
# release notes for this platform, when the build has a distribution name
# and relnotes/<name>.txt exists.  Looked for when installing, so that a
# notes file written after cmake was run is still picked up.
install(CODE "
    set(_rp_rn \"${CMAKE_SOURCE_DIR}/relnotes/${RP_BUILD_NAME_USED}.txt\")
    set(_rp_rn_dst \"\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}/release-notes.txt\")
    if(NOT \"${RP_BUILD_NAME_USED}\" STREQUAL \"\" AND EXISTS \"\${_rp_rn}\")
        configure_file(\"\${_rp_rn}\" \"\${_rp_rn_dst}\" COPYONLY)
        message(STATUS \"Installing: \${_rp_rn_dst}\")
    else()
        file(REMOVE \"\${_rp_rn_dst}\")
    endif()
")
# web_server/entry_script.js is a symbolic link to web_server_conf.js in the
# repository; a Windows checkout has a text file holding the link's target
# in its place.  Install the file it stands for.
install(CODE "
    set(_rp_es \"\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}/web_server/entry_script.js\")
    if(EXISTS \"\${_rp_es}\")
        file(SIZE \"\${_rp_es}\" _rp_es_size)
        if(_rp_es_size LESS 64)
            file(COPY_FILE \"\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}/web_server/web_server_conf.js\" \"\${_rp_es}\")
        endif()
    endif()")

# ---- after the copy ---------------------------------------------------------
if(RP_INSTALL_STRIP AND CMAKE_STRIP)
    # debug sections only: the export tables stay (modules link to rampart.exe
    # and to each other by them)
    install(CODE "
        file(GLOB _rp_bins
             \"\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}/bin/rampart.exe\"
             \"\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}/bin/texislockd.exe\")
        foreach(_t ${_rp_texis_tools})
            list(APPEND _rp_bins \"\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}/bin/\${_t}.exe\")
        endforeach()
        foreach(_t ${_rp_mod_targets})
            list(APPEND _rp_bins \"\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}/modules/\${_t}.so\")
        endforeach()
        foreach(_b \${_rp_bins})
            if(EXISTS \"\${_b}\")
                execute_process(COMMAND \"${CMAKE_STRIP}\" --strip-debug \"\${_b}\")
            endif()
        endforeach()")
endif()

if(RP_INSTALL_PATH)
    install(CODE "
        if(\"\$ENV{DESTDIR}\" STREQUAL \"\")
            file(TO_NATIVE_PATH \"\${CMAKE_INSTALL_PREFIX}/bin\" _rp_bin)
            execute_process(
                COMMAND powershell -NoProfile -NonInteractive -ExecutionPolicy Bypass
                        -File \"${CMAKE_CURRENT_LIST_DIR}/install-path.ps1\" -Dir \"\${_rp_bin}\"
                RESULT_VARIABLE _rp_res)
            if(NOT _rp_res EQUAL 0)
                message(WARNING \"rampart is installed, but \${_rp_bin} could not be added to PATH\")
            endif()
        endif()")
endif()

if(RP_INSTALL_TEST_ACL)
    # by SID, so the account's name does not have to be spelled; a service
    # account (SYSTEM and the like, S-1-5-18..20) is not a user to give it to
    install(CODE "
        if(\"\$ENV{DESTDIR}\" STREQUAL \"\")
            file(TO_NATIVE_PATH \"\${CMAKE_INSTALL_PREFIX}/test\" _rp_test)
            execute_process(
                COMMAND powershell -NoProfile -NonInteractive -Command
                        \"[Security.Principal.WindowsIdentity]::GetCurrent().User.Value\"
                OUTPUT_VARIABLE _rp_sid OUTPUT_STRIP_TRAILING_WHITESPACE)
            if(_rp_sid MATCHES \"^S-1-5-21-\")
                execute_process(
                    COMMAND icacls \"\${_rp_test}\" /grant \"*\${_rp_sid}:(OI)(CI)M\" /Q
                    RESULT_VARIABLE _rp_res OUTPUT_QUIET)
                if(NOT _rp_res EQUAL 0)
                    message(WARNING \"could not make \${_rp_test} writable for the installing user\")
                else()
                    message(STATUS \"\${_rp_test}: write access for the installing user\")
                endif()
            endif()
        endif()")
endif()
