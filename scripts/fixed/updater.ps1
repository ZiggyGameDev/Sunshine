# moonlight-fixed Sunshine updater.
#
# One-time setup, from an elevated PowerShell (replaces the Sunshine in Program Files, keeps
# its config, pairing and service, and registers the update task):
#
#   powershell -ExecutionPolicy Bypass -File updater.ps1 -Install [-Zip sunshine-fixed-windows-x64.zip]
#
# After that the "SunshineFixedUpdater" scheduled task runs this as SYSTEM at boot and every
# 10 minutes. It reads releases/latest/download/latest.json from the fork (same scheme as
# stream-thing), and when there's a newer build and no stream running (config\fixed_status.json,
# written by Sunshine every 5 s) it swaps the files, restarts the service, and checks the new
# build comes up. If it doesn't, the previous files go back.
#
# It also notes in the log when Sunshine's heartbeat goes stale while the service is running,
# which is what a hung Sunshine looks like.
#
# Log: <install dir>\config\fixed-updater.log
param(
    [switch]$Install,
    [string]$Zip,
    [switch]$Force,
    [string]$InstallDir = 'C:\Program Files\Sunshine',
    [string]$Repo = 'ZiggyGameDev/Sunshine',
    [string]$ServiceName = 'SunshineService'
)
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12

$TaskName = 'SunshineFixedUpdater'
$ConfigDir = Join-Path $InstallDir 'config'
$StateDir = Join-Path $env:ProgramData 'SunshineFixed'
$BuildFile = Join-Path $InstallDir 'fixed-build.txt'
$StatusFile = Join-Path $ConfigDir 'fixed_status.json'
$Log = Join-Path $ConfigDir 'fixed-updater.log'
New-Item -ItemType Directory -Force $StateDir, $ConfigDir | Out-Null

function Write-Log([string]$msg) {
    $line = "$(Get-Date -Format 'yyyy-MM-dd HH:mm:ss') $msg"
    Write-Host $line
    if ((Test-Path $Log) -and (Get-Item $Log).Length -gt 2MB) {
        Move-Item -Force $Log "$Log.old"
    }
    Add-Content -Path $Log -Value $line
}

function Get-InstalledBuild {
    if (Test-Path $BuildFile) { return [int64]((Get-Content $BuildFile -Raw).Trim()) }
    return [int64]0
}

function Get-SunshineStatus {
    if (-not (Test-Path $StatusFile)) { return $null }
    try {
        $s = Get-Content $StatusFile -Raw | ConvertFrom-Json
        $age = [DateTimeOffset]::UtcNow.ToUnixTimeSeconds() - [int64]$s.unix_time
        $s | Add-Member -NotePropertyName age -NotePropertyValue $age -Force
        return $s
    } catch { return $null }
}

function Invoke-Robocopy([string]$from, [string]$to, [string[]]$extra) {
    robocopy $from $to @extra /NFL /NDL /NJH /NJS /NP /R:5 /W:1 | Out-Null
    if ($LASTEXITCODE -ge 8) { throw "robocopy $from -> $to failed ($LASTEXITCODE)" }
}

function Stop-Sunshine {
    $svc = Get-Service $ServiceName -ErrorAction SilentlyContinue
    if ($svc -and $svc.Status -ne 'Stopped') {
        Stop-Service $ServiceName -Force
        $svc.WaitForStatus('Stopped', [TimeSpan]::FromSeconds(30))
    }
    Get-Process sunshine -ErrorAction SilentlyContinue |
        Where-Object { $_.Path -and $_.Path.StartsWith($InstallDir, [StringComparison]::OrdinalIgnoreCase) } |
        Stop-Process -Force
    Start-Sleep -Seconds 2
}

function Start-Sunshine {
    # A failure here is caught by the startup check, which then rolls back
    try { Start-Service $ServiceName } catch { Write-Log "couldn't start $ServiceName`: $_" }
}

# Wait for the heartbeat of the given build. Sunshine only runs while someone is logged in to
# the console, so with nobody logged in there's nothing to wait for.
function Test-Healthy([int64]$build) {
    $loggedIn = @(Get-CimInstance Win32_ComputerSystem).UserName
    if (-not $loggedIn) {
        Write-Log 'nobody logged in, skipping the startup check'
        return $true
    }
    $deadline = (Get-Date).AddSeconds(60)
    while ((Get-Date) -lt $deadline) {
        Start-Sleep -Seconds 3
        $s = Get-SunshineStatus
        if ($s -and [int64]$s.build -eq $build -and $s.age -lt 15) { return $true }
    }
    return $false
}

