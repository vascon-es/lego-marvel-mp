@echo off
setlocal
cd /d "%~dp0"

set "OUT_DIR=%~1"
if "%OUT_DIR%"=="" set "OUT_DIR=build"

set "VS_VCVARS=C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars32.bat"
if not exist "%VS_VCVARS%" (
  echo Visual Studio 2022 Build Tools x86 environment was not found.
  exit /b 1
)
call "%VS_VCVARS%" >nul
if errorlevel 1 exit /b 1

if not exist "%OUT_DIR%" mkdir "%OUT_DIR%"
cl /nologo /std:c++17 /O2 /MT /EHsc /W4 /utf-8 /c /DNOMINMAX /I src /Fo%OUT_DIR%\ src\runtime\mp_net.cpp src\runtime\input_bridge.cpp src\runtime\player_state.cpp src\runtime\multiplayer.cpp src\runtime\marvel_adapter.cpp src\runtime\frame_hook.cpp src\runtime\overlay.cpp src\runtime\steam_save_hook.cpp
if errorlevel 1 exit /b 1
lib /nologo /OUT:%OUT_DIR%\marvel_mp_core.lib %OUT_DIR%\mp_net.obj %OUT_DIR%\input_bridge.obj %OUT_DIR%\player_state.obj %OUT_DIR%\multiplayer.obj %OUT_DIR%\marvel_adapter.obj %OUT_DIR%\frame_hook.obj %OUT_DIR%\overlay.obj %OUT_DIR%\steam_save_hook.obj
if errorlevel 1 exit /b 1

cl /nologo /std:c++17 /O2 /MT /EHsc /W4 /utf-8 /LD /DNOMINMAX /I src /Fo%OUT_DIR%\ src\plugin\plugin.cpp %OUT_DIR%\marvel_mp_core.lib ws2_32.lib winhttp.lib iphlpapi.lib advapi32.lib /link /OUT:%OUT_DIR%\marvel_mp.dll
if errorlevel 1 exit /b 1

cl /nologo /std:c++17 /O2 /MT /EHsc /W4 /utf-8 /DUNICODE /D_UNICODE /Fe:%OUT_DIR%\MarvelMPLauncher.exe src\launcher\launcher.cpp shell32.lib user32.lib /link /SUBSYSTEM:WINDOWS
if errorlevel 1 exit /b 1

copy /Y marvel_mp.ini %OUT_DIR%\marvel_mp.ini >nul
echo Built %OUT_DIR%\MarvelMPLauncher.exe and %OUT_DIR%\marvel_mp.dll (Win32).
