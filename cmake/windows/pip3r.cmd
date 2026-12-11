@echo off
rem pip3r -- run the pip of rampart's python (Windows; the POSIX version is
rem src/pip3r).  Installed beside rampart.exe; asks it where the modules live,
rem so the same file works from any install directory.
setlocal

set "RAMPART=%~dp0rampart.exe"
if not exist "%RAMPART%" (
    for %%R in (rampart.exe) do set "RAMPART=%%~$PATH:R"
)
if not defined RAMPART (
    echo could not find the rampart executable
    exit /b 1
)

rem When the python's own site-packages is not writable, pip falls back to a
rem user install under PYTHONUSERBASE.  Default it to
rem ~/.rampart/modules/python3-lib, which rampart-python also puts on the
rem interpreter's search path.
if not defined PYTHONUSERBASE (
    if defined HOME (
        set "PYTHONUSERBASE=%HOME%\.rampart\modules\python3-lib"
    ) else if defined USERPROFILE (
        set "PYTHONUSERBASE=%USERPROFILE%\.rampart\modules\python3-lib"
    )
)

for /f "usebackq delims=" %%D in (`call "%RAMPART%" -c "rampart.utils.printf('%%s/python', process.modulesPath)"`) do set "RP_DIR=%%D"
if not exist "%RP_DIR%\python.exe" (
    echo could not find rampart's python in "%RP_DIR%"
    exit /b 1
)

"%RP_DIR%\python.exe" -m pip %*
exit /b %ERRORLEVEL%
