# LockCountdown 部署包

定时锁屏 / 强制锁屏的完整方案。登录或解锁机器会自动启动倒计时窗口（`tingz` 用 60 分钟版，`Oscar` 用 10 分钟版），时间到、按 `Ctrl+Shift+L`、或被任务管理器结束都会触发锁屏。

---

## 目录结构

```
output/
├── README.md                       本文件
├── LockScreenMonitorService.exe    Windows 服务（以 SYSTEM 运行）
├── lock-helper.exe                 锁屏入口（被服务和倒计时程序共同调用）
├── source10.exe                    10 分钟倒计时程序（部署时复制成 lock10.exe）
├── source60.exe                    60 分钟倒计时程序（部署时复制成 lock60.exe）
├── install-monitor-service.cmd     管理员运行：安装 / 启动服务
├── uninstall-monitor-service.cmd   管理员运行：停止 / 卸载服务
├── create-plana-task.ps1           管理员运行：注册计划任务 \plana
├── copy-run-lock10.cmd             由 plana 在登录 / 解锁时调用
└── src/                            源码（用 MinGW 重编需要）
    ├── LockScreenMonitorService.cpp
    ├── lock-helper.cpp
    ├── source10.cpp
    ├── source60.cpp
    ├── countdown_ipc.h
    ├── lock_action.h
    └── build-lock-tools.ps1
```

`output/` 整体放到任意目录都能用（路径里建议不要含空格），下面以 `C:\chia\v2\` 为例。

---

## 整体逻辑

```mermaid
flowchart TD
    subgraph SetupPhase ["一次性安装（管理员）"]
        Inst1["install-monitor-service.cmd"]
        Inst2["create-plana-task.ps1"]
        Inst1 --> SVC0["sc create LockCountdownMonitor<br/>start= auto"]
        Inst2 --> PT0["Task Scheduler \\plana<br/>触发器=任意用户登录/解锁<br/>Principal=BUILTIN\\Users"]
    end

    subgraph LoginFlow ["每次登录 / 解锁"]
        L1["用户登录或解锁屏幕"]
        L1 --> PT["计划任务 \\plana 触发"]
        PT --> CRL["copy-run-lock10.cmd<br/>把 source10/60 复制到 C:\\tmp\\<br/>导出 LOCK_HELPER_PATH 指向部署目录"]
        CRL --> LX{"%USERNAME%"}
        LX -- "tingz" --> L60["启动 C:\\tmp\\lock60.exe<br/>60 分钟倒计时"]
        LX -- "Oscar" --> L10["启动 C:\\tmp\\lock10.exe<br/>10 分钟倒计时"]
    end

    subgraph UserSession ["用户会话（lock10 / lock60 主进程）"]
        L10 -.同 EXE --watchdog.-> W10["看门狗子进程"]
        L60 -.同 EXE --watchdog.-> W60["看门狗子进程"]
        L10 -- "pipe 注册 + 60s 心跳" --> PIPE
        L60 -- "pipe 注册 + 60s 心跳" --> PIPE
    end

    subgraph SystemService ["LockCountdownMonitor 服务 SYSTEM"]
        PIPE["命名管道<br/>\\\\.\\pipe\\LockCountdownMonitor<br/>多 listener + PID 去重"]
        PIPE --> WT["WatchMainProcess 线程<br/>WaitForSingleObject(hMain)"]
        WT -- "主进程退出" --> EP["EnsurePlanaTaskNow<br/>SYSTEM 跑 create-plana-task.ps1<br/>(plana 不在就重建)"]
        EP --> LIS["LockInteractiveSession<br/>WTSEnumerateSessions 找 WTSActive"]
        LIS -- "CreateProcessAsUserW" --> LH["lock-helper.exe<br/>(用户会话内)"]
    end

    L10 -- "倒计时归零 / Ctrl+Shift+L" --> RLH
    L60 -- "倒计时归零 / Ctrl+Shift+L" --> RLH
    W10 -- "主被杀" --> RLH
    W60 -- "主被杀" --> RLH
    L10 -- "看门狗被杀" --> RLH
    L60 -- "看门狗被杀" --> RLH

    RLH["RequestLockViaHelper<br/>先看 LOCK_HELPER_PATH<br/>再找同目录 lock-helper.exe"]
    RLH --> LH
    LH --> LWS["LockWorkStation()"]

    EP -. "幂等覆盖" .-> PT
