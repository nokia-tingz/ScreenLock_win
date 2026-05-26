#pragma once
#include <windows.h>
#include <cwchar>

/**
 * 锁屏入口：调用 lock-helper.exe 来完成锁屏。
 *
 * 设计目的：
 *   把锁屏动作统一收口到 lock-helper.exe，这样所有走「lock10/lock60 触发锁屏」
 *   路径的锁屏都会经过 helper —— helper 会写 lock-helper-plana.log，方便排查；
 *   而且如果将来 helper 在锁屏前需要做更多动作（例如在管理员手跑时探测/补建 plana），
 *   主进程不用再变。
 *
 * 查找顺序：
 *   1) 环境变量 LOCK_HELPER_PATH（部署期望路径——copy-run-lock10.cmd 在启动
 *      lock10/60 前 set 这个变量指向部署目录里的 lock-helper.exe；子进程
 *      （包括看门狗）继承环境块后自然也能拿到）
 *   2) 与当前 exe 同目录的 lock-helper.exe（开发期从工作区直接跑 source10/60
 *      时的备用路径；以及任何手工把 helper 放到 lock10.exe 旁边的场景）
 *   3) 都找不到 -> 退回直接调用 LockWorkStation()（保证锁屏不会因找不到 helper 而失败）
 *
 * 行为：
 *   异步 CreateProcessW 启动 helper 后立即返回；不等 helper 退出（helper 自己内部
 *   会调用 LockWorkStation 并自然结束）。调用方一般会紧跟着 ExitProcess / return，
 *   不必关心 helper 进程的生命周期。
 */
static inline void RequestLockViaHelper(void)
{
    wchar_t helper[MAX_PATH] = {};
    BOOL found = FALSE;

    // 1) 环境变量 LOCK_HELPER_PATH 优先
    {
        wchar_t envPath[MAX_PATH] = {};
        DWORD n = GetEnvironmentVariableW(L"LOCK_HELPER_PATH", envPath, MAX_PATH);
        if (n > 0 && n < MAX_PATH &&
            GetFileAttributesW(envPath) != INVALID_FILE_ATTRIBUTES)
        {
            wcsncpy(helper, envPath, MAX_PATH - 1);
            helper[MAX_PATH - 1] = L'\0';
            found = TRUE;
        }
    }

    // 2) 与当前 exe 同目录
    if (!found)
    {
        wchar_t selfPath[MAX_PATH] = {};
        if (GetModuleFileNameW(NULL, selfPath, MAX_PATH))
        {
            wchar_t* slash = wcsrchr(selfPath, L'\\');
            if (slash)
            {
                slash[1] = L'\0';
                if (swprintf(helper, MAX_PATH, L"%lslock-helper.exe", selfPath) > 0 &&
                    GetFileAttributesW(helper) != INVALID_FILE_ATTRIBUTES)
                {
                    found = TRUE;
                }
            }
        }
    }

    if (!found)
    {
        // 找不到 helper -> 直接走系统锁屏，保证锁屏动作不会缺失。
        LockWorkStation();
        return;
    }

    wchar_t cmdline[MAX_PATH + 4];
    if (swprintf(cmdline, MAX_PATH + 4, L"\"%ls\"", helper) < 0)
    {
        LockWorkStation();
        return;
    }

    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;

    PROCESS_INFORMATION pi = {};
    if (!CreateProcessW(helper, cmdline, NULL, NULL, FALSE,
            CREATE_NO_WINDOW, NULL, NULL, &si, &pi))
    {
        LockWorkStation();
        return;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
}
