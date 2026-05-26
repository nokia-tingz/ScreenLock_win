// Windows 服务：命名管道接收主程序注册，监视进程句柄，退出后在用户会话拉起 lock-helper.exe 锁屏。
//
// 本版本相对早期实现的关键加固（修复偶发的「Task Manager 杀进程不锁屏」）：
//   1) 重叠监听：每次接受到客户端连接后，把读包/起 watch 线程的工作派到工作线程，
//      主循环立刻 CreateNamedPipeW 下一个 listener，保证任何时刻都有空闲 listener。
//   2) PID 去重：维护一份正在 watch 的 PID 集合（带 CRITICAL_SECTION），心跳重发的
//      重复注册不再重复起 watch 线程；线程退出时把 PID 移除。
//   3) 文件日志：写到 exe 同目录的 LockCountdownMonitor.log（UTF-16 BOM），关键事件
//      与失败时的 GetLastError 全打，便于排查再发问题。
//   4) LockInteractiveSession 兜底：WTSGetActiveConsoleSessionId 拿不到时短暂重试，
//      仍失败则用 WTSEnumerateSessionsW 枚举找到第一个 WTSActive 会话。
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#include <windows.h>
#include <wtsapi32.h>
#include <userenv.h>
#include <cwchar>
#include "countdown_ipc.h"

#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "kernel32.lib")
#pragma comment(lib, "wtsapi32.lib")
#pragma comment(lib, "userenv.lib")

#define SERVICE_NAME L"LockCountdownMonitor"

static SERVICE_STATUS g_ss = {};
static SERVICE_STATUS_HANDLE g_ssh = NULL;
static HANDLE g_stopEvent = NULL;
static HANDLE g_pipeThread = NULL;

// 已 watch 的 PID 集合（小数组够用，并发 lock10/lock60 数量极小）。
#define MAX_WATCHED_PIDS 64
static CRITICAL_SECTION g_csWatched;
static DWORD g_watchedPids[MAX_WATCHED_PIDS] = {};
static int g_watchedCount = 0;
static BOOL g_watchedInit = FALSE;

/* ---------- 文件日志 ---------- */

static BOOL ResolveServiceLogPath(wchar_t* path, size_t cch)
{
    wchar_t svc[MAX_PATH];
    if (GetModuleFileNameW(NULL, svc, MAX_PATH))
    {
        wchar_t* slash = wcsrchr(svc, L'\\');
        if (slash)
        {
            slash[1] = L'\0';
            if (swprintf(path, cch, L"%lsLockCountdownMonitor.log", svc) > 0)
                return TRUE;
        }
    }
    wchar_t tmp[MAX_PATH];
    if (GetTempPathW(MAX_PATH, tmp) == 0)
        return FALSE;
    return swprintf(path, cch, L"%lsLockCountdownMonitor.log", tmp) > 0;
}

static void AppendServiceLog(const wchar_t* message)
{
    wchar_t path[MAX_PATH];
    if (!ResolveServiceLogPath(path, MAX_PATH))
        return;

    HANDLE h = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
            NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return;

    LARGE_INTEGER sz = {};
    if (GetFileSizeEx(h, &sz) && sz.QuadPart == 0)
    {
        static const unsigned char bom[] = { 0xFF, 0xFE };
        DWORD w = 0;
        WriteFile(h, bom, sizeof(bom), &w, NULL);
    }

    SYSTEMTIME st = {};
    GetLocalTime(&st);
    wchar_t line[1024];
    int n = swprintf(line, 1024, L"[%04u-%02u-%02u %02u:%02u:%02u] %ls\r\n",
            st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, message);
    if (n > 0)
    {
        DWORD written = 0;
        WriteFile(h, line, (DWORD)(n * sizeof(wchar_t)), &written, NULL);
    }
    CloseHandle(h);
}

static void LogFmt(const wchar_t* fmt, ...)
{
    wchar_t buf[896];
    va_list ap;
    va_start(ap, fmt);
    int n = _vsnwprintf_s(buf, _countof(buf), _TRUNCATE, fmt, ap);
    va_end(ap);
    if (n > 0)
        AppendServiceLog(buf);
}

