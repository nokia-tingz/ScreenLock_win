@echo off
setlocal
net session >nul 2>&1
if errorlevel 1 (
    echo 请以管理员身份运行。
    exit /b 1
)
sc stop LockCountdownMonitor
timeout /t 2 /nobreak >nul
sc delete LockCountdownMonitor
echo 已卸载服务（若曾安装）。
exit /b 0
