#requires -Version 5.1
<#
.SYNOPSIS
  Creates scheduled task "plana" (Task Scheduler: \plana) — logon + session unlock → runs your copy-run-lock10.cmd.

.DESCRIPTION
  Requires Administrator. Prefer elevated PowerShell (interactive) so errors are visible.

  Registration order:
    1) Register-ScheduledTask -Xml (Task XML 1.2, UTF-16 file)
    2) schtasks /Create /TN "\plana" /XML <file> /F

  LogonTrigger and SessionStateChangeTrigger use the current account name (DOMAIN\User), not a SID.

  Cmd path:
    - Default: script folder copy-run-lock10.cmd, then C:\copy-run-lock10.cmd if missing.
    - Override: -CmdPath 'C:\copy-run-lock10.cmd' (common if you keep the launcher at drive root).
#>
[CmdletBinding()]
param(
    [string] $CmdPath = '',
    [switch] $KeepTempXmlOnFailure
)

$ErrorActionPreference = 'Stop'

$PlanaTaskName = 'plana'
$SchTasksTn = '\plana'

# When invoked as a hidden child (e.g. by lock-helper) stdout/stderr are lost.
# Mirror all host writes + errors to a sibling log file so callers can diagnose.
$PlanaLogPath = Join-Path $PSScriptRoot 'create-plana-task.log'
try {
    $logStream = [System.IO.StreamWriter]::new($PlanaLogPath, $true, [System.Text.UTF8Encoding]::new($true))
    $logStream.AutoFlush = $true
    $logStream.WriteLine('---- {0:yyyy-MM-dd HH:mm:ss} create-plana-task.ps1 start ----' -f (Get-Date))
}
catch {
    $logStream = $null
}

function Write-PlanaLog {
    param([string] $Line)
    if ($null -ne $logStream) {
        try { $logStream.WriteLine($Line) } catch { }
    }
}

# When -CmdPath omitted: try workspace script dir first, then drive root (documented common location).
$CmdPathCandidates = @(
    $(if ($CmdPath) { $CmdPath } else { $null }),
    (Join-Path $PSScriptRoot 'copy-run-lock10.cmd'),
    'C:\copy-run-lock10.cmd'
) | Where-Object { $_ -and $_.Trim().Length -gt 0 } | Select-Object -Unique

function Test-IsAdmin {
    ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
        [Security.Principal.WindowsBuiltInRole]::Administrator)
}

function Write-Plana {
    param([string] $Message)
    Write-Host "[plana] $Message" -ForegroundColor Cyan
    Write-PlanaLog "[plana] $Message"
}

function Write-ExceptionTree {
    param([System.Exception] $Ex)
    $depth = 0
    while ($null -ne $Ex) {
        $pad = ('  ' * $depth)
        $line = "${pad}$($Ex.GetType().FullName): $($Ex.Message)"
        Write-Host $line -ForegroundColor Red
        Write-PlanaLog $line
        $Ex = $Ex.InnerException
        $depth++
    }
}

function Format-CmdCArgument {
    param([Parameter(Mandatory)][string] $ScriptPath)
    if ($ScriptPath -match '\s') { return ('/c ""{0}""' -f $ScriptPath) }
    return ('/c "{0}"' -f $ScriptPath)
}

function Resolve-CmdPath {
    foreach ($c in $CmdPathCandidates) {
        if (Test-Path -LiteralPath $c) {
            return (Resolve-Path -LiteralPath $c).Path
        }
    }
    $listed = $CmdPathCandidates -join '; '
    throw "Could not find copy-run-lock10.cmd. Tried: $listed. Pass -CmdPath or place the file under the script folder or C:\."
}

