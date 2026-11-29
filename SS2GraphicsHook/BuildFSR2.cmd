@echo off
setlocal
set "FSR2_CONFIG=%~1"
if "%FSR2_CONFIG%"=="" set "FSR2_CONFIG=Release"
if /I not "%FSR2_CONFIG%"=="Release" if /I not "%FSR2_CONFIG%"=="Debug" (
  echo Usage: BuildFSR2.cmd [Release^|Debug] [MD^|MT]
  exit /b 1
)
rem Quoted generator expression below avoids cmd interpretation of angle brackets.
if /I "%~2"=="MT" (
  cmake -S "%~dp0third_party\FSR2" -B "%~dp0third_party\FSR2\build-ss2" -G "Visual Studio 17 2022" -A x64 "-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded$<$<CONFIG:Debug>:Debug>"
) else (
  cmake -S "%~dp0third_party\FSR2" -B "%~dp0third_party\FSR2\build-ss2" -G "Visual Studio 17 2022" -A x64 "-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded$<$<CONFIG:Debug>:Debug>DLL"
)
if errorlevel 1 exit /b 1
cmake --build "%~dp0third_party\FSR2\build-ss2" --config %FSR2_CONFIG% --parallel
if errorlevel 1 exit /b 1
set "FSR2_SUFFIX="
if /I "%FSR2_CONFIG%"=="Debug" set "FSR2_SUFFIX=d"
if not exist "%~dp0third_party\FSR2\bin\ffx_fsr2_api\ffx_fsr2_api_x64%FSR2_SUFFIX%.lib" (
  echo ERROR: The FSR2 core library was not produced in the expected output directory.
  exit /b 1
)
if not exist "%~dp0third_party\FSR2\bin\ffx_fsr2_api\ffx_fsr2_api_dx11_x64%FSR2_SUFFIX%.lib" (
  echo ERROR: The FSR2 DX11 library was not produced in the expected output directory.
  exit /b 1
)
echo FSR 2 libraries built in "%~dp0third_party\FSR2\bin\ffx_fsr2_api".
echo Import SS2FSR2.props and add SS2FSR2Backend.cpp once to the SS2GraphicsHook project.
