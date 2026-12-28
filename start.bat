@echo off
rem Build (if needed) and run the router and web UI on Windows.
cd /d "%~dp0"
cmake -S . -B build || exit /b 1
cmake --build build --config Release || exit /b 1
set ROUTER=build\ai-router.exe
if exist build\Release\ai-router.exe set ROUTER=build\Release\ai-router.exe
start "ai-router" %ROUTER% --config config.json
python webui\server.py --config config.json