function Build-PlanaTaskXml {
    param(
        [Parameter(Mandatory)][string] $CmdPathResolved
    )
    $argLine = Format-CmdCArgument -ScriptPath $CmdPathResolved
    $desc = [System.Security.SecurityElement]::Escape("plana: any-user logon or unlock -> $CmdPathResolved")

    # 触发器不带 <UserId> -> 任何用户登录/解锁都触发。
    # Principal 用 GroupId=BUILTIN\Users (S-1-5-32-545)，
    # 任务以「实际触发它的那个交互用户」身份运行，copy-run-lock10.cmd
    # 里的 %USERNAME% 会得到正确的用户名（tingz / Oscar / ...）。
    return @"
<?xml version="1.0" encoding="utf-16"?>
<Task version="1.2" xmlns="http://schemas.microsoft.com/windows/2004/02/mit/task">
  <RegistrationInfo>
    <Description>$desc</Description>
    <URI>$SchTasksTn</URI>
  </RegistrationInfo>
  <Triggers>
    <LogonTrigger>
      <Enabled>true</Enabled>
    </LogonTrigger>
    <SessionStateChangeTrigger>
      <Enabled>true</Enabled>
      <StateChange>SessionUnlock</StateChange>
    </SessionStateChangeTrigger>
  </Triggers>
  <Principals>
    <Principal id="Author">
      <GroupId>S-1-5-32-545</GroupId>
      <RunLevel>LeastPrivilege</RunLevel>
    </Principal>
  </Principals>
  <Settings>
    <MultipleInstancesPolicy>IgnoreNew</MultipleInstancesPolicy>
    <DisallowStartIfOnBatteries>false</DisallowStartIfOnBatteries>
    <StopIfGoingOnBatteries>false</StopIfGoingOnBatteries>
    <AllowHardTerminate>true</AllowHardTerminate>
    <StartWhenAvailable>true</StartWhenAvailable>
    <RunOnlyIfNetworkAvailable>false</RunOnlyIfNetworkAvailable>
    <IdleSettings>
      <StopOnIdleEnd>true</StopOnIdleEnd>
      <RestartOnIdle>false</RestartOnIdle>
    </IdleSettings>
    <AllowStartOnDemand>true</AllowStartOnDemand>
    <Enabled>true</Enabled>
    <Hidden>false</Hidden>
    <RunOnlyIfIdle>false</RunOnlyIfIdle>
    <WakeToRun>false</WakeToRun>
    <ExecutionTimeLimit>PT1H</ExecutionTimeLimit>
    <Priority>7</Priority>
  </Settings>
  <Actions Context="Author">
    <Exec>
      <Command>%SystemRoot%\System32\cmd.exe</Command>
      <Arguments><![CDATA[$argLine]]></Arguments>
    </Exec>
  </Actions>
</Task>
"@
}

function Write-PlanaTaskXmlFile {
    param(
        [Parameter(Mandatory)][string] $XmlText,
        [Parameter(Mandatory)][string] $Path
    )
    $doc = New-Object System.Xml.XmlDocument
    $doc.PreserveWhitespace = $true
    $doc.LoadXml($XmlText)
    $utf16 = New-Object System.Text.UnicodeEncoding $false, $true
    $writer = New-Object System.IO.StreamWriter($Path, $false, $utf16)
    try { $doc.Save($writer) }
    finally { $writer.Dispose() }
}

function Register-ViaSchTasks {
    param([Parameter(Mandatory)][string] $XmlPath)
    Write-Plana "schtasks /Create /TN $SchTasksTn /XML <file> /F ..."
    $combined = & schtasks.exe /Create /TN $SchTasksTn /XML $XmlPath /F 2>&1
    $exit = $LASTEXITCODE
    if ($exit -ne 0) {
        Write-Host "schtasks exit code: $exit" -ForegroundColor Red
        Write-PlanaLog "schtasks exit code: $exit"
        if ($null -ne $combined -and ($combined | Measure-Object).Count -gt 0) {
            $text = ($combined | Out-String)
            Write-Host $text -ForegroundColor Red
            Write-PlanaLog $text
        }
        throw "schtasks /Create failed (exit $exit)."
    }
}

