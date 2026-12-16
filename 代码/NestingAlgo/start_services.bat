@echo off
REM WorkflowX Service Launcher
REM Auto-start: http_server.exe, file_server.py, serve_integrate_test_tool.py
REM Uses relative paths for portability

setlocal enabledelayedexpansion

REM Get script directory (with trailing backslash)
set "SCRIPT_DIR=%~dp0"

REM Define relative paths
set "HTTP_SERVER_DIR=%SCRIPT_DIR%build\src\bin\RelWithDebInfo"
set "HTTP_SERVER_EXE=http_server.exe"
set "SCRIPT_DIR_PATH=%SCRIPT_DIR%script"
set "INTEGRATE_TOOL_DIR=%SCRIPT_DIR%script\integrate_test_tool"

echo Starting all services in separate windows...
echo.
echo [DEBUG] Script directory: %SCRIPT_DIR%
echo [DEBUG] HTTP Server path: %HTTP_SERVER_DIR%\%HTTP_SERVER_EXE%
echo [DEBUG] File Server dir: %SCRIPT_DIR_PATH%
echo [DEBUG] Integrate Tool dir: %INTEGRATE_TOOL_DIR%
echo.

REM Launch HTTP Server (Window 1)
if exist "%HTTP_SERVER_DIR%\%HTTP_SERVER_EXE%" (
    echo [OK] Launching HTTP Server...
    start "HTTP Server" /D "%HTTP_SERVER_DIR%" cmd /k "%HTTP_SERVER_EXE%"
) else (
    echo [ERROR] HTTP Server not found: %HTTP_SERVER_DIR%\%HTTP_SERVER_EXE%
)

REM Wait 1 second to ensure HTTP Server starts first
timeout /t 1 /nobreak >/dev/null

REM Launch File Server (Window 2)
if exist "%SCRIPT_DIR_PATH%\file_server.py" (
    echo [OK] Launching File Server...
    start "File Server" cmd /k "cd /d "%SCRIPT_DIR_PATH%" && python file_server.py"
) else (
    echo [ERROR] File Server not found: %SCRIPT_DIR_PATH%\file_server.py
)

REM Wait 1 second
timeout /t 1 /nobreak >/dev/null

REM Launch Integrate Test Tool (Window 3)
if exist "%INTEGRATE_TOOL_DIR%\serve_integrate_test_tool.py" (
    echo [OK] Launching Integrate Test Tool...
    start "Integrate Test Tool" cmd /k "cd /d "%INTEGRATE_TOOL_DIR%" && python serve_integrate_test_tool.py"
) else (
    echo [ERROR] Integrate Test Tool not found: %INTEGRATE_TOOL_DIR%\serve_integrate_test_tool.py
)

echo.
echo Services launched in separate windows successfully!
echo.
echo Services started:
echo   - HTTP Server (http_server.exe)
echo   - File Server (file_server.py)
echo   - Integrate Test Tool (serve_integrate_test_tool.py)
echo.
echo Press any key to close this window...
pause >/dev/null