```

锁屏入口收口到 `lock-helper.exe`，所有路径都会在 `lock-helper-plana.log` 里留 `startup` 行，方便事后查。

---

## 全新机器部署步骤

> 假设你把整个 `output/` 拷到了 `C:\chia\v2\`（路径可以换，但**避免含空格**）。

### 1. 准备目录与文件

把 `output/` 整个目录复制到目标位置。例如：

```cmd
xcopy /E /I /Y \\some-share\output C:\chia\v2
```

确认目标里至少有这几个文件：

- `LockScreenMonitorService.exe`
- `lock-helper.exe`
- `source10.exe`, `source60.exe`
- `install-monitor-service.cmd`, `uninstall-monitor-service.cmd`
- `create-plana-task.ps1`
- `copy-run-lock10.cmd`

### 2. 根据目标机器的用户名调整 `copy-run-lock10.cmd`

打开 `C:\chia\v2\copy-run-lock10.cmd`，找到末尾这两行：

```cmd
if /I "%USERNAME%"=="tingz" set "RUN_EXE=%DST60%"
if /I "%USERNAME%"=="Oscar" set "RUN_EXE=%DST10%"
```

按目标机器实际用户名修改（例如把 `tingz` 换成新机器上需要走 60 分钟版的用户名）。**支持多用户**：每个用户加一行即可。如果不属于任何一个用户名，脚本会退出码 1，但不会影响锁屏服务运行——只是不会自动启动倒计时窗口。

> 其他变量（`SCRIPT_DIR`、`DST10`、`DST60`、`LOCK_HELPER_PATH`）都已经基于 `%~dp0` 做成相对路径，不需要改。

### 3. 用管理员权限安装

打开一个**以管理员身份运行**的 `cmd` 或 PowerShell，逐条执行：

```cmd
cd /d C:\chia\v2
install-monitor-service.cmd
powershell -NoProfile -ExecutionPolicy Bypass -File create-plana-task.ps1
```

预期结果：

- `install-monitor-service.cmd` 末尾打印「安装完成」，`sc query LockCountdownMonitor` 显示 `STATE: 4 RUNNING`
- `create-plana-task.ps1` 末尾打印 `[plana] Success.`，`schtasks /Query /TN "\plana"` 显示 `Ready`

### 4. 注销并重新登录（或锁屏后解锁）

让 plana 触发一次：

- `copy-run-lock10.cmd` 会把 `source10.exe` / `source60.exe` 复制到 `C:\tmp\`，set 环境变量 `LOCK_HELPER_PATH` 指向部署目录里的 `lock-helper.exe`，再按用户名启动 `C:\tmp\lock10.exe` 或 `C:\tmp\lock60.exe`
- 倒计时窗口出现 = 一切正常

### 5. 验证锁屏链路

| 触发动作 | 预期结果 |
|---|---|
| 倒计时归零 | 屏幕锁；`lock-helper-plana.log` 末尾多 `startup` 行 |
| 按 `Ctrl+Shift+L` | 同上 |
| 任务管理器「详细信息」结束 `lock10.exe` / `lock60.exe`（任一） | 屏幕锁；服务 + helper 都会留日志 |
| 任务管理器「进程」结束任务（主 + 看门狗一起死） | 屏幕锁；`LockCountdownMonitor.log` 看到 `WatchMainProcess fired` → `EnsurePlanaTaskNow exit=0` → `lock-helper spawned` |

---

## 文件落地与日志位置

- `C:\tmp\lock10.exe`, `C:\tmp\lock60.exe`  
  由 `copy-run-lock10.cmd` 每次登录 / 解锁时刷新（覆盖式拷贝）。`lock-helper.exe` 不再复制到 `C:\tmp\`；`copy-run-lock10.cmd` 通过 `LOCK_HELPER_PATH` 环境变量把部署目录里的 helper 路径传给 lock10/60。
- `<output 目录>\LockCountdownMonitor.log`  
  服务诊断日志：服务起停、管道注册（`pipe accepted pid=X`）、watch 触发、`EnsurePlanaTaskNow` 结果、`LockInteractiveSession` 每一步 GetLastError。
- `<output 目录>\lock-helper-plana.log`  
  lock-helper 诊断日志：每次锁屏的 `startup` 行，以及（管理员手跑时）的 plana 探测/创建结果。
- `<output 目录>\create-plana-task.log`  
  脚本以非交互方式（被 helper 或 service 拉起）跑时的输出落盘。
- `%TEMP%\plana-task-import.xml`  
  注册任务时的中转 XML，失败时如果加了 `-KeepTempXmlOnFailure` 会保留。

---

## 注意事项 / 排错

### 必须管理员

- `install-monitor-service.cmd` / `uninstall-monitor-service.cmd` 需要管理员才能 `sc create` / `sc delete`
- `create-plana-task.ps1` 需要管理员才能 `Register-ScheduledTask`（非管理员退出码 2，并在 `create-plana-task.log` 里记录原因）

### 路径避免空格

服务的 `binPath` 引号 + 含空格目录在 `sc create` 上很容易踩坑。建议放 `C:\chia\v2\` 或类似简洁路径。

### `\plana` 任务的设计

- 触发器：**任何用户登录 / 任何用户解锁**（XML 里 `<LogonTrigger />` + `<SessionStateChangeTrigger>` 不带 `<UserId>`）
- Principal：`<GroupId>S-1-5-32-545</GroupId>` —— BUILTIN\\Users 的 well-known SID，与系统语言无关
- 谁注册的不影响触发对象。SYSTEM 注册的 plana 对 tingz / Oscar 同样生效

### 服务会自动重建 plana

任意 lock10 / lock60 主进程退出后，服务都会以 SYSTEM 身份 **`Register-ScheduledTask -Force`** 一次。所以人为删掉 plana 后下一次锁屏链路触发时就会自动补回。

### 管道注册有重试 + 心跳

- lock10 / lock60 启动时 `TryRegisterWithMonitorServiceOnce` 最多 5 次重试 + `WaitNamedPipeW`
- 之后由 `StartMonitorServiceHeartbeat(60000)` 每 60 秒重发，**服务端按 PID 去重**，所以即便服务比 lock10 晚启动、或被重装，也能自我修复

### 会话切换的兜底

服务侧 `LockInteractiveSession` 先试 `WTSGetActiveConsoleSessionId`，失败再 `WTSEnumerateSessionsW` 找一个 `WTSActive` 会话，最多 5 次。覆盖控制台 sid 与实际登录 sid 不一致的情况（典型 Windows 10 会出现）。

### 用户名匹配是大小写不敏感的

`copy-run-lock10.cmd` 里用了 `if /I`，所以 `Tingz` / `TINGZ` / `tingz` 都能匹配。

### `LOCK_HELPER_PATH` 环境变量

`copy-run-lock10.cmd` 在 start 之前 set 这个变量，子进程（lock10/60 主进程及其看门狗子进程）自动继承。`lock_action.h` 优先按这个路径找 lock-helper.exe，找不到再退回同目录查找，最后退回系统锁屏 API。如果手工双击 `C:\tmp\lock10.exe`（不经 plana），环境块里没这个变量，锁屏会退回系统 API——屏幕照样锁，但 `lock-helper-plana.log` 不会留 startup 行。

### 任务管理器「进程」页结束任务

会把主进程 + 看门狗一起带走，看门狗内部的 `LockWorkStation` 没机会运行。这条路径完全靠**服务**兜底——所以服务必须 RUNNING；服务停了，这一路径就废了。

---

## 在新机器上重编（可选）

如果改了 `src/` 里的源码或者要换架构，使用 MinGW (msys2)：

```cmd
where g++.exe
cd /d C:\chia\v2\src
powershell -NoProfile -ExecutionPolicy Bypass -File build-lock-tools.ps1
```

会在 `src/` 当前目录下产出 `source10.exe`、`source60.exe`、`lock-helper.exe`、`LockScreenMonitorService.exe`。然后**先停服务再覆盖外面那一份**：

```cmd
sc stop LockCountdownMonitor
copy /Y src\*.exe ..
sc start LockCountdownMonitor
```

`build-lock-tools.ps1` 默认找 `C:\msys64\mingw64\bin\g++.exe`，找不到就退回 `g++.exe`（依赖 PATH）。

---

## 卸载

```cmd
cd /d C:\chia\v2
uninstall-monitor-service.cmd
schtasks /Delete /TN "\plana" /F
del /Q C:\tmp\lock10.exe C:\tmp\lock60.exe
```

之后整个 `C:\chia\v2\` 目录可以直接删除。