/* ---------- watched PID 集合 ---------- */

static void EnsureWatchedInit(void)
{
    if (!g_watchedInit)
    {
        InitializeCriticalSection(&g_csWatched);
        g_watchedInit = TRUE;
    }
}

// 返回 TRUE 表示成功添加（之前未在集合中），FALSE 表示 PID 已在集合或集合已满。
static BOOL AddWatchedPid(DWORD pid, BOOL* outAlreadyTracked)
{
    *outAlreadyTracked = FALSE;
    EnterCriticalSection(&g_csWatched);
    for (int i = 0; i < g_watchedCount; ++i)
    {
        if (g_watchedPids[i] == pid)
        {
            *outAlreadyTracked = TRUE;
            LeaveCriticalSection(&g_csWatched);
            return FALSE;
        }
    }
    if (g_watchedCount >= MAX_WATCHED_PIDS)
    {
        LeaveCriticalSection(&g_csWatched);
        return FALSE;
    }
    g_watchedPids[g_watchedCount++] = pid;
    LeaveCriticalSection(&g_csWatched);
    return TRUE;
}

static void RemoveWatchedPid(DWORD pid)
{
    EnterCriticalSection(&g_csWatched);
    for (int i = 0; i < g_watchedCount; ++i)
    {
        if (g_watchedPids[i] == pid)
        {
            g_watchedPids[i] = g_watchedPids[g_watchedCount - 1];
            g_watchedCount--;
            break;
        }
    }
    LeaveCriticalSection(&g_csWatched);
}

/* ---------- 服务样板 ---------- */

static void ReportState(DWORD state, DWORD exitCode, DWORD hint, DWORD controls)
{
    g_ss.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    g_ss.dwCurrentState = state;
    g_ss.dwWin32ExitCode = exitCode;
    g_ss.dwWaitHint = hint;
    g_ss.dwControlsAccepted = controls;
    SetServiceStatus(g_ssh, &g_ss);
}

// 把 leaf 拼到服务 exe 所在目录后面，写入 out。失败返回 FALSE。
static BOOL BuildSiblingPath(const wchar_t* leaf, wchar_t* out, size_t cch)
{
    wchar_t svc[MAX_PATH];
    if (!GetModuleFileNameW(NULL, svc, MAX_PATH))
        return FALSE;
    wchar_t* slash = wcsrchr(svc, L'\\');
    if (!slash)
        return FALSE;
    size_t dirLen = (size_t)(slash - svc + 1);
    if (dirLen >= cch)
        return FALSE;
    for (size_t i = 0; i < dirLen; ++i)
        out[i] = svc[i];
    out[dirLen] = L'\0';
    if (wcscat_s(out, cch, leaf) != 0)
        return FALSE;
    return TRUE;
}

static BOOL GetHelperPath(wchar_t* out, size_t cch)
{
    return BuildSiblingPath(L"lock-helper.exe", out, cch);
}

/* ---------- 在 SYSTEM 上下文同步跑 create-plana-task.ps1 ---------- */

