@echo off
setlocal

if not exist build mkdir build

where cl >nul 2>&1
if %ERRORLEVEL%==0 (
    where rc >nul 2>&1
    if %ERRORLEVEL%==0 goto :build_msvc
)

where g++ >nul 2>&1
if %ERRORLEVEL%==0 (
    where windres >nul 2>&1
    if %ERRORLEVEL%==0 goto :build_mingw
)

echo [ERROR] No supported compiler found.
echo Please run this script from a Visual Studio Developer Command Prompt (cl + rc)
echo or ensure MinGW-w64 (g++ + windres) is in PATH.
exit /b 1

:build_msvc
echo [S9Dock] Building with MSVC...
rc /nologo /i src /fo build\S9Dock.res src\S9Dock.rc
if errorlevel 1 exit /b 1

cl /nologo /std:c++17 /EHsc /O2 /MT /utf-8 /DUNICODE /D_UNICODE /D_CRT_SECURE_NO_WARNINGS ^
    src\S9Dock.cpp build\S9Dock.res ^
    /Fe:build\S9Dock.exe /Fo:build\ ^
    /link /SUBSYSTEM:WINDOWS ^
    user32.lib gdi32.lib gdiplus.lib hid.lib setupapi.lib dwmapi.lib ole32.lib shell32.lib advapi32.lib uuid.lib
if errorlevel 1 exit /b 1

cl /nologo /std:c++17 /EHsc /O2 /MT /utf-8 /DUNICODE /D_UNICODE ^
    src\hidprobe.cpp ^
    /Fe:build\hidprobe.exe /Fo:build\ ^
    /link /SUBSYSTEM:CONSOLE ^
    setupapi.lib hid.lib
if errorlevel 1 exit /b 1

del /q build\*.obj >nul 2>&1
echo [S9Dock] Build succeeded: build\S9Dock.exe, build\hidprobe.exe
exit /b 0

:build_mingw
echo [S9Dock] Building with MinGW-w64...
windres -I src src\S9Dock.rc -O coff -o build\S9Dock.res
if errorlevel 1 exit /b 1

g++ -O2 -std=c++17 -municode -mwindows -static -static-libgcc -static-libstdc++ ^
    src\S9Dock.cpp build\S9Dock.res -o build\S9Dock.exe ^
    -luser32 -lgdi32 -lgdiplus -lhid -lsetupapi -ldwmapi -lole32 -lshell32 -ladvapi32 -luuid
if errorlevel 1 exit /b 1

g++ -O2 -std=c++17 -municode -static -static-libgcc -static-libstdc++ ^
    src\hidprobe.cpp -o build\hidprobe.exe ^
    -lsetupapi -lhid
if errorlevel 1 exit /b 1

del /q build\*.obj build\*.o >nul 2>&1
echo [S9Dock] Build succeeded: build\S9Dock.exe, build\hidprobe.exe
exit /b 0
