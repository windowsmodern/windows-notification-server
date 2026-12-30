@echo off
setlocal EnableExtensions
if "%IA64_TOOLCHAIN%"=="" (
  echo IA64_TOOLCHAIN is not set. Point it at the extracted VS2010 IA64 toolchain.
  exit /b 2
)
set "TOOL=%IA64_TOOLCHAIN%"
if not exist "%TOOL%\VC\bin\x86_ia64\cl.exe" (
  echo IA64 compiler not found: %TOOL%\VC\bin\x86_ia64\cl.exe
  exit /b 2
)
set "ROOT=%~dp0.."
for %%I in ("%ROOT%") do set "ROOT=%%~fI"
if "%~1"=="" (
  set "OUT=%ROOT%\dist\IA64"
) else (
  set "OUT=%~f1"
)
set "PATH=%TOOL%\VC\bin\x86_ia64;%TOOL%\VC\bin;%PATH%"
set "INCLUDE=%TOOL%\VC\include\include;%TOOL%\VC\include;%TOOL%\SDK70A\Include"
set "LIB=%TOOL%\VC\lib\ia64;%TOOL%\VC\lib;%TOOL%\SDK70A\Lib\IA64"
set "CL="
set "LINK="
if exist "%OUT%\obj" rmdir /s /q "%OUT%\obj"
if errorlevel 1 exit /b 3
mkdir "%OUT%\obj\hook" "%OUT%\obj\server"
if errorlevel 1 exit /b 3
echo === compiler
cl 2>&1 | findstr /i "Microsoft"
if errorlevel 1 exit /b 10
echo === NotifyHook
cd /d "%OUT%\obj\hook"
cl /nologo /c /O2 /MT /EHsc /W3 /DNDEBUG /D_WINDOWS /D_USRDLL /DNOTIFYHOOK_EXPORTS /D_UNICODE /DUNICODE /I"%ROOT%\NotifyHook" "%ROOT%\NotifyHook\stdafx.cpp" "%ROOT%\NotifyHook\NotifyHook.cpp" "%ROOT%\NotifyHook\dllmain.cpp" > "%OUT%\NotifyHook.compile.log" 2>&1
if errorlevel 1 exit /b 11
link /nologo /DLL /SUBSYSTEM:WINDOWS /MACHINE:IA64 /OUT:"%OUT%\NotifyHook.dll" /OPT:REF /OPT:ICF "stdafx.obj" "NotifyHook.obj" "dllmain.obj" comctl32.lib user32.lib kernel32.lib > "%OUT%\NotifyHook.link.log" 2>&1
if errorlevel 1 exit /b 12
echo === NotifyServer
cd /d "%OUT%\obj\server"
cl /nologo /c /O2 /MT /EHsc /W3 /DNDEBUG /D_CONSOLE /D_UNICODE /DUNICODE /I"%ROOT%\NotifyClient" "%ROOT%\NotifyClient\main.cpp" > "%OUT%\NotifyServer.compile.log" 2>&1
if errorlevel 1 exit /b 13
link /nologo /SUBSYSTEM:CONSOLE /MACHINE:IA64 /OUT:"%OUT%\NotifyServer.exe" /OPT:REF /OPT:ICF "main.obj" version.lib shlwapi.lib user32.lib kernel32.lib advapi32.lib > "%OUT%\NotifyServer.link.log" 2>&1
if errorlevel 1 exit /b 14
if not exist "%OUT%\NotifyHook.dll" exit /b 15
if not exist "%OUT%\NotifyServer.exe" exit /b 16
echo === IA64 build complete: %OUT%
exit /b 0
