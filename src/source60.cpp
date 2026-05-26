// 与 lock10.cpp 行为一致，仅总时长 60 分钟、剩余 3 分钟时弹窗提醒（其他含看门狗/双向守护未改）
#include <windows.h>
#include <commctrl.h>
#include "countdown_ipc.h"
#include "lock_action.h"
#include <string>
#include <sstream>
#include <iomanip>
#include <wchar.h>
#include <stdlib.h>

#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")

// 全局变量（主 UI 进程）
HWND g_hWnd;
HWND g_hTimeLabel;
HWND g_hProgressBar;
HWND g_hExtendBtn;
HBRUSH g_hBgBrush;
HFONT g_hTimeFont;
HFONT g_hBtnFont;

HANDLE g_hGracefulEvent = NULL;
HANDLE g_hWatchdogProcess = NULL;
HANDLE g_hReverseWatchThread = NULL;
volatile BOOL g_stopReverseWatch = FALSE;
CRITICAL_SECTION g_csWatchdogSpawn;
HANDLE g_hSingleInstanceMutex = NULL;

int g_remaining = 3600;      // 60 分钟
int g_totalTime = 3600;
bool g_extended = false;
bool g_warningShown = false;
int g_warningCount = 0;

static void MakeGraceEventName(DWORD mainPid, wchar_t* buf, size_t cch)
{
    swprintf_s(buf, cch, L"Local\\Lock10Grace_%lu", mainPid);
}

static int WatchdogMain(DWORD mainPid)
{
    wchar_t evName[64];
    MakeGraceEventName(mainPid, evName, 64);

    HANDLE hMain = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, mainPid);
    HANDLE hEv = OpenEventW(SYNCHRONIZE, FALSE, evName);
    if (!hMain)
    {
        if (hEv) CloseHandle(hEv);
        return 1;
    }
    if (!hEv)
    {
        CloseHandle(hMain);
        return 1;
    }

    HANDLE objs[2] = { hMain, hEv };
    DWORD r = WaitForMultipleObjects(2, objs, FALSE, INFINITE);

    if (r == WAIT_OBJECT_0 + 1)
    {
        CloseHandle(hEv);
        CloseHandle(hMain);
        return 0;
    }

    if (r == WAIT_OBJECT_0)
    {
        if (WaitForSingleObject(hEv, 0) == WAIT_OBJECT_0)
        {
            CloseHandle(hEv);
            CloseHandle(hMain);
            return 0;
        }
        RequestLockViaHelper();
        CloseHandle(hEv);
        CloseHandle(hMain);
        return 0;
    }

    CloseHandle(hEv);
    CloseHandle(hMain);
    return 1;
}

static BOOL SpawnWatchdog(PROCESS_INFORMATION* piOut)
{
    wchar_t exe[MAX_PATH];
    if (!GetModuleFileNameW(NULL, exe, MAX_PATH))
        return FALSE;

    wchar_t cmdLine[512];
    swprintf_s(cmdLine, 512, L"\"%s\" --watchdog %lu", exe, GetCurrentProcessId());

    STARTUPINFOW si = { sizeof(si) };
    PROCESS_INFORMATION pi = {};
    if (!CreateProcessW(exe, cmdLine, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi))
        return FALSE;

    *piOut = pi;
    return TRUE;
}

static DWORD WINAPI ReverseWatchdogThread(LPVOID)
{
    while (!g_stopReverseWatch)
    {
        HANDLE wh = g_hWatchdogProcess;
        if (wh && WaitForSingleObject(wh, 0) == WAIT_OBJECT_0)
        {
            EnterCriticalSection(&g_csWatchdogSpawn);
            CloseHandle(wh);
            g_hWatchdogProcess = NULL;
            if (!g_stopReverseWatch)
            {
                // 看门狗进程异常结束：与「主进程结束由看门狗锁屏」对称，任一侧被结束都应锁屏
                RequestLockViaHelper();
                PROCESS_INFORMATION pi = {};
                if (SpawnWatchdog(&pi))
                {
                    CloseHandle(pi.hThread);
                    g_hWatchdogProcess = pi.hProcess;
                }
            }
            LeaveCriticalSection(&g_csWatchdogSpawn);
        }
        Sleep(400);
    }
    return 0;
}

static BOOL ParseWatchdogCommandLine(LPWSTR lpCmdLine, DWORD* outPid)
{
    if (!lpCmdLine)
        return FALSE;
    const wchar_t* p = lpCmdLine;
    while (*p == L' ' || *p == L'\t')
        p++;
    if (wcsncmp(p, L"--watchdog", 10) != 0)
        return FALSE;
    p += 10;
    if (*p != L'\0' && *p != L' ' && *p != L'\t')
        return FALSE;
    while (*p == L' ' || *p == L'\t')
        p++;
    wchar_t* end = NULL;
    unsigned long pid = wcstoul(p, &end, 10);
    if (p == end || pid == 0)
        return FALSE;
    *outPid = (DWORD)pid;
    return TRUE;
}

