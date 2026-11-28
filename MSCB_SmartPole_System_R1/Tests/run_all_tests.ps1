# run_all_tests.ps1 — Build and run every test file in Tests/
# Usage: cd MSCB_SmartPole_System_R1 && .\Tests\run_all_tests.ps1

$root = Split-Path -Parent $PSScriptRoot
Set-Location $root

$SHARED_SOURCES = @(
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

$INCLUDES = @("-I.", "-ITests", "-IGateway_ESP32S3", "-IFieldPole_ESP32", "-IMSCBShared")

$tests = Get-ChildItem "Tests\*.cpp" | Sort-Object Name
$pass = 0; $fail = 0; $results = @()

foreach ($t in $tests) {
    $name = $t.BaseName
    $exe  = "Tests\$name.exe"
    $errFile = "Tests\${name}_err.txt"

    # Build
    $buildArgs = @("-std=c++14") + $INCLUDES + @($t.FullName) + $SHARED_SOURCES + @("-o", $exe)
    & g++ @buildArgs 2>$errFile
    $buildOk = ($LASTEXITCODE -eq 0)

    if (-not $buildOk) {
        $results += [PSCustomObject]@{ Test=$name; Build="FAIL"; Run="N/A"; Summary="BUILD FAILED" }
        $fail++
        continue
    }

    # Run
    $output = & ".\$exe" 2>&1
    $runOk  = ($LASTEXITCODE -eq 0)
    $summary = $output | Select-String "PASSED|FAILED|COMPLETE" | Select-Object -Last 1
    if ($summary) { $summary = $summary.Line.Trim() } else { $summary = if ($runOk) {"OK"} else {"RUNTIME ERROR"} }

    if ($runOk) { $pass++ } else { $fail++ }
    $results += [PSCustomObject]@{ Test=$name; Build="OK"; Run=if($runOk){"PASS"}else{"FAIL"}; Summary=$summary }
}

Write-Host ""
Write-Host "============================================================"
Write-Host " ALL TESTS SUMMARY"
Write-Host "============================================================"
$results | Format-Table -AutoSize
Write-Host "TOTAL: $pass PASS, $fail FAIL out of $($tests.Count) test files"
