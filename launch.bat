@echo off
title GC Visualizer Launcher

:: ── Step 1: Build if exe is missing or source is newer ──
echo [1/3] Checking build...
if not exist gc_server.exe goto build
for /f %%A in ('powershell -nologo -command "(Get-Item gc_server.c).LastWriteTime -gt (Get-Item gc_server.exe).LastWriteTime"') do (
    if "%%A"=="True" goto build
)
echo        gc_server.exe is up to date. Skipping build.
goto run

:build
echo [1/3] Compiling gc_server.c...
gcc -Wall -O2 gc_server.c -o gc_server.exe -lws2_32 -lpsapi
if %ERRORLEVEL% neq 0 (
    echo.
    echo  ERROR: Build failed. Make sure GCC is installed and in your PATH.
    pause
    exit /b 1
)
echo        Build successful.

:run
:: ── Step 2: Start backend in background ──
echo [2/3] Starting backend server (localhost:8080)...
start /B "" gc_server.exe

:: ── Step 3: Wait for server to be ready, then open browser ──
echo [3/3] Opening browser...
timeout /t 1 /nobreak >nul

:: Try to find a browser or use default association
start "" "%~dp0index.html"

echo.
echo  GC Visualizer is running!
echo  Backend : http://localhost:8080
echo  Frontend: index.html (opened in browser)
echo.
echo  Press Ctrl+C or close this window to stop the backend server.
echo.

:: Keep the window alive so the background server stays up
:keepalive
timeout /t 60 /nobreak >nul
goto keepalive
