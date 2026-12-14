@echo off
call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars32.bat" >nul
cd /d "%~dp0"
if not exist build_map mkdir build_map
cl /nologo /std:c++17 /O2 /MT /EHsc /W4 /LD /DNOMINMAX /I src /Fobuild\ src\plugin\plugin.cpp build\marvel_mp_core.lib ws2_32.lib winhttp.lib iphlpapi.lib advapi32.lib /link /MAP:build_map\marvel_mp.map /OUT:build_map\marvel_mp.dll >nul
