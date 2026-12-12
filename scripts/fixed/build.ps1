# moonlight-fixed: build Sunshine for Windows x64 and (with -Publish) release it, so the
# SunshineFixedUpdater task on the host picks it up (scripts/fixed/updater.ps1).
#
#   powershell -ExecutionPolicy Bypass -File scripts\fixed\build.ps1                 # build only
#   powershell -ExecutionPolicy Bypass -File scripts\fixed\build.ps1 -Publish -Notes "what changed"
#
# Output: dist\sunshine-fixed-windows-x64.zip (the install tree, without config\, plus
# fixed\updater.ps1 and fixed-build.txt) and dist\latest.json. Publishing makes GitHub release
# fixed-<build> on ZiggyGameDev/Sunshine with both and updater.ps1.
#
# Needs MSYS2 at C:\msys64 with the UCRT64 packages from .github/workflows/ci-windows.yml
# (plus libtiff, harfbuzz), Node.js, and gh logged in.
param(
    [switch]$Publish,
    [string]$Notes = "",
    [string]$Repo = "ZiggyGameDev/Sunshine"
)
$ErrorActionPreference = 'Stop'
$root = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
Set-Location $root

$build = Get-Date -Format 'yyyyMMddHHmm'
$unixRoot = '/' + $root.Substring(0, 1).ToLower() + ($root.Substring(2) -replace '\\', '/')

Write-Host "Building sunshine-fixed build $build" -ForegroundColor Cyan
$env:MSYSTEM = 'UCRT64'
$env:CHERE_INVOKING = '1'
$env:FIXED_BUILD = $build
# Version = the upstream release this is based on; FIXED_BUILD tells our builds apart
$env:BRANCH = 'master'
$env:BUILD_VERSION = (git describe --tags --abbrev=0).Trim()
$bash = @"
set -e
cd '$unixRoot'
export PATH="`$PATH:/c/Program Files/nodejs"
cmake -B build -G Ninja -S . -DCMAKE_BUILD_TYPE=RelWithDebInfo -DSUNSHINE_ASSETS_DIR=assets -DBUILD_TESTS=OFF -DBUILD_DOCS=OFF \
  -DSUNSHINE_PUBLISHER_NAME=ZiggyGameDev -DSUNSHINE_PUBLISHER_WEBSITE=https://github.com/ZiggyGameDev/Sunshine \
  -DSUNSHINE_PUBLISHER_ISSUE_URL=https://github.com/ZiggyGameDev/Sunshine/issues
ninja -C build
rm -rf dist/stage
cmake --install build --prefix dist/stage --strip
"@
# Through a file: Windows PowerShell mangles quotes in a multi-line native argument
$script = Join-Path $env:TEMP 'sunshine-fixed-build.sh'
[IO.File]::WriteAllText($script, ($bash -replace "`r", ''))
& C:\msys64\usr\bin\bash.exe -l ($script -replace '\\', '/')
if ($LASTEXITCODE -ne 0) { throw "build failed ($LASTEXITCODE)" }
if (-not (Test-Path (Join-Path $root 'dist\stage\sunshine.exe'))) { throw 'build produced no dist\stage\sunshine.exe' }

$dist = Join-Path $root 'dist'
$stage = Join-Path $dist 'stage'
New-Item -ItemType Directory -Force (Join-Path $stage 'fixed') | Out-Null
Copy-Item (Join-Path $PSScriptRoot 'updater.ps1') (Join-Path $stage 'fixed\updater.ps1') -Force
Copy-Item (Join-Path $PSScriptRoot 'client-logs.ps1') (Join-Path $stage 'fixed\client-logs.ps1') -Force
Copy-Item (Join-Path $PSScriptRoot 'incident.py') (Join-Path $stage 'fixed\incident.py') -Force
Set-Content (Join-Path $stage 'fixed-build.txt') $build

$zip = Join-Path $dist 'sunshine-fixed-windows-x64.zip'
if (Test-Path $zip) { Remove-Item $zip }
Compress-Archive -Path "$stage\*" -DestinationPath $zip -CompressionLevel Optimal

$tag = "fixed-$build"
$manifest = [ordered]@{
    build     = [int64]$build
    notes     = $Notes
    published = (Get-Date).ToUniversalTime().ToString('o')
    windows   = [ordered]@{
        x64 = [ordered]@{
            url    = "https://github.com/$Repo/releases/download/$tag/sunshine-fixed-windows-x64.zip"
            sha256 = (Get-FileHash $zip -Algorithm SHA256).Hash.ToLower()
            size   = (Get-Item $zip).Length
        }
    }
}
# No BOM: Qt's JSON parser rejects one, and Windows PowerShell's -Encoding utf8 adds it
[IO.File]::WriteAllText((Join-Path $dist 'latest.json'), ($manifest | ConvertTo-Json -Depth 5))
Copy-Item (Join-Path $PSScriptRoot 'updater.ps1') $dist -Force
Write-Host "Built $zip" -ForegroundColor Green

if ($Publish) {
    $title = "sunshine-fixed build $build"
    $body = if ($Notes) { $Notes } else { $title }
    gh release create $tag -R $Repo --target (git rev-parse HEAD) --title $title --notes $body `
        $zip (Join-Path $dist 'latest.json') (Join-Path $dist 'updater.ps1')
    if ($LASTEXITCODE -ne 0) { throw "gh release create failed" }
    Write-Host "Published $tag" -ForegroundColor Green
}
