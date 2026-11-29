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
REM 11-29^). Otherwise vcvars64.bat of the newest RELEASE-channel Visual Studio with the C++ toolset ^(vswhere
REM -latest, no -prerelease^). Checked by EXIT CODE, never by scraping the output. Exit 0 = entered; 1 = a named
REM [ERROR] on stderr, the environment unusable.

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
REM VsDevCmd.bat runs vswhere.exe by bare name after a pushd into the Installer folder ^(VsDevCmd.bat:180^): a
REM current-directory lookup, which NoDefaultCurrentDirectoryInExePath ^(set in Git Bash callers^) turns off, and cmd
REM then reports "vswhere.exe" as not a command. It is lifted for that call only and restored as the caller had it.
set "_MSVC_ENV_NODEFCWD=%NoDefaultCurrentDirectoryInExePath%"
set "NoDefaultCurrentDirectoryInExePath="
call "%_MSVC_ENV_VCVARS%" >NUL
if errorlevel 1 (set "_MSVC_ENV_RC=1") else set "_MSVC_ENV_RC=0"
set "NoDefaultCurrentDirectoryInExePath=%_MSVC_ENV_NODEFCWD%"
if "%_MSVC_ENV_RC%"=="1" goto msvc_call_failed
if not defined INCLUDE goto msvc_call_failed
goto msvc_done
:msvc_call_failed
echo [ERROR] "%_MSVC_ENV_VCVARS%" failed: no x64 MSVC environment ^(INCLUDE unset or a non-zero exit^). 1>&2
goto fail

:msvc_done
REM CMake and Ninja: PATH first ^(a Developer Command Prompt, CI's msvc-dev-cmd, a standalone install^),
REM then the copies bundled with the "C++ CMake tools for Windows" component of the ENTERED instance
REM ^(VSINSTALLDIR, set by its vcvars64.bat^) and of no other: one instance per environment. Another instance's
REM tools are another toolchain; a preview's CMake 4.3.1-msvc1 segfaults on file^(LOCK GUARD FILE^) ^(11-29^).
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
if not defined VSINSTALLDIR goto tool_missing_no_instance
echo [ERROR] %_MSVC_ENV_MISSING% not found: not on PATH and not in the entered Visual Studio instance 1>&2
echo         "%VSINSTALLDIR%". Add to it the component "C++ CMake tools for Windows" 1>&2
echo         ^(Microsoft.VisualStudio.Component.VC.CMake.Project: CMake 3.28+ and Ninja^); scripts\Windows\Setup.bat installs it. 1>&2
goto fail
:tool_missing_no_instance
echo [ERROR] %_MSVC_ENV_MISSING% not found: not on PATH, and the kept MSVC environment names no Visual Studio 1>&2
echo         instance ^(VSINSTALLDIR unset^) to take it from. Put CMake 3.28+ and Ninja on PATH. 1>&2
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
set "_MSVC_ENV_NODEFCWD="
set "_MSVC_ENV_RC="
exit /b 0

:find_vs_tool
REM %~1: the tool under the entered instance's bundled CMake directory; when it is there, its folder is prepended
REM to PATH ^(same environment: a `call :label` has no setlocal of its own^). Absent, PATH stays as it was and the
REM caller's `where` names the missing tool.
if not defined VSINSTALLDIR exit /b 0
if exist "%VSINSTALLDIR%%_MSVC_ENV_CMAKE_REL%\%~1" call :prepend_dir "%VSINSTALLDIR%%_MSVC_ENV_CMAKE_REL%\%~1"
exit /b 0

:prepend_dir
set "PATH=%~dp1;%PATH%"
exit /b 0
