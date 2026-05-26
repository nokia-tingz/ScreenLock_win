#pragma once
#include <windows.h>

/** 与 LockScreenMonitorService 共用的管道名与魔数 */
#define COUNTDOWN_PIPE_NAME L"\\\\.\\pipe\\LockCountdownMonitor"
#define COUNTDOWN_REG_MAGIC 0x4B434D4Eu

typedef struct
{
    DWORD magic;
    DWORD pid;
} CountdownRegPacket;

/**
 * 单次注册尝试：返回 TRUE 表示完整地把 8 字节注册包写给了服务端。
 * 内部做了以下健壮化（修复偶发的「服务没收到注册 -> Task Manager 杀进程不锁屏」）：
 *   1) 当前没有可用 listener 时，CreateFileW 会拿到 ERROR_PIPE_BUSY 或
 *      ERROR_FILE_NOT_FOUND；这里用 WaitNamedPipeW + 短重试覆盖这两种情况。
 *   2) 校验 WriteFile 返回字节数与 FlushFileBuffers 是否成功。
 * 总耗时上限约 3.5 s（5 次 * 700 ms），不阻塞太久；适合启动时同步调用。
 */
static inline BOOL TryRegisterWithMonitorServiceOnce(void)
{
    const int kMaxAttempts = 5;
    const DWORD kPerAttemptWaitMs = 700;

    for (int attempt = 0; attempt < kMaxAttempts; ++attempt)
    {
        // 等空闲 listener；该调用本身会处理 ERROR_PIPE_BUSY 语义。
        // 服务没起来时返回 FALSE / LastError=ERROR_FILE_NOT_FOUND，按短重试继续。
        WaitNamedPipeW(COUNTDOWN_PIPE_NAME, kPerAttemptWaitMs);

        HANDLE h = CreateFileW(COUNTDOWN_PIPE_NAME,
                GENERIC_READ | GENERIC_WRITE,
                0, NULL, OPEN_EXISTING, 0, NULL);
        if (h == INVALID_HANDLE_VALUE)
        {
            DWORD gle = GetLastError();
            if (gle == ERROR_PIPE_BUSY || gle == ERROR_FILE_NOT_FOUND ||
                gle == ERROR_SEM_TIMEOUT || gle == ERROR_ACCESS_DENIED)
            {
                Sleep(150);
                continue;
            }
            return FALSE;
        }

        CountdownRegPacket pkt;
        pkt.magic = COUNTDOWN_REG_MAGIC;
        pkt.pid = GetCurrentProcessId();

        DWORD wr = 0;
        BOOL ok = WriteFile(h, &pkt, sizeof(pkt), &wr, NULL);
        if (ok && wr == sizeof(pkt))
        {
            FlushFileBuffers(h);
            CloseHandle(h);
            return TRUE;
        }

        CloseHandle(h);
        Sleep(150);
    }

    return FALSE;
}

/**
 * 兼容旧调用名。
 */
static inline void TryRegisterWithMonitorService(void)
{
    (void)TryRegisterWithMonitorServiceOnce();
}

/* ---------- 心跳重注册（防止服务重装 / 启动时序错过 PID 的场景） ---------- */

typedef struct
{
    DWORD intervalMs;
    volatile LONG stop;
    HANDLE hStopEvent;
    HANDLE hThread;
} CountdownHeartbeatCtx;

static CountdownHeartbeatCtx g_countdownHeartbeat = { 0, 0, NULL, NULL };
static volatile LONG g_countdownHeartbeatStarted = 0;

static DWORD WINAPI CountdownHeartbeatThreadProc(LPVOID)
{
    // 启动时刻先尝试一次（即便 wWinMain 里已经调过，幂等无害——服务端会按 PID 去重）。
    TryRegisterWithMonitorServiceOnce();

    for (;;)
    {
        DWORD interval = g_countdownHeartbeat.intervalMs;
        if (interval == 0)
            interval = 60000;

        DWORD w = WaitForSingleObject(g_countdownHeartbeat.hStopEvent, interval);
        if (w == WAIT_OBJECT_0)
            break;
        if (InterlockedCompareExchange(&g_countdownHeartbeat.stop, 0, 0) != 0)
            break;

        TryRegisterWithMonitorServiceOnce();
    }
    return 0;
}

/**
 * 启动后台心跳线程：每 intervalMs 重发一次注册包。
 *   - 同一进程内只允许启动一次（重复调用安全无副作用）。
 *   - 在 StopMonitorServiceHeartbeat 被调用时优雅退出。
 *   - 服务端会按 PID 去重，不会重复 spawn watch 线程。
 *
 * 强烈建议 intervalMs >= 30000，避免没必要的频繁连接。
 */
static inline void StartMonitorServiceHeartbeat(DWORD intervalMs)
{
    if (InterlockedCompareExchange(&g_countdownHeartbeatStarted, 1, 0) != 0)
        return;

    g_countdownHeartbeat.intervalMs = intervalMs ? intervalMs : 60000;
    g_countdownHeartbeat.stop = 0;
    g_countdownHeartbeat.hStopEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!g_countdownHeartbeat.hStopEvent)
    {
        InterlockedExchange(&g_countdownHeartbeatStarted, 0);
        return;
    }
    g_countdownHeartbeat.hThread = CreateThread(NULL, 0,
            CountdownHeartbeatThreadProc, NULL, 0, NULL);
    if (!g_countdownHeartbeat.hThread)
    {
        CloseHandle(g_countdownHeartbeat.hStopEvent);
        g_countdownHeartbeat.hStopEvent = NULL;
        InterlockedExchange(&g_countdownHeartbeatStarted, 0);
    }
}

/**
 * 主进程退出前调用，确保心跳线程及时释放。
 * 调用方在退出流程里 best-effort 调一次即可；不调也不会泄漏（进程退出会回收）。
 */
static inline void StopMonitorServiceHeartbeat(void)
{
    if (InterlockedCompareExchange(&g_countdownHeartbeatStarted, 0, 1) != 1)
        return;
    InterlockedExchange(&g_countdownHeartbeat.stop, 1);
    if (g_countdownHeartbeat.hStopEvent)
        SetEvent(g_countdownHeartbeat.hStopEvent);
    if (g_countdownHeartbeat.hThread)
    {
        WaitForSingleObject(g_countdownHeartbeat.hThread, 3000);
        CloseHandle(g_countdownHeartbeat.hThread);
        g_countdownHeartbeat.hThread = NULL;
    }
    if (g_countdownHeartbeat.hStopEvent)
    {
        CloseHandle(g_countdownHeartbeat.hStopEvent);
        g_countdownHeartbeat.hStopEvent = NULL;
    }
}
