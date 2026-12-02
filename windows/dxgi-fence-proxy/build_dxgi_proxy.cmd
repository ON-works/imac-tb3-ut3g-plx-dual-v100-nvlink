@echo off
setlocal
if "%EWDK_DIR%"=="" set "EWDK_DIR=G:"
if "%KIT_VER%"=="" set "KIT_VER=10.0.22621.0"
set "DIR=%~dp0"
if "%DIR:~-1%"=="\" set "DIR=%DIR:~0,-1%"

call "%EWDK_DIR%\BuildEnv\SetupBuildEnv.cmd" amd64 >nul
set "INCLUDE=%INCLUDE%;%EWDK_DIR%\Program Files\Windows Kits\10\Include\%KIT_VER%\um;%EWDK_DIR%\Program Files\Windows Kits\10\Include\%KIT_VER%\shared;%EWDK_DIR%\Program Files\Windows Kits\10\Include\%KIT_VER%\ucrt"
set "LIB=%LIB%;%EWDK_DIR%\Program Files\Windows Kits\10\Lib\%KIT_VER%\um\x64;%EWDK_DIR%\Program Files\Windows Kits\10\Lib\%KIT_VER%\ucrt\x64"

ml64.exe /nologo /c /Fo"%DIR%\dxgi_thunks.obj" "%DIR%\dxgi_thunks.asm"
if errorlevel 1 exit /b %ERRORLEVEL%

cl.exe /nologo /O2 /MT /EHsc /W3 /LD "%DIR%\dxgi_fence_proxy.cpp" "%DIR%\dxgi_thunks.obj" /Fo"%DIR%\dxgi_fence_proxy.obj" /Fe"%DIR%\dxgi.dll" /link /DEF:"%DIR%\dxgi_proxy.def" /IMPLIB:"%DIR%\dxgi_proxy.lib"
if errorlevel 1 exit /b %ERRORLEVEL%

dumpbin /EXPORTS "%DIR%\dxgi.dll"
exit /b %ERRORLEVEL%
