@echo off
rem Configure + build with Ninja, then run the tests.
rem Usage: scripts\build.bat [Release|Debug]
rem Compiler: MSYS2 GCC (C:\msys64\mingw64) if present, else MSVC.
rem Set LOB_BUILD_DIR to override the build directory (useful for very long repo paths).
setlocal
set CONFIG=%1
if "%CONFIG%"=="" set CONFIG=Release
if "%LOB_BUILD_DIR%"=="" set LOB_BUILD_DIR=build

if exist "C:\msys64\mingw64\bin\g++.exe" (
  set "PATH=C:\msys64\mingw64\bin;%PATH%"
  set CXX=g++
  goto :build
)

where cl >nul 2>nul
if not errorlevel 1 goto :build

set VCVARS=
for %%Y in (2022 2019) do for %%E in (Community Professional Enterprise BuildTools) do (
  for %%R in ("%ProgramFiles%" "%ProgramFiles(x86)%") do (
    if exist "%%~R\Microsoft Visual Studio\%%Y\%%E\VC\Auxiliary\Build\vcvars64.bat" (
      if not defined VCVARS set "VCVARS=%%~R\Microsoft Visual Studio\%%Y\%%E\VC\Auxiliary\Build\vcvars64.bat"
    )
  )
)
if not defined VCVARS (
  echo No C++ compiler found. Install MSYS2 GCC or Visual Studio C++ tools + Windows SDK.
  exit /b 1
)
call "%VCVARS%" >nul || exit /b 1

:build
cmake -S . -B "%LOB_BUILD_DIR%" -G Ninja -DCMAKE_BUILD_TYPE=%CONFIG% || exit /b 1
cmake --build "%LOB_BUILD_DIR%" || exit /b 1
ctest --test-dir "%LOB_BUILD_DIR%" --output-on-failure || exit /b 1
