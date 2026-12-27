@echo off
setlocal
set "DIR=%~dp0"
if exist "%DIR%tools\rapid\rapid.exe" (
    "%DIR%tools\rapid\rapid.exe" %*
) else if exist "%DIR%tools\rapid\rapid" (
    "%DIR%tools\rapid\rapid" %*
) else (
    echo rapid: binary not found; build with: cd "%DIR%" ^&^& rapidc tools\rapid\rapid.rapid -o tools\rapid\rapid.exe
    exit /b 1
)