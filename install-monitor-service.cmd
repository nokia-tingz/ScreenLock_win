@echo off
setlocal
cd /d "%~dp0"
echo 需要管理员权限。安装 LockCountdownMonitor 服务...
net session >nul 2>&1
if errorlevel 1 (
    echo 请以管理员身份运行此脚本。
    exit /b 1
)
set "BINDIR=%~dp0"
sc query LockCountdownMonitor >nul 2>&1
if not errorlevel 1 (
    echo 服务已存在，先停止并删除...
    sc stop LockCountdownMonitor
    timeout /t 2 /nobreak >nul
    sc delete LockCountdownMonitor
    timeout /t 2 /nobreak >nul
)
sc create LockCountdownMonitor binPath= "\"%BINDIR%LockScreenMonitorService.exe\"" start= auto DisplayName= "Lock Countdown Monitor"
if errorlevel 1 exit /b 1
sc description LockCountdownMonitor "Watch lock10/lock60; lock workstation when monitored process exits."
sc start LockCountdownMonitor
if errorlevel 1 exit /b 1
echo 安装完成。请确认同目录下存在 lock-helper.exe
exit /b 0
