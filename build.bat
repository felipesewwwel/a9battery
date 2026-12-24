@echo off
rem Builds a9battery.exe with MinGW-w64 GCC (winget install BrechtSanders.WinLibs.POSIX.UCRT)
where gcc >nul 2>nul || set "PATH=%LOCALAPPDATA%\Microsoft\WinGet\Packages\BrechtSanders.WinLibs.POSIX.UCRT_Microsoft.Winget.Source_8wekyb3d8bbwe\mingw64\bin;%PATH%"
gcc -Os -s -municode -mwindows -Wall -o a9battery.exe a9battery.c -lsetupapi -lhid -lgdi32 -luser32 -lshell32 -ladvapi32
if errorlevel 1 exit /b 1
echo Built a9battery.exe
