@echo off
setlocal
if not defined MSYS2_ROOT set "MSYS2_ROOT=C:\msys64"
where gcc.exe >nul 2>nul
if errorlevel 1 if exist "%MSYS2_ROOT%\ucrt64\bin\gcc.exe" set "PATH=%MSYS2_ROOT%\ucrt64\bin;%PATH%"
where py.exe >nul 2>nul
if errorlevel 1 (
    python "%~dp0build.py" %*
) else (
    py -3 "%~dp0build.py" %*
)
exit /b %errorlevel%
