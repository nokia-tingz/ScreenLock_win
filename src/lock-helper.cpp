// 由 LockScreenMonitorService 在交互用户会话中启动，也可由用户手动运行。
//
// 行为规范：
//   - 普通用户（未提升令牌）：直接锁屏，不做计划任务相关任何操作。
//   - 管理员（已提升令牌）：先用 schtasks 探测 \plana 是否存在；不存在则同步
//     调用同目录的 create-plana-task.ps1（直接子进程，不再走 UAC），脚本成功
//     后轮询确认任务可见再锁屏。
//
// 设计说明：
//   服务以 SYSTEM 拉起本程序时，使用 WTSQueryUserToken 拿到的是用户的受限
//   令牌（UAC 拆分），因此 IsCurrentProcessElevated 通常为 FALSE。此时按规范
//   只做锁屏；plana 计划任务需要用户**显式以管理员身份**运行一次本程序或直接
//   运行 create-plana-task.ps1 来建立。后续任意身份的锁屏均无需再创建。
//
// 测试参数：--test-no-lock（仅测试流程，不执行 LockWorkStation）。
// 诊断日志：与 exe 同目录的 lock-helper-plana.log（写入失败则退回 %TEMP%）。
#include <windows.h>
#include <cwchar>

#pragma comment(lib, "user32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "kernel32.lib")

// schtasks 显示的任务库根路径前缀 + 任务名。
#define TASK_PLANA_PATH L"\\plana"

static BOOL IsCurrentProcessElevated(void)
{
    HANDLE hToken = NULL;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &hToken))
        return FALSE;

    TOKEN_ELEVATION elev = {};
    DWORD cb = 0;
    BOOL ok = GetTokenInformation(hToken, TokenElevation, &elev, sizeof(elev), &cb);
    CloseHandle(hToken);
    if (!ok)
        return FALSE;
    return elev.TokenIsElevated != FALSE;
}

static BOOL GetSelfDirectory(wchar_t* dir, size_t cch)
{
    if (!GetModuleFileNameW(NULL, dir, (DWORD)cch))
        return FALSE;
    wchar_t* slash = wcsrchr(dir, L'\\');
    if (!slash)
        return FALSE;
    slash[1] = L'\0';
    return TRUE;
}

static BOOL ResolveDiagLogPath(wchar_t* path, size_t cch)
{
    if (GetSelfDirectory(path, cch))
    {
        if (wcscat_s(path, cch, L"lock-helper-plana.log") == 0)
            return TRUE;
    }
    wchar_t temp[MAX_PATH];
    if (GetTempPathW(MAX_PATH, temp) == 0)
        return FALSE;
    return swprintf(path, cch, L"%lslock-helper-plana.log", temp) > 0;
}

static void AppendPlanaDiagLog(const wchar_t* message)
{
    wchar_t path[MAX_PATH];
    if (!ResolveDiagLogPath(path, MAX_PATH))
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
    wchar_t line[768];
    int n = swprintf(line, 768, L"[%04u-%02u-%02u %02u:%02u:%02u] %ls\r\n",
            st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, message);
    if (n > 0)
    {
        DWORD written = 0;
        WriteFile(h, line, (DWORD)(n * sizeof(wchar_t)), &written, NULL);
    }
    CloseHandle(h);
}

static DWORD RunProcessHidden(wchar_t* mutableCmdLine, DWORD waitMs)
{
    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi = {};
    if (!CreateProcessW(NULL, mutableCmdLine, NULL, NULL, FALSE,
            CREATE_NO_WINDOW, NULL, NULL, &si, &pi))
        return (DWORD)-1;

    WaitForSingleObject(pi.hProcess, waitMs);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return code;
}

static void LockOrSkipForTest(BOOL skipLock)
{
    if (skipLock)
    {
        AppendPlanaDiagLog(L"test mode: --test-no-lock set, skip LockWorkStation.");
        return;
    }
    LockWorkStation();
}

// 直接调用 schtasks /Query 探测任务，比 PowerShell 启动快得多；
// 退出码 0 表示任务存在，1 通常表示未找到。
static BOOL ScheduledTaskPlanaExists(void)
{
    wchar_t cmd[256];
    if (swprintf(cmd, 256,
            L"cmd.exe /c schtasks /Query /TN \"%ls\" 1>nul 2>nul",
            TASK_PLANA_PATH) < 0)
        return FALSE;

    DWORD ex = RunProcessHidden(cmd, 15000);
    wchar_t buf[160];
    if (swprintf(buf, 160, L"ScheduledTaskPlanaExists: schtasks /Query exit=%lu (0=found).", ex) > 0)
        AppendPlanaDiagLog(buf);
    return ex == 0;
}

