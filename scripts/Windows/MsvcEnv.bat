@echo off
REM The Windows build environment, entered in ONE place: the x64 MSVC environment ^(cl.exe, INCLUDE, LIB^) and
REM CMake + Ninja on PATH. Every Windows build entry enters it through this script and never by its own lookup:
REM   scripts\Windows\BuildWindows.bat   call "%ROOT%\scripts\Windows\MsvcEnv.bat" ^|^| exit /b 1
REM   scripts/Dev/_common.sh             dev_msvc_env ^(configure and build of land_dev.sh^): runs this script with
REM                                      --print and takes the variables it changed into the bash shell
REM
REM CALLED, NEVER STARTED: there is no setlocal here, because the environment it sets is the CALLER's. For the same
REM reason it needs no delayed expansion of its caller ^(every variable read after a set is read after a goto^).
REM
REM --print   enter the environment, then print it ^(`set`^): the form a non-cmd caller reads, which diffs it
REM           against its own `set` to take only what this script changed.
REM
REM The MSVC environment is kept when it is already complete -- cl.exe on PATH AND INCLUDE set ^(a Developer
REM Command Prompt, CI's msvc-dev-cmd^). cl.exe alone is not enough: a CMake cache names cl.exe by its absolute
REM path, and that cl.exe run without INCLUDE fails on the first standard header ^(C1083 cmath, land_dev.sh
REM 11-29^). Otherwise vcvars64.bat of the newest Visual Studio with the C++ toolset. Checked by EXIT CODE,
REM never by scraping the output. Exit 0 = entered; 1 = a named [ERROR] on stderr, the environment unusable.

set "_MSVC_ENV_PRINT=0"
if /I "%~1"=="--print" set "_MSVC_ENV_PRINT=1"
set "_MSVC_ENV_VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"

if not defined INCLUDE goto msvc_enter
where cl >NUL 2>&1
if errorlevel 1 goto msvc_enter
goto msvc_done

:msvc_enter
set "_MSVC_ENV_VCVARS="
if not exist "%_MSVC_ENV_VSWHERE%" goto msvc_found
for /f "usebackq delims=" %%i in (`"%_MSVC_ENV_VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -find VC\Auxiliary\Build\vcvars64.bat 2^>NUL`) do set "_MSVC_ENV_VCVARS=%%i"
:msvc_found
if defined _MSVC_ENV_VCVARS goto msvc_call
echo [ERROR] vcvars64.bat not found ^(vswhere: "%_MSVC_ENV_VSWHERE%"^). Run scripts\Windows\Setup.bat, which installs 1>&2
echo         the MSVC v143 toolset, or open an x64 Developer Command Prompt. 1>&2
goto fail
:msvc_call
call "%_MSVC_ENV_VCVARS%" >NUL
if errorlevel 1 goto msvc_call_failed
if not defined INCLUDE goto msvc_call_failed
goto msvc_done
:msvc_call_failed
echo [ERROR] "%_MSVC_ENV_VCVARS%" failed: no x64 MSVC environment ^(INCLUDE unset or a non-zero exit^). 1>&2
goto fail

:msvc_done
REM CMake and Ninja: PATH first ^(a Developer Command Prompt, CI's msvc-dev-cmd, a standalone install^),
REM then the copies Visual Studio bundles with its "C++ CMake tools for Windows" component, searched in
REM EVERY instance vswhere knows ^(any edition, Build Tools and previews included, newest first^).
REM vcvars64.bat puts them on PATH only for its OWN instance, and the instance that has the C++ toolset
REM is not necessarily the one that has the CMake component.
set "_MSVC_ENV_CMAKE_REL=Common7\IDE\CommonExtensions\Microsoft\CMake"
where cmake >NUL 2>&1
if errorlevel 1 call :find_vs_tool "CMake\bin\cmake.exe"
where ninja >NUL 2>&1
if errorlevel 1 call :find_vs_tool "Ninja\ninja.exe"
where cmake >NUL 2>&1
if errorlevel 1 (set "_MSVC_ENV_MISSING=cmake" & goto tool_missing)
where ninja >NUL 2>&1
if errorlevel 1 (set "_MSVC_ENV_MISSING=ninja" & goto tool_missing)

call :clear
if "%_MSVC_ENV_PRINT%"=="1" (set "_MSVC_ENV_PRINT=" & set) else set "_MSVC_ENV_PRINT="
exit /b 0

:tool_missing
echo [ERROR] %_MSVC_ENV_MISSING% not found: not on PATH and in no Visual Studio instance. Install the Visual Studio 1>&2
echo         component "C++ CMake tools for Windows" ^(Microsoft.VisualStudio.Component.VC.CMake.Project: 1>&2
echo         CMake 3.28+ and Ninja^); scripts\Windows\Setup.bat installs it. 1>&2
goto fail

:fail
call :clear
set "_MSVC_ENV_PRINT="
exit /b 1

:clear
set "_MSVC_ENV_VSWHERE="
set "_MSVC_ENV_VCVARS="
set "_MSVC_ENV_CMAKE_REL="
set "_MSVC_ENV_MISSING="
set "_MSVC_ENV_TOOL="
exit /b 0

:find_vs_tool
REM %~1: the tool under an instance's bundled CMake directory. The newest instance that has it wins and
REM its folder is prepended to PATH ^(same environment: a `call :label` has no setlocal of its own^).
REM The -find path is UNQUOTED on purpose: it has no spaces, and a second quoted pair inside for /f's
REM backquotes makes cmd strip the outer quotes, so "vswhere.exe" stops being a command.
set "_MSVC_ENV_TOOL="
if not exist "%_MSVC_ENV_VSWHERE%" exit /b 0
for /f "usebackq delims=" %%i in (`"%_MSVC_ENV_VSWHERE%" -all -prerelease -products * -sort -find %_MSVC_ENV_CMAKE_REL%\%~1 2^>NUL`) do (
    if not defined _MSVC_ENV_TOOL set "_MSVC_ENV_TOOL=%%i"
)
if defined _MSVC_ENV_TOOL call :prepend_dir "%_MSVC_ENV_TOOL%"
set "_MSVC_ENV_TOOL="
exit /b 0

:prepend_dir
set "PATH=%~dp1;%PATH%"
exit /b 0
