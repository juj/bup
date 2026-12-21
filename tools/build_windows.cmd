@echo off
rem Builds bup on Windows with Visual Studio 2019 or newer (C++ workload).
rem
rem   tools\build_windows.cmd [ninja arguments, e.g. a target name]
rem
rem The first run downloads vcpkg into build-vcpkg\ and builds OpenSSL and
rem nlohmann-json with it; set VCPKG_ROOT to use an existing vcpkg instead.
setlocal
cd /d "%~dp0.."
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" echo Visual Studio 2019 or newer is required.& exit /b 1
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
if not defined VSDIR echo The Visual Studio C++ workload is not installed.& exit /b 1

if not defined VCPKG_ROOT set "VCPKG_ROOT=%CD%\build-vcpkg"
if not exist "%VCPKG_ROOT%\scripts\buildsystems\vcpkg.cmake" (
  git clone --depth 1 https://github.com/microsoft/vcpkg.git "%VCPKG_ROOT%" || exit /b 1
)
if not exist "%VCPKG_ROOT%\vcpkg.exe" call "%VCPKG_ROOT%\bootstrap-vcpkg.bat" -disableMetrics || exit /b 1
if not exist "%VCPKG_ROOT%\installed\x64-windows-static\include\openssl\ssl.h" (
  "%VCPKG_ROOT%\vcpkg.exe" install openssl:x64-windows-static nlohmann-json:x64-windows-static --clean-after-build || exit /b 1
)

rem vcvars overwrites VCPKG_ROOT in some Visual Studio versions.
set "BUP_VCPKG=%VCPKG_ROOT%"
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
set "VCPKG_ROOT=%BUP_VCPKG%"
set "PATH=%PATH%;%VSDIR%\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin;%VSDIR%\Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja"
if not exist build\build.ninja cmake -S . -B build -G Ninja -DCMAKE_CXX_COMPILER=cl || exit /b 1
ninja -C build %*
