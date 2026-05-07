@echo off
setlocal

set PRESET=vs2022-x64

echo [SilentLens] Configuring with preset: %PRESET%
cmake --preset %PRESET%
if errorlevel 1 (
    echo [SilentLens] CMake configure failed.
    pause
    exit /b 1
)

set SLN=build\%PRESET%\SilentLens.sln
if not exist "%SLN%" (
    echo [SilentLens] Solution not found at %SLN%
    pause
    exit /b 1
)

echo [SilentLens] Opening %SLN% ...
start "" "%SLN%"