static DWORD RunCreatePlanaScript(const wchar_t* scriptPath, DWORD waitMs)
{
    wchar_t cmdline[1536];
    if (swprintf(cmdline, 1536,
            L"powershell.exe -NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden -File \"%ls\"",
            scriptPath) < 0)
        return (DWORD)-1;
    return RunProcessHidden(cmdline, waitMs);
}

// 脚本成功后再确认任务可见，并额外等待，尽量避免锁屏过快导致竞态。
static void WaitForPlanaSettledAfterScriptOk(void)
{
    const DWORD pollMs = 500;
    const int maxPolls = 60; // up to ~30s

    for (int i = 0; i < maxPolls; ++i)
    {
        if (ScheduledTaskPlanaExists())
        {
            AppendPlanaDiagLog(L"WaitForPlanaSettled: task visible; sleeping 3s before lock.");
            Sleep(3000);
            return;
        }
        Sleep(pollMs);
    }

    AppendPlanaDiagLog(L"WaitForPlanaSettled: poll timeout; sleeping 3s then lock anyway.");
    Sleep(3000);
}

int WINAPI wWinMain(HINSTANCE, HINSTANCE, LPWSTR lpCmdLine, int)
{
    const BOOL skipLockForTest = (lpCmdLine && wcsstr(lpCmdLine, L"--test-no-lock") != NULL);

    wchar_t selfPath[MAX_PATH] = {};
    if (GetModuleFileNameW(NULL, selfPath, MAX_PATH))
    {
        wchar_t msg[MAX_PATH + 64];
        if (swprintf(msg, MAX_PATH + 64, L"startup: exe=%ls", selfPath) > 0)
            AppendPlanaDiagLog(msg);
    }

    const BOOL elevated = IsCurrentProcessElevated();

    // 规范：普通用户（未提升）直接锁屏，不探测、不创建。
    if (!elevated)
    {
        AppendPlanaDiagLog(L"not elevated: per spec, lock directly without probing plana.");
        LockOrSkipForTest(skipLockForTest);
        return 0;
    }

    AppendPlanaDiagLog(L"elevated: probe plana -> create if missing -> lock.");

    if (ScheduledTaskPlanaExists())
    {
        AppendPlanaDiagLog(L"elevated: plana already exists; lock directly.");
        LockOrSkipForTest(skipLockForTest);
        return 0;
    }

    wchar_t dir[MAX_PATH];
    if (!GetSelfDirectory(dir, MAX_PATH))
    {
        AppendPlanaDiagLog(L"elevated: GetSelfDirectory failed; lock without create.");
        LockOrSkipForTest(skipLockForTest);
        return 0;
    }

    wchar_t script[MAX_PATH];
    if (swprintf(script, MAX_PATH, L"%lscreate-plana-task.ps1", dir) < 0)
    {
        AppendPlanaDiagLog(L"elevated: build script path failed; lock without create.");
        LockOrSkipForTest(skipLockForTest);
        return 0;
    }
    if (GetFileAttributesW(script) == INVALID_FILE_ATTRIBUTES)
    {
        wchar_t buf[MAX_PATH + 64];
        if (swprintf(buf, MAX_PATH + 64,
                L"elevated: create-plana-task.ps1 missing: %ls", script) > 0)
            AppendPlanaDiagLog(buf);
        LockOrSkipForTest(skipLockForTest);
        return 0;
    }

    AppendPlanaDiagLog(L"elevated: launching create-plana-task.ps1 ...");
    DWORD code = RunCreatePlanaScript(script, 180000);

    wchar_t buf[160];
    if (swprintf(buf, 160, L"elevated: create-plana-task.ps1 exit=%lu (0=ok).", code) > 0)
        AppendPlanaDiagLog(buf);

    if (code == 0)
        WaitForPlanaSettledAfterScriptOk();
    else
        AppendPlanaDiagLog(L"elevated: script failed; see create-plana-task.log for details.");

    LockOrSkipForTest(skipLockForTest);
    return 0;
}
