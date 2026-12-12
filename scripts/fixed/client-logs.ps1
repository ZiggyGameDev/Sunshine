# moonlight-fixed: read the logs moonlight-fixed clients send to this host.
#
#   client-logs.ps1               # list recent client logs
#   client-logs.ps1 -Tail 200     # last 200 lines of the newest one
#   client-logs.ps1 -Follow       # follow the newest one live
#   client-logs.ps1 -Client Dani-Laptop -Follow
#   client-logs.ps1 -Sunshine     # Sunshine's own log instead (same -Tail/-Follow)
param(
    [string]$Client,
    [int]$Tail = 0,
    [switch]$Follow,
    [switch]$Sunshine,
    [string]$ConfigDir = 'C:\Program Files\Sunshine\config'
)
if ($Sunshine) {
    $file = Get-Item (Join-Path $ConfigDir 'sunshine.log')
} else {
    $root = Join-Path $ConfigDir 'client_logs'
    if (-not (Test-Path $root)) { Write-Host "No client logs yet in $root"; exit }
    $logs = Get-ChildItem $root -Recurse -File -Filter *.log |
        Where-Object { -not $Client -or $_.Directory.Name -like "*$Client*" } |
        Sort-Object LastWriteTime -Descending
    if (-not $logs) { Write-Host 'No matching client logs'; exit }
    if ($Tail -eq 0 -and -not $Follow) {
        $logs | Select-Object -First 20 @{n='Client';e={$_.Directory.Name}}, Name, @{n='KB';e={[int]($_.Length/1KB)}}, LastWriteTime | Format-Table -AutoSize
        exit
    }
    $file = $logs[0]
}
Write-Host "== $($file.FullName)" -ForegroundColor Cyan
$n = if ($Tail -gt 0) { $Tail } else { 50 }
if ($Follow) { Get-Content $file.FullName -Tail $n -Wait } else { Get-Content $file.FullName -Tail $n }