function Install-Package([string]$zipPath, [int64]$build) {
    $stage = Join-Path $StateDir 'stage'
    if (Test-Path $stage) { Remove-Item -Recurse -Force $stage }
    # Not Expand-Archive: a PowerShell 7 module path inherited from the parent breaks it
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    [IO.Compression.ZipFile]::ExtractToDirectory($zipPath, $stage)
    if (-not (Test-Path (Join-Path $stage 'sunshine.exe'))) { throw 'sunshine.exe is not in the package' }

    $previousBuild = Get-InstalledBuild
    $backup = Join-Path $StateDir 'previous'
    Write-Log "installing build $build over $previousBuild"

    Stop-Sunshine
    Invoke-Robocopy $InstallDir $backup @('/MIR', '/XD', $ConfigDir)
    Invoke-Robocopy $stage $InstallDir @('/E', '/XD', (Join-Path $stage 'config'))
    Set-Content -Path $BuildFile -Value $build
    Start-Sunshine

    if (Test-Healthy $build) {
        Write-Log "build $build is running"
        # Keep the scheduled task's copy of this script current
        $newUpdater = Join-Path $InstallDir 'fixed\updater.ps1'
        if (Test-Path $newUpdater) { Copy-Item $newUpdater (Join-Path $StateDir 'updater.ps1') -Force }
        Remove-Item -Recurse -Force $stage -ErrorAction SilentlyContinue
        return $true
    }

    Write-Log "build $build didn't come up within 60 s, putting build $previousBuild back"
    Stop-Sunshine
    Invoke-Robocopy $backup $InstallDir @('/E', '/XD', (Join-Path $backup 'config'))
    Set-Content -Path $BuildFile -Value $previousBuild
    # Don't try this build again
    Set-Content -Path (Join-Path $StateDir 'bad-build.txt') -Value $build
    Start-Sunshine
    return $false
}

function Get-Package($manifest) {
    $asset = $manifest.windows.x64
    $zipPath = Join-Path $StateDir "sunshine-fixed-$($manifest.build).zip"
    Invoke-WebRequest -Uri $asset.url -OutFile $zipPath -UseBasicParsing
    $hash = (Get-FileHash $zipPath -Algorithm SHA256).Hash.ToLower()
    if ($hash -ne $asset.sha256 -or (Get-Item $zipPath).Length -ne [int64]$asset.size) {
        Remove-Item $zipPath -Force
        throw "download of build $($manifest.build) doesn't match latest.json"
    }
    return $zipPath
}

function Get-Manifest {
    return Invoke-RestMethod -Uri "https://github.com/$Repo/releases/latest/download/latest.json" -UseBasicParsing
}

try {
    if ($Install) {
        $admin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
        if (-not $admin) { throw 'Run -Install from an elevated PowerShell' }

        Copy-Item $PSCommandPath (Join-Path $StateDir 'updater.ps1') -Force
        $action = New-ScheduledTaskAction -Execute 'powershell.exe' `
            -Argument "-NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden -File `"$StateDir\updater.ps1`""
        $triggers = @(
            (New-ScheduledTaskTrigger -AtStartup),
            (New-ScheduledTaskTrigger -Once -At (Get-Date).AddMinutes(1) -RepetitionInterval (New-TimeSpan -Minutes 10))
        )
        $settings = New-ScheduledTaskSettingsSet -StartWhenAvailable -MultipleInstances IgnoreNew -ExecutionTimeLimit (New-TimeSpan -Minutes 15)
        Register-ScheduledTask -TaskName $TaskName -Action $action -Trigger $triggers -Settings $settings `
            -User 'SYSTEM' -RunLevel Highest -Force | Out-Null
        Write-Log "registered scheduled task $TaskName"

        if ($Zip) {
            $zipPath = (Resolve-Path $Zip).Path
            $build = [int64]((Get-Content (Join-Path (Split-Path $zipPath) 'latest.json') -Raw | ConvertFrom-Json).build)
        } else {
            $manifest = Get-Manifest
            $zipPath = Get-Package $manifest
            $build = [int64]$manifest.build
        }
        if (-not (Install-Package $zipPath $build)) { exit 1 }
        exit 0
    }

    $status = Get-SunshineStatus
    $svc = Get-Service $ServiceName -ErrorAction SilentlyContinue
    $staleFlag = Join-Path $StateDir 'stale.txt'
    if ($svc -and $svc.Status -eq 'Running' -and $status -and $status.age -gt 120) {
        if (-not (Test-Path $staleFlag)) {
            Write-Log "Sunshine heartbeat is $($status.age) s old while the service is running: Sunshine (pid $($status.pid)) may be hung"
            Set-Content $staleFlag $status.unix_time
        }
    } elseif (Test-Path $staleFlag) {
        Write-Log 'Sunshine heartbeat is back'
        Remove-Item $staleFlag
    }

    $current = Get-InstalledBuild
    $manifest = Get-Manifest
    $latest = [int64]$manifest.build
    $bad = if (Test-Path (Join-Path $StateDir 'bad-build.txt')) { [int64](Get-Content (Join-Path $StateDir 'bad-build.txt') -Raw).Trim() } else { 0 }
    if (($latest -le $current -or $latest -eq $bad) -and -not $Force) { exit 0 }

    if ($status -and $status.age -lt 30 -and [int]$status.active_sessions -gt 0) {
        $waitFlag = Join-Path $StateDir 'waiting.txt'
        if (-not (Test-Path $waitFlag) -or (Get-Content $waitFlag -Raw).Trim() -ne "$latest") {
            Write-Log "build $latest is available; waiting for the stream to end"
            Set-Content $waitFlag $latest
        }
        exit 0
    }

    Write-Log "updating from build $current to ${latest}: $($manifest.notes)"
    $zipPath = Get-Package $manifest
    $ok = Install-Package $zipPath $latest
    Remove-Item $zipPath -Force -ErrorAction SilentlyContinue
    if (-not $ok) { exit 1 }
} catch {
    Write-Log "error: $_"
    exit 1
}
