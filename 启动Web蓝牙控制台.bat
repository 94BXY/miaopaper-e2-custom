@echo off
chcp 65001 >nul
title Miaopaper E2 Web 蓝牙控制台本地服务
cd /d "%~dp0web"
echo ============================================================
echo   Miaopaper E2 Web 蓝牙控制台正在启动...
echo   浏览器将自动打开 http://127.0.0.1:8765
echo   (请使用 Edge 或 Chrome 浏览器以支持 Web Bluetooth 无线连接)
echo   使用期间请勿关闭本窗口，按 Ctrl+C 可停止服务。
echo ============================================================
start "" "http://127.0.0.1:8765"
python -m http.server 8765 --bind 127.0.0.1
