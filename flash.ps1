# RLCD_CLOCK 增量编译 + 烧录（COM38, ESP32-S3, 16MB）
$ErrorActionPreference = "Stop"
. "$PSScriptRoot\..\..\esp_env.ps1"

$projectDir = "$PSScriptRoot\RLCD_CLOCK"
$buildDir = "$projectDir\build"
$python = $env:IDF_PYTHON_ENV_PATH + "\Scripts\python.exe"
$idf = "$env:IDF_PATH\tools\idf.py"

# Build if no build dir or --build-only not passed
if (-not (Test-Path $buildDir)) {
    Write-Host "=== First build (full) ===" -ForegroundColor Cyan
    & $python $idf -C $projectDir -B $buildDir build
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
}

Write-Host "=== Incremental build + flash (COM38) ===" -ForegroundColor Cyan
& $python $idf -C $projectDir -B $buildDir -p COM38 -b 921600 build flash
if ($LASTEXITCODE -ne 0) {
    Write-Host "Build/flash failed, retrying with full clean..." -ForegroundColor Yellow
    & $python $idf -C $projectDir -B $buildDir -p COM38 -b 921600 fullclean build flash
}
