@echo off
setlocal EnableExtensions
if "%VS_XP_TOOLCHAIN%"=="" (
  echo VS_XP_TOOLCHAIN is not set. Point it at the portable VS2015 v140_xp toolchain.
  exit /b 2
)
set "TOOL=%VS_XP_TOOLCHAIN%"
set "ROOT=%~dp0.."
for %%I in ("%ROOT%") do set "ROOT=%%~fI"
set "ARCH=%~1"
if "%~2"=="" (
  set "OUT=%ROOT%\dist\xp-%ARCH%"
) else (
  set "OUT=%~f2"
)
if /i "%ARCH%"=="x86" goto config_x86
if /i "%ARCH%"=="x64" goto config_x64
echo Unsupported architecture: %ARCH% ^(expected x86 or x64^)
exit /b 2
:config_x86
if not exist "%TOOL%\VC\bin\cl.exe" (
  echo x86 compiler not found under %TOOL%\VC\bin
  exit /b 2
)
set "COMPILER=%TOOL%\VC\bin\cl.exe"
set "LINKER=%TOOL%\VC\bin\link.exe"
set "PATH=%TOOL%\VC\bin;C:\Windows\System32;C:\Windows"
set "INCLUDE=%TOOL%\VC\include;%TOOL%\UCRT\include;%TOOL%\SDK71A\include"
set "LIB=%TOOL%\VC\lib;%TOOL%\UCRT\lib\x86;%TOOL%\SDK71A\lib"
set "CL_TARGET=/DWIN32 /D_WIN32_WINNT=0x0501 /DWINVER=0x0501"
set "LINK_MACHINE=X86"
set "SUBSYS_HOOK=WINDOWS,5.01"
set "SUBSYS_SERVER=CONSOLE,5.01"
goto :build
:config_x64
if not exist "%TOOL%\VC\bin\x86_amd64\cl.exe" (
  echo x64 compiler not found under %TOOL%\VC\bin\x86_amd64
  exit /b 2
)
set "COMPILER=%TOOL%\VC\bin\x86_amd64\cl.exe"
set "LINKER=%TOOL%\VC\bin\x86_amd64\link.exe"
set "PATH=%TOOL%\VC\bin\x86_amd64;%TOOL%\VC\bin;C:\Windows\System32;C:\Windows"
set "INCLUDE=%TOOL%\VC\include;%TOOL%\UCRT\include;%TOOL%\SDK71A\include"
set "LIB=%TOOL%\VC\lib\amd64;%TOOL%\UCRT\lib\x64;%TOOL%\SDK71A\lib\x64"
set "CL_TARGET=/D_WIN32_WINNT=0x0502 /DWINVER=0x0502"
set "LINK_MACHINE=X64"
set "SUBSYS_HOOK=WINDOWS,5.02"
set "SUBSYS_SERVER=CONSOLE,5.02"
:build
set "CL="
set "LINK="
if exist "%OUT%\obj" rmdir /s /q "%OUT%\obj"
if errorlevel 1 exit /b 3
mkdir "%OUT%\obj\hook" "%OUT%\obj\server"
if errorlevel 1 exit /b 3
echo === compiler
"%COMPILER%" 2>&1 | findstr /i "Microsoft"
if errorlevel 1 exit /b 10
echo === NotifyHook %ARCH%
cd /d "%OUT%\obj\hook"
if exist "%OUT%\NotifyHook.compile.log" del /q "%OUT%\NotifyHook.compile.log"
"%COMPILER%" /nologo /c /O2 /Oi /Gy /MT /EHsc /W3 /GS /DNDEBUG /D_WINDOWS /D_USRDLL /DNOTIFYHOOK_EXPORTS /D_USING_V110_SDK71_ /D_UNICODE /DUNICODE %CL_TARGET% /I"%ROOT%\NotifyHook" "%ROOT%\NotifyHook\stdafx.cpp" >> "%OUT%\NotifyHook.compile.log" 2>&1
if errorlevel 1 exit /b 11
"%COMPILER%" /nologo /c /O2 /Oi /Gy /MT /EHsc /W3 /GS /DNDEBUG /D_WINDOWS /D_USRDLL /DNOTIFYHOOK_EXPORTS /D_USING_V110_SDK71_ /D_UNICODE /DUNICODE %CL_TARGET% /I"%ROOT%\NotifyHook" "%ROOT%\NotifyHook\NotifyHook.cpp" >> "%OUT%\NotifyHook.compile.log" 2>&1
if errorlevel 1 exit /b 11
"%COMPILER%" /nologo /c /O2 /Oi /Gy /MT /EHsc /W3 /GS /DNDEBUG /D_WINDOWS /D_USRDLL /DNOTIFYHOOK_EXPORTS /D_USING_V110_SDK71_ /D_UNICODE /DUNICODE %CL_TARGET% /I"%ROOT%\NotifyHook" "%ROOT%\NotifyHook\dllmain.cpp" >> "%OUT%\NotifyHook.compile.log" 2>&1
if errorlevel 1 exit /b 11
"%LINKER%" /nologo /DLL /MACHINE:%LINK_MACHINE% /SUBSYSTEM:%SUBSYS_HOOK% /OUT:"%OUT%\NotifyHook.dll" /OPT:REF /OPT:ICF /INCREMENTAL:NO /DYNAMICBASE /NXCOMPAT "stdafx.obj" "NotifyHook.obj" "dllmain.obj" comctl32.lib user32.lib kernel32.lib advapi32.lib > "%OUT%\NotifyHook.link.log" 2>&1
if errorlevel 1 exit /b 12
echo === NotifyServer %ARCH%
cd /d "%OUT%\obj\server"
"%COMPILER%" /nologo /c /O2 /Oi /Gy /MT /EHsc /W3 /GS /DNDEBUG /D_CONSOLE /D_USING_V110_SDK71_ /D_UNICODE /DUNICODE %CL_TARGET% /I"%ROOT%\NotifyClient" "%ROOT%\NotifyClient\main.cpp" > "%OUT%\NotifyServer.compile.log" 2>&1
if errorlevel 1 exit /b 13
"%LINKER%" /nologo /MACHINE:%LINK_MACHINE% /SUBSYSTEM:%SUBSYS_SERVER% /OUT:"%OUT%\NotifyServer.exe" /OPT:REF /OPT:ICF /INCREMENTAL:NO /DYNAMICBASE /NXCOMPAT "main.obj" version.lib shlwapi.lib user32.lib kernel32.lib advapi32.lib > "%OUT%\NotifyServer.link.log" 2>&1
if errorlevel 1 exit /b 14
if not exist "%OUT%\NotifyHook.dll" exit /b 15
if not exist "%OUT%\NotifyServer.exe" exit /b 16
echo === %ARCH% XP-compatible build complete: %OUT%
exit /b 0
