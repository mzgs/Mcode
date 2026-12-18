<#
.SYNOPSIS
    Install Mcode and register an auto-starting headless remote worker on Windows.

.EXAMPLE
    & ([scriptblock]::Create((irm https://raw.githubusercontent.com/mzgs/Mcode/main/install-worker.ps1))) -Relay 92.6.163.21:7420 -Key mcr_... -Name win-pc

.EXAMPLE
    & ([scriptblock]::Create((irm https://raw.githubusercontent.com/mzgs/Mcode/main/install-worker.ps1))) -Uninstall
#>
[CmdletBinding()]
param(
    [string]$Relay = $env:MCODE_RELAY_URL,
    [string]$Key = $env:MCODE_RELAY_KEY,
    [string]$Name = $(if ($env:MCODE_WORKER_NAME) { $env:MCODE_WORKER_NAME } else { $env:COMPUTERNAME }),
    [string]$Version = "",
    [string]$Repo = "mzgs/Mcode",
    [switch]$SkipInstall,
    [switch]$Uninstall
)

$ErrorActionPreference = "Stop"
[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12

$TaskName   = "McodeWorker"
$InstallDir = Join-Path $env:LOCALAPPDATA "Mcode"
$ExePath    = Join-Path $InstallDir "mcode.exe"
$McodeDir   = Join-Path $env:USERPROFILE ".mcode"
$KeyFile    = Join-Path $McodeDir "worker.key"

function Stop-ExistingWorker {
    foreach ($tn in @($TaskName, "McodeWorkerRestart")) {
        $existingTask = Get-ScheduledTask -TaskName $tn -ErrorAction SilentlyContinue
        if ($existingTask) {
            try { Stop-ScheduledTask -TaskName $tn -ErrorAction SilentlyContinue } catch {}
        }
    }
    Unregister-ScheduledTask -TaskName "McodeWorkerRestart" -Confirm:$false -ErrorAction SilentlyContinue
    try {
        $procs = Get-CimInstance Win32_Process -Filter "Name='mcode.exe'" -ErrorAction SilentlyContinue
        foreach ($p in $procs) {
            if ($p.CommandLine -and $p.CommandLine -like "*--serve*") {
                Stop-Process -Id $p.ProcessId -Force -ErrorAction SilentlyContinue
            }
        }
    } catch {}
    Start-Sleep -Milliseconds 400
}

if ($Uninstall) {
    Write-Host "Stopping and removing Mcode Worker..."
    Stop-ExistingWorker
    Unregister-ScheduledTask -TaskName $TaskName -Confirm:$false -ErrorAction SilentlyContinue
    if (Test-Path $KeyFile) { Remove-Item -Force $KeyFile -ErrorAction SilentlyContinue }
    $StampFile = Join-Path $McodeDir "worker-last-update-check"
    if (Test-Path $StampFile) { Remove-Item -Force $StampFile -ErrorAction SilentlyContinue }
    Write-Host "Mcode Worker uninstalled (Mcode app files in $InstallDir were kept)."
    return
}

if ([string]::IsNullOrWhiteSpace($Relay)) {
    throw "Missing -Relay <host:port> (e.g. -Relay 92.6.163.21:7420)."
}
if ([string]::IsNullOrWhiteSpace($Key)) {
    throw "Missing -Key <auth-key> (e.g. -Key mcr_...)."
}
if ([string]::IsNullOrWhiteSpace($Name)) {
    $Name = "windows-pc"
}
if ($Relay -match '["\r\n]' -or $Name -match '["\r\n]') {
    throw "Relay address and worker name must not contain quotes or newlines."
}

$RepoName = ($Repo -split "/")[-1]

if (-not $SkipInstall) {
    $Tag = $Version
    if ([string]::IsNullOrWhiteSpace($Tag)) {
        Write-Host "Checking latest $Repo release..."
        $rel = Invoke-RestMethod -Uri "https://api.github.com/repos/$Repo/releases/latest" -Headers @{ "User-Agent" = "mcode-worker-installer" }
        $Tag = $rel.tag_name
        if ([string]::IsNullOrWhiteSpace($Tag)) {
            throw "Could not determine latest GitHub Release for $Repo."
        }
    } elseif (-not $Tag.StartsWith("v")) {
        $Tag = "v$Tag"
    }

    $Arch = if ($env:PROCESSOR_ARCHITECTURE -eq "ARM64") { "arm64" } else { "x64" }
    $Asset = "$RepoName-$Tag-windows-$Arch.zip"
    $Url = "https://github.com/$Repo/releases/download/$Tag/$Asset"
    $SumsUrl = "https://github.com/$Repo/releases/download/$Tag/SHA256SUMS.txt"

    $TmpDir = Join-Path ([System.IO.Path]::GetTempPath()) ("mcode-worker-" + [guid]::NewGuid().ToString("N"))
    New-Item -ItemType Directory -Force -Path $TmpDir | Out-Null

    try {
        $ZipPath = Join-Path $TmpDir $Asset
        Write-Host "Downloading $Repo $Tag (windows/$Arch)..."
        Invoke-WebRequest -Uri $Url -OutFile $ZipPath -UseBasicParsing

        # Verify SHA-256 when SHA256SUMS.txt is published with the release
        try {
            $SumsPath = Join-Path $TmpDir "SHA256SUMS.txt"
            Invoke-WebRequest -Uri $SumsUrl -OutFile $SumsPath -UseBasicParsing
            $expected = $null
            foreach ($line in Get-Content $SumsPath) {
                if ($line -match '^\s*([0-9a-fA-F]{64})\s+\*?(.+?)\s*$') {
                    if ($Matches[2] -eq $Asset) { $expected = $Matches[1].ToLowerInvariant(); break }
                }
            }
            if ($expected) {
                $actual = (Get-FileHash -Path $ZipPath -Algorithm SHA256).Hash.ToLowerInvariant()
                if ($actual -ne $expected) {
                    throw "SHA-256 verification failed for $Asset."
                }
            }
        } catch {
            if ($_.Exception.Message -like "*SHA-256 verification failed*") { throw }
        }

        $ExtractDir = Join-Path $TmpDir "extract"
        Expand-Archive -Path $ZipPath -DestinationPath $ExtractDir -Force

        $FoundExe = Get-ChildItem -Path $ExtractDir -Filter "mcode.exe" -Recurse | Select-Object -First 1
        if (-not $FoundExe) {
            throw "mcode.exe was not found inside $Asset."
        }

        Stop-ExistingWorker
        New-Item -ItemType Directory -Force -Path $InstallDir | Out-Null
        Copy-Item -Path (Join-Path $FoundExe.Directory.FullName "*") -Destination $InstallDir -Recurse -Force

        # Add %LOCALAPPDATA%\Mcode to user PATH if not present
        $UserPath = [Environment]::GetEnvironmentVariable("Path", "User")
        $Entries = if ($UserPath) { $UserPath -split ";" } else { @() }
        if ($Entries -notcontains $InstallDir) {
            $NewPath = if ($UserPath) { "$UserPath;$InstallDir" } else { $InstallDir }
            [Environment]::SetEnvironmentVariable("Path", $NewPath, "User")
        }
    } finally {
        Remove-Item -Recurse -Force $TmpDir -ErrorAction SilentlyContinue
    }
} else {
    if (-not (Test-Path $ExePath)) {
        $cmd = Get-Command mcode.exe -ErrorAction SilentlyContinue
        if ($cmd) { $ExePath = $cmd.Source }
        else { throw "mcode.exe not found at $ExePath (omit -SkipInstall to download it)." }
    }
    Stop-ExistingWorker
}

# Store auth key in a user-private file so it never appears in process command lines
New-Item -ItemType Directory -Force -Path $McodeDir | Out-Null
[System.IO.File]::WriteAllText($KeyFile, $Key.Trim(), (New-Object System.Text.UTF8Encoding $false))
try {
    $sid = [System.Security.Principal.WindowsIdentity]::GetCurrent().User.Value
    & icacls $KeyFile /inheritance:r /grant:r "*${sid}:(R,W)" | Out-Null
} catch {}

# Register auto-start Scheduled Task (current user, no admin required, no console window)
$ArgLine = "--serve --relay `"$Relay`" --key-file `"$KeyFile`" --name `"$Name`" --quiet"
$Action  = New-ScheduledTaskAction -Execute $ExePath -Argument $ArgLine
$Trigger = New-ScheduledTaskTrigger -AtLogOn -User "$env:USERDOMAIN\$env:USERNAME"
$Settings = New-ScheduledTaskSettingsSet `
    -AllowStartIfOnBatteries `
    -DontStopIfGoingOnBatteries `
    -StartWhenAvailable `
    -RestartCount 999 `
    -RestartInterval (New-TimeSpan -Minutes 1) `
    -ExecutionTimeLimit ([TimeSpan]::Zero) `
    -MultipleInstances IgnoreNew

Register-ScheduledTask `
    -TaskName $TaskName `
    -Action $Action `
    -Trigger $Trigger `
    -Settings $Settings `
    -Description "Mcode headless remote worker connected to $Relay" `
    -Force | Out-Null

Start-ScheduledTask -TaskName $TaskName

Write-Host ""
Write-Host "================================================================" -ForegroundColor Green
Write-Host "  Mcode Worker installed and running in the background!" -ForegroundColor Green
Write-Host "================================================================" -ForegroundColor Green
Write-Host "  Binary   : $ExePath"
Write-Host "  Worker   : $Name"
Write-Host "  Relay    : $Relay"
Write-Host "  Startup  : Windows Scheduled Task '$TaskName' (auto-starts at logon)"
Write-Host "  Updates  : Automatic daily check & self-update (when idle)"
Write-Host ""
Write-Host "  Open Mcode on your Mac/laptop -> Settings -> Remote -> '$Name' will appear."
Write-Host "  To uninstall later: re-run this script with -Uninstall"
Write-Host "================================================================"
