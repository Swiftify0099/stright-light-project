# MSCB Smart Pole System R1 - Host Test Build Script
# Usage: cd MSCB_SmartPole_System_R1 && .\Tests\build_and_test.ps1
# Compiles and runs both R3.2.2 and R4 (6-node mesh) test suites on Windows with MinGW g++

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot

Set-Location $root

# ─────────────────────────────────────────────────
# Shared source list (Gateway + FieldPole + Shared)
# ─────────────────────────────────────────────────
$commonSources = @(
    "Gateway_ESP32S3/GwTelegramBot.cpp",
    "Gateway_ESP32S3/GwMeshCoordinator.cpp",
    "Gateway_ESP32S3/GwNodeRegistry.cpp",
    "Gateway_ESP32S3/GwHeartbeatMonitor.cpp",
    "Gateway_ESP32S3/GwRadioDriver.cpp",
    "Gateway_ESP32S3/GwWiFiManager.cpp",
    "Gateway_ESP32S3/GwScheduleManager.cpp",
    "Gateway_ESP32S3/GwFirmwareManager.cpp",
    "Gateway_ESP32S3/GwNetworkQueue.cpp",
    "Gateway_ESP32S3/GwAuditLog.cpp",
    "Gateway_ESP32S3/GwCommandTargetResolver.cpp",
    "Gateway_ESP32S3/GwCommandEngine.cpp",
    "Gateway_ESP32S3/GwTgParser.cpp",
    "Gateway_ESP32S3/GwTgMenuBuilder.cpp",
    "Gateway_ESP32S3/GwTgOutbox.cpp",
    "Gateway_ESP32S3/GwTgScreens.cpp",
    "FieldPole_ESP32/PoleRegistrationClient.cpp",
    "FieldPole_ESP32/PoleActuators.cpp",
    "FieldPole_ESP32/PoleMeshRouter.cpp",
    "FieldPole_ESP32/PoleRadioDriver.cpp",
    "FieldPole_ESP32/PoleHeartbeatSender.cpp",
    "FieldPole_ESP32/PoleFeederManager.cpp",
    "FieldPole_ESP32/PoleMetrology.cpp",
    "FieldPole_ESP32/PoleStorageManager.cpp",
    "FieldPole_ESP32/PoleTimeManager.cpp",
    "FieldPole_ESP32/PoleFirmwareManager.cpp",
    "MSCBShared/CommandSecurity.cpp",
    "MSCBShared/ReplayProtection.cpp"
)

$includes = @("-I.", "-ITests", "-IGateway_ESP32S3", "-IFieldPole_ESP32", "-IMSCBShared")
$cxxFlags = @("-std=c++14", "-w")

# ─────────────────────────────────────────────────
# Test suite definitions: (label, test-cpp, exe)
# ─────────────────────────────────────────────────
$tempBinDir = Join-Path $env:TEMP ("mscb_suite_" + $PID)
New-Item -ItemType Directory -Path $tempBinDir -Force | Out-Null

$testSuites = @(
    @{ Label = "R3.2.2 — Registration & Telegram Verification";
       Source = "Tests/test_r3_2_2_registration_telegram.cpp";
       Output = (Join-Path $tempBinDir "test_r3.exe") },
    @{ Label = "R4 — 6-Node Mesh, Sub-Gateways, Anti-Dup & Telegram Control";
       Source = "Tests/test_r4_6node_mesh_telegram.cpp";
       Output = (Join-Path $tempBinDir "test_r4.exe") }
)

$totalPassed = 0
$totalFailed = 0
$anyBuildFailed = $false

foreach ($suite in $testSuites) {
    Remove-Item $tempBinDir -Recurse -Force -ErrorAction SilentlyContinue
Write-Host ""
    Write-Host "══════════════════════════════════════════════════════" -ForegroundColor Cyan
    Write-Host "  BUILD: $($suite.Label)" -ForegroundColor Cyan
    Write-Host "══════════════════════════════════════════════════════" -ForegroundColor Cyan

    $sources = @($suite.Source) + $commonSources

    $buildOut = & g++ @cxxFlags @includes @sources -o $suite.Output 2>&1
    if ($LASTEXITCODE -ne 0) {
        Write-Host "BUILD FAILED for $($suite.Label):" -ForegroundColor Red
        $buildOut | Write-Host
        $anyBuildFailed = $true
        continue
    }
    Write-Host "Build OK. Running..." -ForegroundColor Green

    $runOut = & "$($suite.Output)" 2>&1
    $runOut | Write-Host

    # Parse PASSED / FAILED counts from summary line
    $summary = $runOut | Where-Object { $_ -match '(\d+) PASSED.*?(\d+) FAILED' } | Select-Object -Last 1
    if ($summary -match '(\d+) PASSED.*?(\d+) FAILED') {
        $p = [int]$Matches[1]; $f = [int]$Matches[2]
        $totalPassed += $p; $totalFailed += $f
    }
}

Remove-Item $tempBinDir -Recurse -Force -ErrorAction SilentlyContinue
Write-Host ""
Write-Host "══════════════════════════════════════════════════════" -ForegroundColor $(if ($totalFailed -eq 0 -and -not $anyBuildFailed) { 'Green' } else { 'Red' })
Write-Host "  ALL SUITES COMPLETE: $totalPassed PASSED, $totalFailed FAILED" -ForegroundColor $(if ($totalFailed -eq 0 -and -not $anyBuildFailed) { 'Green' } else { 'Red' })
Write-Host "══════════════════════════════════════════════════════"

if ($anyBuildFailed -or $totalFailed -gt 0) { exit 1 } else { exit 0 }
