<#
.SYNOPSIS
Unified 1-command launcher for CE340 ESP32-S3 testing, Wi-Fi setup, reporting, and flashing.

.EXAMPLE
.\dev.ps1                 # Interactive menu
.\dev.ps1 check           # Run all C/JS/Python host tests + security checks (~4s)
.\dev.ps1 wifi            # Configure upstream STA Wi-Fi on ESP32-S3 over USB (NVS)
.\dev.ps1 report          # Analyze newest danhgia_*.zip in Downloads and open report.html
.\dev.ps1 supp            # Export verified 320x240 failed frames to eval_out\bo_sung_*.zip
.\dev.ps1 log             # Check newest serial log in logs\
.\dev.ps1 build           # Run check + idf.py build
.\dev.ps1 flash -Monitor  # Run check + idf.py build + flash (+ tee monitor to logs\)
#>
param(
    [Parameter(Position = 0)]
    [ValidateSet("", "check", "wifi", "report", "supp", "log", "build", "flash")]
    [string]$Action = "",

    [string[]]$Files = @(),
    [string]$Port = "",
    [string]$Labels = "",
    [switch]$Clear,
    [switch]$Info,
    [switch]$Monitor,
    [switch]$SkipCheck
)

$ErrorActionPreference = "Stop"
$RepoRoot = Split-Path -Parent $MyInvocation.MyCommand.Path

function Find-Tool([string[]]$Candidates, [string]$FallbackName) {
    foreach ($c in $Candidates) {
        if ($c -and (Test-Path $c)) { return $c }
    }
    $cmd = Get-Command $FallbackName -ErrorAction SilentlyContinue
    if ($cmd) { return $cmd.Source }
    return $null
}

$Python = Find-Tool @(
    "C:\Users\Lenovo\AppData\Local\Programs\Python\Python311\python.exe",
    "C:\Espressif\python_env\idf5.3_py3.11_env\Scripts\python.exe"
) "python"

$IdfPython = Find-Tool @(
    "C:\Espressif\python_env\idf5.3_py3.11_env\Scripts\python.exe",
    $Python
) "python"

$Gcc = Find-Tool @(
    "C:\Xilinx\Vitis_HLS\2022.2\tps\mingw\8.3.0\win64.o\nt\bin\gcc.exe"
) "gcc"

$Node = Find-Tool @() "node"
$IdfExport = "C:\Espressif\frameworks\esp-idf-v5.3.5\export.ps1"

function Assert-Exit([string]$Label) {
    if ($LASTEXITCODE -ne 0) {
        throw "FAILED ($LASTEXITCODE): $Label"
    }
}

function Get-LatestDownloadsZips {
    $dl = Join-Path $env:USERPROFILE "Downloads"
    if (-not (Test-Path $dl)) { throw "Khong tim thay thu muc Downloads: $dl" }
    $latest = Get-ChildItem -Path $dl -Filter "danhgia_*.zip" | Sort-Object LastWriteTime -Descending | Select-Object -First 1
    if (-not $latest) { throw "Khong co file danhgia_*.zip nao trong $dl" }
    return @($latest.FullName)
}