// 服务以 LocalSystem 运行，SYSTEM 令牌带 BUILTIN\Administrators 组（默认 enabled），
// 因此 create-plana-task.ps1 里的 Test-IsAdmin 会通过，可以直接 Register-ScheduledTask
// （新版任务 Principal 是 GroupId=S-1-5-32-545，全局对 Users 组生效，谁注册都行）。
// 阻塞最多 ~30 秒；超时不视为致命，继续走锁屏流程。
static void EnsurePlanaTaskNow(void)
{
    wchar_t script[MAX_PATH];
    if (!BuildSiblingPath(L"create-plana-task.ps1", script, MAX_PATH))
    {
        AppendServiceLog(L"EnsurePlanaTaskNow: BuildSiblingPath failed; skip.");
        return;
    }
    if (GetFileAttributesW(script) == INVALID_FILE_ATTRIBUTES)
    {
        LogFmt(L"EnsurePlanaTaskNow: create-plana-task.ps1 missing at %ls", script);
        return;
    }

    wchar_t cmdline[1536];
    if (swprintf(cmdline, 1536,
            L"powershell.exe -NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden -File \"%ls\"",
            script) < 0)
    {
        AppendServiceLog(L"EnsurePlanaTaskNow: swprintf failed; skip.");
        return;
    }

    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi = {};
    if (!CreateProcessW(NULL, cmdline, NULL, NULL, FALSE,
            CREATE_NO_WINDOW, NULL, NULL, &si, &pi))
    {
        LogFmt(L"EnsurePlanaTaskNow: CreateProcessW failed: GLE=%lu", GetLastError());
        return;
    }

    AppendServiceLog(L"EnsurePlanaTaskNow: create-plana-task.ps1 launched (SYSTEM).");
    DWORD waitResult = WaitForSingleObject(pi.hProcess, 30000);
    DWORD exitCode = (DWORD)-1;
    if (waitResult == WAIT_OBJECT_0)
    {
        GetExitCodeProcess(pi.hProcess, &exitCode);
        LogFmt(L"EnsurePlanaTaskNow: script exited code=%lu (0=ok, 2=not-admin).", exitCode);
    }
    else
    {
        LogFmt(L"EnsurePlanaTaskNow: WaitForSingleObject result=%lu; continuing.", waitResult);
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
}

/* ---------- 在活动用户会话起 lock-helper ---------- */

// 先尝试 console session；再用 WTSEnumerateSessionsW 枚举找一个能 query 到 token 的
// WTSActive 会话。重试最多 N 次以覆盖锁屏切换 / FUS 的瞬时窗口。
static HANDLE ResolveInteractiveUserToken(DWORD* outSid)
{
    *outSid = 0xFFFFFFFF;

    for (int attempt = 0; attempt < 5; ++attempt)
    {
        DWORD sid = WTSGetActiveConsoleSessionId();
        if (sid != 0xFFFFFFFF)
        {
            HANDLE hUser = NULL;
            if (WTSQueryUserToken(sid, &hUser))
            {
                *outSid = sid;
                return hUser;
            }
            LogFmt(L"WTSQueryUserToken(console sid=%lu) failed: GLE=%lu",
                    sid, GetLastError());
        }
        else
        {
            LogFmt(L"WTSGetActiveConsoleSessionId returned 0xFFFFFFFF (attempt %d).",
                    attempt + 1);
        }

        WTS_SESSION_INFOW* sessions = NULL;
        DWORD count = 0;
        if (WTSEnumerateSessionsW(WTS_CURRENT_SERVER_HANDLE, 0, 1, &sessions, &count))
        {
            for (DWORD i = 0; i < count; ++i)
            {
                if (sessions[i].State == WTSActive)
                {
                    HANDLE hUser = NULL;
                    if (WTSQueryUserToken(sessions[i].SessionId, &hUser))
                    {
                        LogFmt(L"Recovered via WTSEnumerateSessions: sid=%lu",
                                sessions[i].SessionId);
                        *outSid = sessions[i].SessionId;
                        WTSFreeMemory(sessions);
                        return hUser;
                    }
                }
            }
            WTSFreeMemory(sessions);
        }
        else
        {
            LogFmt(L"WTSEnumerateSessionsW failed: GLE=%lu", GetLastError());
        }

        Sleep(500);
    }
    return NULL;
}

static void LockInteractiveSession(void)
{
    DWORD sid = 0xFFFFFFFF;
    HANDLE hUser = ResolveInteractiveUserToken(&sid);
    if (!hUser)
    {
        AppendServiceLog(L"LockInteractiveSession: no interactive user token; skip.");
        return;
    }

    HANDLE hPrimary = NULL;
    if (!DuplicateTokenEx(hUser, MAXIMUM_ALLOWED, NULL, SecurityImpersonation, TokenPrimary, &hPrimary))
    {
        LogFmt(L"DuplicateTokenEx failed: GLE=%lu (sid=%lu)", GetLastError(), sid);
        CloseHandle(hUser);
        return;
    }
    CloseHandle(hUser);

    wchar_t helper[MAX_PATH];
    if (!GetHelperPath(helper, MAX_PATH))
    {
        AppendServiceLog(L"GetHelperPath failed; abort lock-helper spawn.");
        CloseHandle(hPrimary);
        return;
    }
    if (GetFileAttributesW(helper) == INVALID_FILE_ATTRIBUTES)
    {
        LogFmt(L"lock-helper.exe missing at %ls", helper);
        CloseHandle(hPrimary);
        return;
    }

    void* env = NULL;
    CreateEnvironmentBlock(&env, hPrimary, FALSE);

    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    static wchar_t s_desktop[] = L"winsta0\\default";
    si.lpDesktop = s_desktop;
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;

    PROCESS_INFORMATION pi = {};
    wchar_t cmdline[MAX_PATH + 4];
    if (swprintf(cmdline, MAX_PATH + 4, L"\"%s\"", helper) < 0)
        cmdline[0] = L'\0';

    BOOL ok = CreateProcessAsUserW(
        hPrimary,
        helper,
        cmdline,
        NULL,
        NULL,
        FALSE,
        CREATE_UNICODE_ENVIRONMENT | CREATE_NO_WINDOW,
        env,
        NULL,
        &si,
        &pi);
    if (!ok)
    {
        LogFmt(L"CreateProcessAsUserW failed: GLE=%lu (sid=%lu, helper=%ls)",
                GetLastError(), sid, helper);
    }
    else
    {
        LogFmt(L"lock-helper spawned: sid=%lu, pid=%lu", sid, pi.dwProcessId);
    }

    if (env)
        DestroyEnvironmentBlock(env);
    if (pi.hThread)
        CloseHandle(pi.hThread);
    if (pi.hProcess)
        CloseHandle(pi.hProcess);
    CloseHandle(hPrimary);
}

/* ---------- watch 已注册主进程 ---------- */

struct WatchCtx
{
    HANDLE hProc;
    DWORD pid;
};

static DWORD WINAPI WatchMainProcess(LPVOID param)
{
    WatchCtx* ctx = (WatchCtx*)param;
    HANDLE hProc = ctx->hProc;
    DWORD pid = ctx->pid;
    delete ctx;

    LogFmt(L"WatchMainProcess: waiting on pid=%lu", pid);
    WaitForSingleObject(hProc, INFINITE);
    CloseHandle(hProc);

    LogFmt(L"WatchMainProcess: pid=%lu exited; ensure plana, then invoke lock-helper.", pid);
    RemoveWatchedPid(pid);
    EnsurePlanaTaskNow();
    LockInteractiveSession();
    return 0;
}

/* ---------- pipe server ---------- */

struct RegPacket
{
    DWORD magic;
    DWORD pid;
};

struct ClientCtx
{
    HANDLE hPipe;
};

static DWORD WINAPI HandleClient(LPVOID param)
{
    ClientCtx* cx = (ClientCtx*)param;
    HANDLE hPipe = cx->hPipe;
    delete cx;

    RegPacket pkt = {};
    DWORD rd = 0;
    if (!ReadFile(hPipe, &pkt, sizeof(pkt), &rd, NULL) || rd != sizeof(pkt))
    {
        LogFmt(L"HandleClient: ReadFile invalid (rd=%lu, GLE=%lu)", rd, GetLastError());
        DisconnectNamedPipe(hPipe);
        CloseHandle(hPipe);
        return 0;
    }

    ULONG clientPid = 0;
    if (!GetNamedPipeClientProcessId(hPipe, &clientPid))
    {
        LogFmt(L"GetNamedPipeClientProcessId failed: GLE=%lu", GetLastError());
        DisconnectNamedPipe(hPipe);
        CloseHandle(hPipe);
        return 0;
    }

    if (pkt.magic != COUNTDOWN_REG_MAGIC || (DWORD)clientPid != pkt.pid)
    {
        LogFmt(L"HandleClient: invalid packet (magic=0x%08lX, clientPid=%lu, pkt.pid=%lu)",
                pkt.magic, (DWORD)clientPid, pkt.pid);
        DisconnectNamedPipe(hPipe);
        CloseHandle(hPipe);
        return 0;
    }

    // 重复注册（心跳）只在首次起 watch 线程；这里也要先把 ack 在管道里完成才能断开。
    DisconnectNamedPipe(hPipe);
    CloseHandle(hPipe);

    BOOL already = FALSE;
    BOOL added = AddWatchedPid(pkt.pid, &already);
    if (already)
    {
        LogFmt(L"pipe accepted pid=%lu (already watched; heartbeat).", pkt.pid);
        return 0;
    }
    if (!added)
    {
        LogFmt(L"pipe accepted pid=%lu but watched table full; ignoring.", pkt.pid);
        return 0;
    }

    HANDLE hMain = OpenProcess(SYNCHRONIZE, FALSE, pkt.pid);
    if (!hMain)
    {
        LogFmt(L"OpenProcess(pid=%lu) failed: GLE=%lu", pkt.pid, GetLastError());
        RemoveWatchedPid(pkt.pid);
        return 0;
    }

    WatchCtx* wctx = new WatchCtx{ hMain, pkt.pid };
    HANDLE th = CreateThread(NULL, 0, WatchMainProcess, wctx, 0, NULL);
    if (!th)
    {
        LogFmt(L"CreateThread(WatchMainProcess) failed: GLE=%lu", GetLastError());
        CloseHandle(hMain);
        delete wctx;
        RemoveWatchedPid(pkt.pid);
        return 0;
    }
    CloseHandle(th);
    LogFmt(L"pipe accepted pid=%lu; watch started.", pkt.pid);
    return 0;
}

static BOOL WaitPipeClientConnect(HANDLE hPipe, OVERLAPPED* ov)
{
    ResetEvent(ov->hEvent);
    BOOL ok = ConnectNamedPipe(hPipe, ov);
    if (ok)
        return TRUE;
    DWORD err = GetLastError();
    if (err == ERROR_PIPE_CONNECTED)
        return TRUE;
    if (err != ERROR_IO_PENDING)
    {
        LogFmt(L"ConnectNamedPipe failed: GLE=%lu", err);
        return FALSE;
    }

    HANDLE hs[2] = { ov->hEvent, g_stopEvent };
    DWORD w = WaitForMultipleObjects(2, hs, FALSE, INFINITE);
    if (w == WAIT_OBJECT_0 + 1)
    {
        CancelIoEx(hPipe, ov);
        return FALSE;
    }
    DWORD br = 0;
    if (!GetOverlappedResult(hPipe, ov, &br, FALSE))
    {
        LogFmt(L"GetOverlappedResult(ConnectNamedPipe) failed: GLE=%lu", GetLastError());
        return FALSE;
    }
    return TRUE;
}

static DWORD WINAPI PipeServerThread(LPVOID)
{
    SECURITY_DESCRIPTOR sd;
    InitializeSecurityDescriptor(&sd, SECURITY_DESCRIPTOR_REVISION);
    SetSecurityDescriptorDacl(&sd, TRUE, NULL, FALSE);
    SECURITY_ATTRIBUTES sa = { sizeof(sa), &sd, FALSE };

    OVERLAPPED ov = {};
    ov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!ov.hEvent)
    {
        AppendServiceLog(L"PipeServerThread: CreateEvent failed; aborting.");
        return 1;
    }

    AppendServiceLog(L"PipeServerThread: started.");

    for (;;)
    {
        if (WaitForSingleObject(g_stopEvent, 0) == WAIT_OBJECT_0)
            break;

        HANDLE hPipe = CreateNamedPipeW(
            COUNTDOWN_PIPE_NAME,
            PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
            PIPE_UNLIMITED_INSTANCES,
            256,
            256,
            0,
            &sa);

        if (hPipe == INVALID_HANDLE_VALUE)
        {
            LogFmt(L"CreateNamedPipeW failed: GLE=%lu; backing off 1s.", GetLastError());
            if (WaitForSingleObject(g_stopEvent, 1000) == WAIT_OBJECT_0)
                break;
            continue;
        }

        if (!WaitPipeClientConnect(hPipe, &ov))
        {
            CloseHandle(hPipe);
            continue;
        }

        // 重叠监听：把客户端处理派给工作线程，立刻回到循环顶部创建下一个 listener。
        ClientCtx* cx = new ClientCtx{ hPipe };
        HANDLE th = CreateThread(NULL, 0, HandleClient, cx, 0, NULL);
        if (!th)
        {
            LogFmt(L"CreateThread(HandleClient) failed: GLE=%lu", GetLastError());
            DisconnectNamedPipe(hPipe);
            CloseHandle(hPipe);
            delete cx;
            continue;
        }
        CloseHandle(th);
        // 主循环立刻继续 -> CreateNamedPipeW 下一个 listener。
    }

    CloseHandle(ov.hEvent);
    AppendServiceLog(L"PipeServerThread: exited.");
    return 0;
}

