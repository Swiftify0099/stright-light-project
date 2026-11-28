# MSCB Smart Pole System R1 - Host Test Build Script
# Usage: cd MSCB_SmartPole_System_R1 && .\Tests\build_and_test.ps1
# Compiles test_r3_2_2_registration_telegram.cpp on Windows with MinGW g++

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot

Set-Location $root

$sources = @(
    "Tests/test_r3_2_2_registration_telegram.cpp",
    "Gateway_ESP32S3/GwTelegramBot.cpp",
    "Gateway_ESP32S3/GwMeshCoordinator.cpp",
    "Gateway_ESP32S3/GwNodeRegistry.cpp",
    "Gateway_ESP32S3/GwHeartbeatMonitor.cpp",
    "Gateway_ESP32S3/GwRadioDriver.cpp",
    "Gateway_ESP32S3/GwWiFiManager.cpp",
    "Gateway_ESP32S3/GwScheduleManager.cpp",
    "Gateway_ESP32S3/GwFirmwareManager.cpp",
    "Gateway_ESP32S3/GwNetworkQueue.cpp",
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

$output = "Tests/test_r3.exe"

Write-Host "Building $output ..." -ForegroundColor Cyan
$result = & g++ -std=c++14 -I. -ITests -IGateway_ESP32S3 -IFieldPole_ESP32 -IMSCBShared @sources -o $output 2>&1
if ($LASTEXITCODE -ne 0) {
    Write-Host "BUILD FAILED:" -ForegroundColor Red
    $result | Write-Host
    exit 1
}
Write-Host "Build OK. Running tests..." -ForegroundColor Green
& ".\$output"
exit $LASTEXITCODE