function Assert-PlanaRegistered {
    $t = Get-ScheduledTask -TaskPath '\' -TaskName $PlanaTaskName -ErrorAction Stop
    $full = if ($t.TaskPath -eq '\') { "\$($t.TaskName)" } else { "$($t.TaskPath)$($t.TaskName)".Replace('\\', '\') }
    Write-Plana "Get-ScheduledTask: $full (State: $($t.State))"

    $q = & schtasks.exe /Query /TN $SchTasksTn /FO LIST /V 2>&1
    if ($LASTEXITCODE -ne 0) {
        Write-Host ($q | Out-String) -ForegroundColor Red
        throw "schtasks /Query /TN $SchTasksTn failed (exit $LASTEXITCODE)."
    }
    Write-Plana "schtasks /Query /TN $SchTasksTn - OK."
}

# --- main ---
Write-Plana "Elevated: $(Test-IsAdmin). Account: $([Security.Principal.WindowsIdentity]::GetCurrent().Name)"
if (-not (Test-IsAdmin)) {
    # IMPORTANT: keep deterministic exit code for callers (e.g. lock-helper).
    # With $ErrorActionPreference='Stop', Write-Error would throw and turn this into exit 1.
    Write-Plana 'Administrator privileges are required. Open PowerShell as Administrator and run this script again.'
    if ($null -ne $logStream) { try { $logStream.Dispose() } catch { } }
    exit 2
}

$cmdResolved = Resolve-CmdPath
Write-Plana "Action cmd script: $cmdResolved"
Write-Plana 'Triggers: any-user logon + any-user session unlock; Principal: BUILTIN\Users (S-1-5-32-545).'

$xmlPath = Join-Path $env:TEMP 'plana-task-import.xml'
$registered = $false

try {
    $xmlText = Build-PlanaTaskXml -CmdPathResolved $cmdResolved
    Write-PlanaTaskXmlFile -XmlText $xmlText -Path $xmlPath
    Write-Verbose "Wrote UTF-16 task XML: $xmlPath"

    $xmlForRegister = [System.IO.File]::ReadAllText($xmlPath, [System.Text.Encoding]::Unicode)

    Write-Plana 'Register-ScheduledTask -Xml ...'
    try {
        Register-ScheduledTask -TaskName $PlanaTaskName -Xml $xmlForRegister -Force | Out-Null
    }
    catch {
        Write-Host '--- Register-ScheduledTask -Xml failed ---' -ForegroundColor Yellow
        Write-PlanaLog '--- Register-ScheduledTask -Xml failed ---'
        Write-ExceptionTree -Ex $_.Exception
        Write-Plana 'Falling back to schtasks /Create ...'
        Register-ViaSchTasks -XmlPath $xmlPath
    }

    Assert-PlanaRegistered
    $registered = $true

    Write-Plana 'Success. Task Scheduler Library -> plana (path \plana).'
    Write-Plana "Verify: schtasks /Query /TN `"$SchTasksTn`""
    exit 0
}
catch {
    Write-Host '--- plana registration failed ---' -ForegroundColor Red
    Write-PlanaLog '--- plana registration failed ---'
    Write-ExceptionTree -Ex $_.Exception
    if ($_.ScriptStackTrace) {
        Write-Host $_.ScriptStackTrace -ForegroundColor DarkYellow
        Write-PlanaLog $_.ScriptStackTrace
    }
    Write-Error -ErrorRecord $_
    exit 1
}
finally {
    if ($registered -or -not $KeepTempXmlOnFailure) {
        Remove-Item -LiteralPath $xmlPath -Force -ErrorAction SilentlyContinue
    }
    elseif (Test-Path -LiteralPath $xmlPath) {
        Write-Plana "Kept XML for inspection: $((Resolve-Path -LiteralPath $xmlPath).Path)"
    }
    if ($null -ne $logStream) { try { $logStream.Dispose() } catch { } }
}