function Invoke-Check {
    Write-Host "=== [1/6] JS syntax & eval.js offline suite ===" -ForegroundColor Cyan
    if (-not $Node) { throw "Khong tim thay node trong PATH." }
    & $Node --check (Join-Path $RepoRoot "app\web\eval.js")
    Assert-Exit "node --check app/web/eval.js"
    & $Node (Join-Path $RepoRoot "test_host\test_eval.js")
    Assert-Exit "node test_host/test_eval.js"

    Write-Host "=== [2/6] Host C tests (eval_log, sign_filter, gray_reduce, app_text, web_ui) ===" -ForegroundColor Cyan
    if (-not $Python) { throw "Khong tim thay Python." }
    if (-not $Gcc) { throw "Khong tim thay gcc." }
    & $Python (Join-Path $RepoRoot "test_host\run_c_tests.py") --cc $Gcc
    Assert-Exit "test_host/run_c_tests.py"

    Write-Host "=== [3/6] Python tools self-tests ===" -ForegroundColor Cyan
    & $Python (Join-Path $RepoRoot "tools\analyze_eval_zip.py") --self-test
    Assert-Exit "analyze_eval_zip.py --self-test"
    & $Python (Join-Path $RepoRoot "tools\check_serial_log.py") --self-test
    Assert-Exit "check_serial_log.py --self-test"
    & $Python (Join-Path $RepoRoot "tools\set_wifi.py") --self-test
    Assert-Exit "set_wifi.py --self-test"

    Write-Host "=== [4/6] Security & secret-log static guard ===" -ForegroundColor Cyan
    $srcDirs = @(
        (Join-Path $RepoRoot "app\src"),
        (Join-Path $RepoRoot "components\wifi_link"),
        (Join-Path $RepoRoot "components\web_ui")
    )
    $srcFiles = Get-ChildItem -Path $srcDirs -Include *.c, *.cc -Recurse
    $leakHits = $srcFiles | Select-String -Pattern "ESP_LOG[EWIDV]\s*\(.*APP_AP_PASS"
    if ($leakHits) {
        $leakHits | ForEach-Object { Write-Host $_.Line -ForegroundColor Red }
        throw "Phat hien ESP_LOG chua APP_AP_PASS!"
    }
    $cmdPost = Select-String -Path (Join-Path $RepoRoot "components\web_ui\web_ui.c") -Pattern '\.uri\s*=\s*"/cmd".*HTTP_POST'
    if (-not $cmdPost) { throw "Endpoint /cmd khong dung HTTP_POST!" }
    $wifiPost = Select-String -Path (Join-Path $RepoRoot "app\src\app_io.c") -Pattern '\.uri\s*=\s*"/wifi".*HTTP_POST'
    if (-not $wifiPost) { throw "Endpoint /wifi khong dung HTTP_POST!" }
    Write-Host "Static security checks passed"

    Write-Host "=== [5/6] Model artifact parity (if model_results present) ===" -ForegroundColor Cyan
    $tflite = Join-Path (Split-Path -Parent $RepoRoot) "model_results\model_int8.tflite"
    $header = Join-Path $RepoRoot "app\inc\model_data.h"
    if ((Test-Path $tflite) -and (Test-Path $header)) {
        & $Python -c "import re, pathlib, zlib; b=pathlib.Path(r'$tflite').read_bytes(); h=pathlib.Path(r'$header').read_text('utf-8'); m=re.findall(r'0x[0-9a-fA-F]{2}', h); assert len(m)==len(b), f'len {len(m)}!={len(b)}'; assert bytes(int(x,16) for x in m)==b, 'byte mismatch'; print(f'model_data.h parity OK ({len(b)} B, CRC32={zlib.crc32(b)&0xffffffff:08x})')"
        Assert-Exit "model_data.h parity check"
    } else {
        Write-Host "Bo qua doi chieu model_results (khong thay file ngoai repo)." -ForegroundColor Yellow
    }

    Write-Host "=== [6/6] git diff --check ===" -ForegroundColor Cyan
    Push-Location $RepoRoot
    try {
        git diff --check
        Assert-Exit "git diff --check"
    } finally {
        Pop-Location
    }
    Write-Host "ALL CHECKS PASSED." -ForegroundColor Green
}

function Invoke-Wifi {
    if (-not $IdfPython) { throw "Khong tim thay ESP-IDF Python." }
    $tool = Join-Path $RepoRoot "tools\set_wifi.py"
    $pargs = @($tool)
    if ($Port) { $pargs += @("--port", $Port) }
    if ($Clear) { $pargs += "--clear" }
    elseif ($Info) { $pargs += "--info" }
    & $IdfPython @pargs
    Assert-Exit "tools/set_wifi.py"
}

function Invoke-Report {
    $zips = if ($Files.Count -gt 0) { $Files } else { Get-LatestDownloadsZips }
    $outDir = Join-Path $RepoRoot "eval_out"
    New-Item -ItemType Directory -Force -Path $outDir | Out-Null
    $htmlOut = Join-Path $outDir ("report_" + (Get-Date -Format "yyyyMMdd_HHmmss") + ".html")
    & $Python (Join-Path $RepoRoot "tools\analyze_eval_zip.py") @zips --html $htmlOut --open
    Assert-Exit "analyze_eval_zip.py report"
}

