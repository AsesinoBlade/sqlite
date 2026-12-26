@echo off
rem Builds sqlite3.dll and sqlite3.exe with ..\Makefile.msc.
rem Called by sqlite.vcxproj.  Usage: build.cmd Release|Debug build|rebuild|clean [vcvars64.bat]
rem Each configuration builds in its own folder, vs\Release or vs\Debug.
setlocal
set "CFG=%~1"
set "ACTION=%~2"
set "FLAGS="
if /I "%CFG%"=="Release" goto cfg_ok
rem Debug compiles src\*.c directly so breakpoints work, turns on asserts, and
rem leaves DB Browser's copy of the DLL alone.
if /I "%CFG%"=="Debug" set "FLAGS=USE_AMALGAMATION=0 DEBUG=3 BROWSER_DIR= BROWSER_APP_DIR="
if /I "%CFG%"=="Debug" goto cfg_ok
echo build.cmd: error: configuration must be Release or Debug
exit /b 1

:cfg_ok
cd /d "%~dp0"
if /I "%ACTION%"=="build" goto build
if exist "%CFG%\*" rmdir /S /Q "%CFG%"
if exist "%CFG%\*" echo build.cmd: error: could not empty vs\%CFG%. Close any sqlite3.exe running from it.
if exist "%CFG%\*" exit /b 1
if /I "%ACTION%"=="clean" exit /b 0

:build
if not "%~3"=="" call "%~3" >NUL
if not exist "%CFG%\*" mkdir "%CFG%"
cd /d "%~dp0%CFG%"
nmake /nologo /f ..\..\Makefile.msc TOP=..\.. CCOPTS=-FC SESSION=1 OPTIONS="-DSQLITE_ENABLE_SNAPSHOT=1" %FLAGS% sqlite3.dll sqlite3.exe
exit /b %ERRORLEVEL%
