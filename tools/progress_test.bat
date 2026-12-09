@echo off
setlocal
cd /d "%~dp0.."
call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
if not exist build\test mkdir build\test
cl /nologo /std:c++20 /utf-8 /O2 /MT /W4 /EHa /DUNICODE /Fobuild\test\ tools\progress_test.cpp src\progress.cpp /link /OUT:build\test\progress_test.exe user32.lib kernel32.lib || exit /b 1
