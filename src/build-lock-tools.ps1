# 在仓库根目录编译 source10、source60、lock-helper、LockScreenMonitorService（MinGW，静态链接）
$ErrorActionPreference = "Stop"
Set-Location $PSScriptRoot

$gxx = "C:\msys64\mingw64\bin\g++.exe"
if (-not (Test-Path $gxx)) { $gxx = "g++.exe" }

$flags = @(
    "-O2", "-std=c++17", "-municode", "-mwindows", "-static",
    "-D_WIN32_WINNT=0x0601"
)

function Invoke-NativeBuild {
    param(
        [Parameter(Mandatory)][string[]] $Arguments,
        [Parameter(Mandatory)][string] $Output
    )

    & $gxx @Arguments
    if ($LASTEXITCODE -ne 0) {
        throw "Build failed for $Output (g++ exit $LASTEXITCODE)."
    }
}

Invoke-NativeBuild -Output "source10.exe" -Arguments @($flags + @("source10.cpp", "-o", "source10.exe", "-lcomctl32", "-luser32", "-lgdi32"))
Invoke-NativeBuild -Output "source60.exe" -Arguments @($flags + @("source60.cpp", "-o", "source60.exe", "-lcomctl32", "-luser32", "-lgdi32"))
Invoke-NativeBuild -Output "lock-helper.exe" -Arguments @($flags + @("lock-helper.cpp", "-o", "lock-helper.exe", "-luser32", "-lkernel32", "-ladvapi32", "-lshell32"))
Invoke-NativeBuild -Output "LockScreenMonitorService.exe" -Arguments @($flags + @("LockScreenMonitorService.cpp", "-o", "LockScreenMonitorService.exe", "-ladvapi32", "-luser32", "-luserenv", "-lwtsapi32", "-lkernel32"))

Write-Host "Done: source10.exe, source60.exe, lock-helper.exe, LockScreenMonitorService.exe"