// 函数声明
LRESULT CALLBACK WndProc(HWND, UINT, WPARAM, LPARAM);
LRESULT CALLBACK WarningWndProc(HWND, UINT, WPARAM, LPARAM);
void UpdateDisplay();
void OnExtend();
void LockWorkstation();
void ShowWarning();
void DisableCloseButton(HWND hWnd);
std::wstring FormatTime(int seconds);
void CenterWindow(HWND hWnd, int width, int height);

static void CloseSingleInstanceMutex(void)
{
    if (g_hSingleInstanceMutex)
    {
        CloseHandle(g_hSingleInstanceMutex);
        g_hSingleInstanceMutex = NULL;
    }
}

static BOOL AcquireMainInstanceOrNotifyDuplicate(void)
{
    HANDLE h = CreateMutexW(NULL, FALSE, L"Local\\LockCountdown_Main_60");
    if (!h)
        return TRUE;
    if (GetLastError() == ERROR_ALREADY_EXISTS)
    {
        HWND w = FindWindowW(L"CountdownLockWindow", NULL);
        if (w)
        {
            if (IsIconic(w))
                ShowWindow(w, SW_RESTORE);
            SetForegroundWindow(w);
        }
        MessageBoxW(NULL,
            L"倒计时60分钟锁定器已在运行。\n\n点击确定后将尝试切换到已打开的窗口。",
            L"提示", MB_OK | MB_ICONINFORMATION);
        CloseHandle(h);
        return FALSE;
    }
    g_hSingleInstanceMutex = h;
    return TRUE;
}