/* ---------- 服务入口 ---------- */

static VOID WINAPI ServiceCtrlHandler(DWORD ctrl)
{
    if (ctrl == SERVICE_CONTROL_STOP || ctrl == SERVICE_CONTROL_SHUTDOWN)
    {
        AppendServiceLog(L"ServiceCtrlHandler: stop/shutdown requested.");
        ReportState(SERVICE_STOP_PENDING, NO_ERROR, 3000, 0);
        if (g_stopEvent)
            SetEvent(g_stopEvent);
    }
}

static VOID WINAPI ServiceMainImpl(DWORD, LPWSTR*)
{
    g_ssh = RegisterServiceCtrlHandlerW(SERVICE_NAME, ServiceCtrlHandler);
    if (!g_ssh)
        return;

    EnsureWatchedInit();
    AppendServiceLog(L"ServiceMain: starting.");

    g_stopEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!g_stopEvent)
    {
        DWORD gle = GetLastError();
        LogFmt(L"CreateEvent(stop) failed: GLE=%lu", gle);
        ReportState(SERVICE_STOPPED, gle, 0, 0);
        return;
    }

    ReportState(SERVICE_START_PENDING, NO_ERROR, 5000, 0);

    g_pipeThread = CreateThread(NULL, 0, PipeServerThread, NULL, 0, NULL);
    if (!g_pipeThread)
    {
        DWORD gle = GetLastError();
        LogFmt(L"CreateThread(PipeServerThread) failed: GLE=%lu", gle);
        CloseHandle(g_stopEvent);
        g_stopEvent = NULL;
        ReportState(SERVICE_STOPPED, gle, 0, 0);
        return;
    }

    ReportState(SERVICE_RUNNING, NO_ERROR, 0, SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN);
    AppendServiceLog(L"ServiceMain: running.");

    WaitForSingleObject(g_stopEvent, INFINITE);

    ReportState(SERVICE_STOP_PENDING, NO_ERROR, 5000, 0);
    WaitForSingleObject(g_pipeThread, 8000);
    CloseHandle(g_pipeThread);
    g_pipeThread = NULL;
    CloseHandle(g_stopEvent);
    g_stopEvent = NULL;

    AppendServiceLog(L"ServiceMain: stopped.");
    ReportState(SERVICE_STOPPED, NO_ERROR, 0, 0);
}

int WINAPI wWinMain(HINSTANCE, HINSTANCE, LPWSTR, int)
{
    SERVICE_TABLE_ENTRYW table[] = {
        { (LPWSTR)SERVICE_NAME, (LPSERVICE_MAIN_FUNCTIONW)ServiceMainImpl },
        { NULL, NULL }
    };
    if (!StartServiceCtrlDispatcherW(table))
        return 1;
    return 0;
}