function Invoke-Supp {
    $zips = if ($Files.Count -gt 0) { $Files } else { Get-LatestDownloadsZips }
    $outDir = Join-Path $RepoRoot "eval_out"
    New-Item -ItemType Directory -Force -Path $outDir | Out-Null
    $suppOut = Join-Path $outDir ("bo_sung_" + (Get-Date -Format "yyyyMMdd_HHmm") + ".zip")
    $pargs = @((Join-Path $RepoRoot "tools\analyze_eval_zip.py")) + $zips + @("--export-supp", $suppOut)
    if ($Labels) { $pargs += @("--labels", $Labels) }
    & $Python @pargs
    Assert-Exit "analyze_eval_zip.py --export-supp"
}

function Invoke-Log {
    $logFile = $null
    if ($Files.Count -gt 0) {
        $logFile = $Files[0]
    } else {
        $logDir = Join-Path $RepoRoot "logs"
        if (Test-Path $logDir) {
            $latest = Get-ChildItem -Path $logDir -Include *.txt, *.log -File | Sort-Object LastWriteTime -Descending | Select-Object -First 1
            if ($latest) { $logFile = $latest.FullName }
        }
    }
    if (-not $logFile) { throw "Khong tim thay file log trong logs\. Truyen -Files <duong_dan_log>." }
    & $Python (Join-Path $RepoRoot "tools\check_serial_log.py") $logFile
    Assert-Exit "check_serial_log.py"
}

function Enter-IdfEnv {
    if (-not (Test-Path $IdfExport)) { throw "Khong tim thay ESP-IDF export.ps1 tai $IdfExport" }
    $prev = $ErrorActionPreference
    $ErrorActionPreference = "Continue"
    try {
        . $IdfExport | Out-Null
    } finally {
        $ErrorActionPreference = $prev
    }
}

function Invoke-Build([bool]$DoFlash) {
    if (-not $SkipCheck) { Invoke-Check }
    Enter-IdfEnv
    Push-Location $RepoRoot
    try {
        idf.py build
        Assert-Exit "idf.py build"
        if ($DoFlash) {
            $fargs = @()
            if ($Port) { $fargs += @("-p", $Port) }
            $fargs += "flash"
            idf.py @fargs
            Assert-Exit "idf.py flash"
            if ($Monitor) {
                $logDir = Join-Path $RepoRoot "logs"
                New-Item -ItemType Directory -Force -Path $logDir | Out-Null
                $logOut = Join-Path $logDir ("monitor_" + (Get-Date -Format "yyyyMMdd_HHmmss") + ".txt")
                Write-Host "Dang mo monitor (tu luu log vao $logOut, Ctrl+] de thoat)..." -ForegroundColor Cyan
                $margs = @()
                if ($Port) { $margs += @("-p", $Port) }
                $margs += "monitor"
                idf.py @margs | Tee-Object -FilePath $logOut
            }
        }
    } finally {
        Pop-Location
    }
}

if (-not $Action) {
    Write-Host ""
    Write-Host "=== CE340 ESP32-S3 Dev Tool ===" -ForegroundColor Green
    Write-Host "  1. check   - Chay toan bo host test C/JS/Python + bao mat (~4s)"
    Write-Host "  2. wifi    - Nhap / doi Wi-Fi ngoai (NVS) qua cap USB"
    Write-Host "  3. report  - Phan tich file danhgia_*.zip moi nhat & mo report.html"
    Write-Host "  4. supp    - Xuat anh sai 320x240 thanh bo_sung_*.zip de train bu"
    Write-Host "  5. log     - Soat file log serial moi nhat trong logs\"
    Write-Host "  6. build   - Chay check + idf.py build"
    Write-Host "  7. flash   - Chay check + build + nap mach"
    $choice = Read-Host "Chon so (1-7)"
    $map = @{ "1" = "check"; "2" = "wifi"; "3" = "report"; "4" = "supp"; "5" = "log"; "6" = "build"; "7" = "flash" }
    $Action = $map[$choice]
    if (-not $Action) { Write-Host "Da huy."; exit 0 }
}

switch ($Action) {
    "check"  { Invoke-Check }
    "wifi"   { Invoke-Wifi }
    "report" { Invoke-Report }
    "supp"   { Invoke-Supp }
    "log"    { Invoke-Log }
    "build"  { Invoke-Build -DoFlash:$false }
    "flash"  { Invoke-Build -DoFlash:$true }
}
