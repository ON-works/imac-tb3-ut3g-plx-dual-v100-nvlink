@echo off
call G:\BuildEnv\SetupBuildEnv.cmd amd64 >nul
set "INCLUDE=%INCLUDE%;G:\Program Files\Windows Kits\10\Include\10.0.22621.0\um;G:\Program Files\Windows Kits\10\Include\10.0.22621.0\shared;G:\Program Files\Windows Kits\10\Include\10.0.22621.0\ucrt"
set "LIB=%LIB%;G:\Program Files\Windows Kits\10\Lib\10.0.22621.0\um\x64;G:\Program Files\Windows Kits\10\Lib\10.0.22621.0\ucrt\x64"
set "DIR=D:\v100-logs\windows\control-dx12-managed-20261201\stage2-dxgi-proxy"

ml64.exe /nologo /c /Fo"%DIR%\dxgi_thunks.obj" "%DIR%\dxgi_thunks.asm"
if errorlevel 1 exit /b %ERRORLEVEL%

cl.exe /nologo /O2 /MT /EHsc /W3 /LD "%DIR%\dxgi_fence_proxy.cpp" "%DIR%\dxgi_thunks.obj" /Fo"%DIR%\dxgi_fence_proxy.obj" /Fe"%DIR%\dxgi.dll" /link /DEF:"%DIR%\dxgi_proxy.def" /IMPLIB:"%DIR%\dxgi_proxy.lib"
if errorlevel 1 exit /b %ERRORLEVEL%

dumpbin /EXPORTS "%DIR%\dxgi.dll"
exit /b %ERRORLEVEL%
