@echo off
chcp 65001 >nul
title Miaopaper E2 安卓手机 HTTPS 无线调试启动器
cd /d "%~dp0"
echo ====================================================================
echo   正在后台启动本地控制台服务 (端口 8765 / 8443)...
echo ====================================================================
start "MiaopaperLocalServer" /min python tools\android_deploy_server.py
timeout /t 2 /nobreak >nul
echo.
echo ====================================================================
echo   正在建立免费 HTTPS 公网安全隧道 (无需配证书、不惧校园网/公司网隔离)...
echo   稍后屏幕下方会出现形如 https://xxxx.lhr.life 的网址及二维码！
echo   用【安卓手机 Chrome 或 Edge】扫码或输入该 https 网址即可直连 E2 蓝牙！
echo ====================================================================
echo.
ssh -o StrictHostKeyChecking=no -o ServerAliveInterval=30 -R 80:127.0.0.1:8765 nokey@localhost.run
pause
