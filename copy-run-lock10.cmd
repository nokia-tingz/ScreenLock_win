@echo off
setlocal
rem 由计划任务 plana 在用户登录 / 解锁时调用。源目录就是本脚本所在目录（%~dp0），
rem 所以整个 output 包放在哪都能用，不需要再硬编码工作区路径。
rem
rem 注意：lock-helper.exe 不再随 lock10/60 一起复制到 C:\tmp\，
rem 改为通过环境变量 LOCK_HELPER_PATH 把部署目录里的 helper 路径传给 lock10/60
rem （以及它的看门狗子进程，子进程会继承环境块）。
rem lock_action.h 优先按这个变量查 helper，找不到再退回「与当前 exe 同目录」。

set "SCRIPT_DIR=%~dp0"
set "SRC10=%SCRIPT_DIR%source10.exe"
set "SRC60=%SCRIPT_DIR%source60.exe"
set "DST10=C:\tmp\lock10.exe"
set "DST60=C:\tmp\lock60.exe"

if not exist "%SRC10%" (
    echo 源文件不存在: %SRC10%
    exit /b 1
)
if not exist "%SRC60%" (
    echo 源文件不存在: %SRC60%
    exit /b 1
)

if not exist "C:\tmp\" mkdir "C:\tmp"

copy /Y "%SRC10%" "%DST10%"
if errorlevel 1 (
    echo 复制 lock10.exe 失败。
    exit /b 1
)
copy /Y "%SRC60%" "%DST60%"
if errorlevel 1 (
    echo 复制 lock60.exe 失败。
    exit /b 1
)

set "RUN_EXE="
if /I "%USERNAME%"=="tingz" set "RUN_EXE=%DST60%"
if /I "%USERNAME%"=="Oscar" set "RUN_EXE=%DST10%"

if not defined RUN_EXE (
    echo 当前用户 "%USERNAME%" 未配置启动程序（仅支持 tingz -^> lock60.exe，Oscar -^> lock10.exe）。
    exit /b 1
)

set "LOCK_HELPER_PATH=%SCRIPT_DIR%lock-helper.exe"
if not exist "%LOCK_HELPER_PATH%" (
    echo 警告: lock-helper.exe 不存在于 %LOCK_HELPER_PATH%，锁屏会退回系统 API。
)

start "" "%RUN_EXE%"
