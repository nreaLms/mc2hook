@echo off
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0tools\CompileShaders.ps1"
if errorlevel 1 (
  echo Shader compilation failed. Do not build until fixed.
  pause
  exit /b 1
)
pause
