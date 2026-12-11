@echo off
chcp 65001 >nul
title 喵喵机 E2 真机点阵系统模拟器
cd /d "%~dp0"

REM 后台静默启动本地点阵字库与静态资源服务 (127.0.0.1:8788)
start "MiaopaperSimServer" /min python -m http.server 8788 --bind 127.0.0.1 --directory "%~dp0web"
timeout /t 1 /nobreak >nul

REM 优先以无地址栏独立桌面软件窗口 (--app 模式) 启动 Edge 或 Chrome
where msedge >nul 2>nul
if %ERRORLEVEL% EQU 0 (
    start "" msedge --app="http://127.0.0.1:8788/simulator.html" --window-size=1340,860
    exit /b 0
)

if exist "C:\Program Files (x86)\Microsoft\Edge\Application\msedge.exe" (
    start "" "C:\Program Files (x86)\Microsoft\Edge\Application\msedge.exe" --app="http://127.0.0.1:8788/simulator.html" --window-size=1340,860
    exit /b 0
)

if exist "C:\Program Files\Google\Chrome\Application\chrome.exe" (
    start "" "C:\Program Files\Google\Chrome\Application\chrome.exe" --app="http://127.0.0.1:8788/simulator.html" --window-size=1340,860
    exit /b 0
)

start "" "http://127.0.0.1:8788/simulator.html"
