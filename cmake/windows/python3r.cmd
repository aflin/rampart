@echo off
rem python3r -- run rampart's python (Windows; the POSIX version is src/python3r).
rem Installed beside rampart.exe; asks it where the modules live, so the same
rem file works from any install directory.
setlocal

set "RAMPART=%~dp0rampart.exe"
if not exist "%RAMPART%" (
    for %%R in (rampart.exe) do set "RAMPART=%%~$PATH:R"
)
if not defined RAMPART (
    echo could not find the rampart executable
    exit /b 1
)

rem Same user-package location that pip3r installs to and that rampart-python
rem puts on the interpreter's search path.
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

"%RP_DIR%\python.exe" %*
exit /b %ERRORLEVEL%