// 入口点
int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance, LPWSTR lpCmdLine, int nCmdShow)
{
    DWORD watchPid = 0;
    if (ParseWatchdogCommandLine(lpCmdLine, &watchPid))
        return WatchdogMain(watchPid);

    if (!AcquireMainInstanceOrNotifyDuplicate())
        return 0;

    INITCOMMONCONTROLSEX icc = { sizeof(icc), ICC_PROGRESS_CLASS };
    InitCommonControlsEx(&icc);

    wchar_t evName[64];
    MakeGraceEventName(GetCurrentProcessId(), evName, 64);
    g_hGracefulEvent = CreateEventW(NULL, TRUE, FALSE, evName);
    if (!g_hGracefulEvent)
    {
        CloseSingleInstanceMutex();
        return 1;
    }

    InitializeCriticalSection(&g_csWatchdogSpawn);

    PROCESS_INFORMATION piWd = {};
    if (!SpawnWatchdog(&piWd))
    {
        CloseHandle(g_hGracefulEvent);
        g_hGracefulEvent = NULL;
        DeleteCriticalSection(&g_csWatchdogSpawn);
        CloseSingleInstanceMutex();
        return 1;
    }
    CloseHandle(piWd.hThread);
    g_hWatchdogProcess = piWd.hProcess;

    TryRegisterWithMonitorServiceOnce();
    StartMonitorServiceHeartbeat(60000);

    g_hReverseWatchThread = CreateThread(NULL, 0, ReverseWatchdogThread, NULL, 0, NULL);

    g_hBgBrush = CreateSolidBrush(RGB(26, 95, 56));

    const wchar_t CLASS_NAME[] = L"CountdownLockWindow";

    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInstance;
    wc.lpszClassName = CLASS_NAME;
    wc.hbrBackground = g_hBgBrush;
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.hIcon = LoadIcon(NULL, IDI_APPLICATION);

    RegisterClassExW(&wc);

    const wchar_t WARN_CLASS[] = L"WarningPopupWindow";
    WNDCLASSEXW wc2 = {};
    wc2.cbSize = sizeof(wc2);
    wc2.lpfnWndProc = WarningWndProc;
    wc2.hInstance = hInstance;
    wc2.lpszClassName = WARN_CLASS;
    wc2.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    wc2.hCursor = LoadCursor(NULL, IDC_ARROW);
    RegisterClassExW(&wc2);

    g_hWnd = CreateWindowExW(
        WS_EX_APPWINDOW,
        CLASS_NAME,
        L"倒计时60分钟锁定器",
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
        CW_USEDEFAULT, CW_USEDEFAULT, 420, 320,
        NULL, NULL, hInstance, NULL);

    if (!g_hWnd)
    {
        StopMonitorServiceHeartbeat();
        g_stopReverseWatch = TRUE;
        if (g_hReverseWatchThread)
        {
            WaitForSingleObject(g_hReverseWatchThread, 5000);
            CloseHandle(g_hReverseWatchThread);
        }
        if (g_hWatchdogProcess)
        {
            TerminateProcess(g_hWatchdogProcess, 1);
            CloseHandle(g_hWatchdogProcess);
        }
        CloseHandle(g_hGracefulEvent);
        DeleteCriticalSection(&g_csWatchdogSpawn);
        CloseSingleInstanceMutex();
        return 0;
    }

    DisableCloseButton(g_hWnd);

    g_hTimeFont = CreateFontW(72, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei");

    g_hBtnFont = CreateFontW(18, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei");

    g_hTimeLabel = CreateWindowW(L"STATIC", L"",
        WS_VISIBLE | WS_CHILD | SS_CENTER,
        50, 30, 320, 90,
        g_hWnd, NULL, hInstance, NULL);
    SendMessageW(g_hTimeLabel, WM_SETFONT, (WPARAM)g_hTimeFont, TRUE);

    g_hProgressBar = CreateWindowW(PROGRESS_CLASSW, NULL,
        WS_VISIBLE | WS_CHILD | PBS_SMOOTH,
        35, 135, 350, 20,
        g_hWnd, NULL, hInstance, NULL);
    SendMessageW(g_hProgressBar, PBM_SETRANGE, 0, MAKELPARAM(0, 100));
    SendMessageW(g_hProgressBar, PBM_SETPOS, 100, 0);

    g_hExtendBtn = CreateWindowW(L"BUTTON", L"延长 5 分钟",
        WS_VISIBLE | WS_CHILD | BS_PUSHBUTTON,
        60, 175, 300, 50,
        g_hWnd, (HMENU)1001, hInstance, NULL);
    SendMessageW(g_hExtendBtn, WM_SETFONT, (WPARAM)g_hBtnFont, TRUE);

    CenterWindow(g_hWnd, 420, 320);

    ShowWindow(g_hWnd, nCmdShow);
    UpdateWindow(g_hWnd);
    UpdateDisplay();

    SetTimer(g_hWnd, 1, 1000, NULL);

    MSG msg = {};
    while (GetMessageW(&msg, NULL, 0, 0))
    {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    StopMonitorServiceHeartbeat();
    g_stopReverseWatch = TRUE;
    if (g_hReverseWatchThread)
    {
        WaitForSingleObject(g_hReverseWatchThread, 8000);
        CloseHandle(g_hReverseWatchThread);
        g_hReverseWatchThread = NULL;
    }

    EnterCriticalSection(&g_csWatchdogSpawn);
    if (g_hWatchdogProcess)
    {
        CloseHandle(g_hWatchdogProcess);
        g_hWatchdogProcess = NULL;
    }
    LeaveCriticalSection(&g_csWatchdogSpawn);

    DeleteCriticalSection(&g_csWatchdogSpawn);

    DeleteObject(g_hTimeFont);
    DeleteObject(g_hBtnFont);
    DeleteObject(g_hBgBrush);

    if (g_hGracefulEvent)
    {
        CloseHandle(g_hGracefulEvent);
        g_hGracefulEvent = NULL;
    }

    CloseSingleInstanceMutex();
    return 0;
}

// 窗口过程
LRESULT CALLBACK WndProc(HWND hWnd, UINT message, WPARAM wParam, LPARAM lParam)
{
    switch (message)
    {
    case WM_TIMER:
        if (g_remaining > 0)
        {
            g_remaining--;
            UpdateDisplay();

            if (g_remaining == 180 && !g_warningShown) // 提前 3 分钟
            {
                g_warningShown = true;
                ShowWarning();
            }
        }
        else
        {
            KillTimer(hWnd, 1);
            LockWorkstation();
            DestroyWindow(hWnd);
        }
        return 0;

    case WM_COMMAND:
        if (LOWORD(wParam) == 1001)
            OnExtend();
        return 0;

    case WM_KEYDOWN:
        if (wParam == 'L' && (GetKeyState(VK_CONTROL) & 0x8000)
            && (GetKeyState(VK_SHIFT) & 0x8000))
            LockWorkstation();
        return 0;

    case WM_SYSCOMMAND:
        if ((wParam & 0xFFF0) == SC_CLOSE)
        {
            MessageBeep(MB_ICONHAND);
            MessageBoxW(hWnd, L"无法关闭倒计时窗口！", L"提示",
                MB_OK | MB_ICONWARNING);
            return 0;
        }
        break;

    case WM_DESTROY:
        // 不触发 g_hGracefulEvent：主进程结束时应由看门狗调用 LockWorkStation（含倒计时结束
        // 先 Lock 再 DestroyWindow 的情况，重复锁定无害）。
        PostQuitMessage(0);
        return 0;

    default:
        return DefWindowProcW(hWnd, message, wParam, lParam);
    }
    return 0;
}

void UpdateDisplay()
{
    std::wstring timeStr = FormatTime(g_remaining);
    SetWindowTextW(g_hTimeLabel, timeStr.c_str());

    int percent = g_totalTime > 0 ? (g_remaining * 100) / g_totalTime : 0;
    SendMessageW(g_hProgressBar, PBM_SETPOS, percent, 0);
}

void OnExtend()
{
    if (g_extended)
    {
        MessageBeep(MB_ICONHAND);
        return;
    }

    g_remaining += 300;
    g_extended = true;
    g_totalTime = g_remaining;

    EnableWindow(g_hExtendBtn, FALSE);
    SetWindowTextW(g_hExtendBtn, L"已延长（不可用）");

    MessageBeep(MB_OK);
    UpdateDisplay();
}

void LockWorkstation()
{
    RequestLockViaHelper();
}

void ShowWarning()
{
    FLASHWINFO fi = { sizeof(FLASHWINFO) };
    fi.hwnd = g_hWnd;
    fi.dwFlags = FLASHW_ALL | FLASHW_TIMERNOFG;
    fi.uCount = 5;
    FlashWindowEx(&fi);
    MessageBeep(MB_ICONEXCLAMATION);

    const wchar_t WARN_CLASS[] = L"WarningPopupWindow";
    const int w = 360;
    const int h = 120;
    RECT rect;
    GetWindowRect(g_hWnd, &rect);
    int x = rect.left + 30;
    int y = rect.top + 30 + g_warningCount * (h + 12);

    HWND hWarn = CreateWindowExW(WS_EX_TOPMOST, WARN_CLASS, L"⚠️ 警告",
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
        x, y, w, h,
        NULL, NULL, GetModuleHandle(NULL), NULL);

    if (hWarn)
    {
        const wchar_t* text = L"约 3 分钟后系统将锁定！\n请保存您的工作。";
        size_t len = wcslen(text) + 1;
        wchar_t* buf = new wchar_t[len];
        wcscpy_s(buf, len, text);
        SetPropW(hWarn, L"POPUP_MSG", (HANDLE)buf);

        g_warningCount++;
        ShowWindow(hWarn, SW_SHOW);
        UpdateWindow(hWarn);
    }
}

void DisableCloseButton(HWND hWnd)
{
    HMENU hMenu = GetSystemMenu(hWnd, FALSE);
    if (hMenu)
    {
        EnableMenuItem(hMenu, SC_CLOSE, MF_BYCOMMAND | MF_GRAYED);
        EnableMenuItem(hMenu, SC_MINIMIZE, MF_BYCOMMAND | MF_ENABLED);
        DrawMenuBar(hWnd);
    }
}

std::wstring FormatTime(int seconds)
{
    int mins = seconds / 60;
    int secs = seconds % 60;
    std::wstringstream ss;
    ss << std::setfill(L'0') << std::setw(2) << mins
       << L":" << std::setw(2) << secs;
    return ss.str();
}

void CenterWindow(HWND hWnd, int width, int height)
{
    int screenWidth = GetSystemMetrics(SM_CXSCREEN);
    int screenHeight = GetSystemMetrics(SM_CYSCREEN);
    int x = (screenWidth - width) / 2;
    int y = (screenHeight - height) / 2;
    SetWindowPos(hWnd, NULL, x, y, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
}

LRESULT CALLBACK WarningWndProc(HWND hWnd, UINT message, WPARAM wParam, LPARAM lParam)
{
    switch (message)
    {
    case WM_CREATE:
    {
        RECT rc;
        GetClientRect(hWnd, &rc);
        int w = rc.right - rc.left;

        wchar_t* msg = (wchar_t*)GetPropW(hWnd, L"POPUP_MSG");
        const wchar_t* display = msg ? msg : L"约 3 分钟后系统将锁定！\n请保存您的工作。";

        CreateWindowW(L"STATIC", display,
            WS_VISIBLE | WS_CHILD | SS_CENTER | SS_CENTERIMAGE,
            10, 10, w - 20, 60,
            hWnd, NULL, GetModuleHandle(NULL), NULL);

        CreateWindowW(L"BUTTON", L"确定",
            WS_VISIBLE | WS_CHILD | BS_PUSHBUTTON,
            (w - 80) / 2, rc.bottom - 45, 80, 30,
            hWnd, (HMENU)2001, GetModuleHandle(NULL), NULL);
        return 0;
    }
    case WM_COMMAND:
        if (LOWORD(wParam) == 2001)
            DestroyWindow(hWnd);
        return 0;
    case WM_DESTROY:
    {
        wchar_t* msg = (wchar_t*)GetPropW(hWnd, L"POPUP_MSG");
        if (msg)
        {
            RemovePropW(hWnd, L"POPUP_MSG");
            delete[] msg;
        }
        if (g_warningCount > 0) g_warningCount--;
        return 0;
    }

    default:
        return DefWindowProcW(hWnd, message, wParam, lParam);
    }
}
