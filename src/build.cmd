@echo off
rem Builds "..\LumaGuard Desktop.exe". Needs Visual Studio Build Tools with the C++ workload.
setlocal
cd /d "%~dp0"
for /f "usebackq delims=" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -property installationPath`) do set VS=%%i
call "%VS%\VC\Auxiliary\Build\vcvars64.bat" >nul 2>nul || exit /b 1
if not exist obj mkdir obj
rc /nologo /fo obj\app.res app.rc || exit /b 1
cl /nologo /std:c++20 /permissive- /W4 /wd4244 /O1 /GL /MT /EHsc /utf-8 /Foobj\ main.cpp obj\app.res /Fe"..\LumaGuard Desktop.exe" /link /LTCG /SUBSYSTEM:WINDOWS /MANIFEST:NO user32.lib gdi32.lib shell32.lib comctl32.lib dwmapi.lib uxtheme.lib powrprof.lib dxva2.lib ole32.lib oleaut32.lib wbemuuid.lib advapi32.lib winhttp.lib ws2_32.lib iphlpapi.lib crypt32.lib gdiplus.lib delayimp.lib /DELAYLOAD:winhttp.dll /DELAYLOAD:ws2_32.dll /DELAYLOAD:iphlpapi.dll /DELAYLOAD:crypt32.dll /DELAYLOAD:dxva2.dll /DELAYLOAD:gdiplus.dll
