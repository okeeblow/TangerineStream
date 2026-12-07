@echo off
rem Requires the MINGW32 build tools, Python 3.8 or newer, and NSIS with x86 Unicode support.
setlocal EnableExtensions DisableDelayedExpansion
if not defined TANGERINE_BUILD_ROOT set "TANGERINE_BUILD_ROOT=%~dp0..\TangerineStream-scratch"
for %%I in ("%TANGERINE_BUILD_ROOT%") do set "TANGERINE_BUILD_ROOT=%%~fI"
call "%~dp0build.bat" msys2 x86 --release-payload --no-pause
if errorlevel 1 exit /b %errorlevel%
python "%~dp0tools\release\package.py" "%TANGERINE_BUILD_ROOT%\build-mingw32\release-payload-Release.txt"
exit /b %errorlevel%
