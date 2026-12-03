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

$INCLUDES = @("-I.", "-ITests", "-IGateway_ESP32S3", "-IFieldPole_ESP32", "-IMSCBShared")

$tests = Get-ChildItem "Tests\*.cpp" | Sort-Object Name
$pass = 0; $fail = 0; $results = @()

$tempObjDir = Join-Path $env:TEMP ("mscb_test_objs_" + $PID)
New-Item -ItemType Directory -Path $tempObjDir -Force | Out-Null
$tempMockWithSerial = Join-Path $tempObjDir "mock_globals_serial.cpp"
$tempMockNoSerial   = Join-Path $tempObjDir "mock_globals_noserial.cpp"
@'
#define ARDUINO_MOCK_IMPLEMENTATION
#include "ArduinoMock.h"
MockSerial Serial;
'@ | Set-Content -Path $tempMockWithSerial -Encoding ASCII
@'
#define ARDUINO_MOCK_IMPLEMENTATION
#include "ArduinoMock.h"
'@ | Set-Content -Path $tempMockNoSerial -Encoding ASCII

$sharedObjs = @()
$mockWithSerialObj = Join-Path $tempObjDir "mock_globals_serial.o"
$mockNoSerialObj   = Join-Path $tempObjDir "mock_globals_noserial.o"
$replayObj         = $null

try {
    foreach ($s in $SHARED_SOURCES) {
        $obj = Join-Path $tempObjDir (([IO.Path]::GetFileNameWithoutExtension($s)) + ".o")
        & g++ -std=c++14 -w -c @INCLUDES $s -o $obj 2>$null
        if ($LASTEXITCODE -eq 0) {
            $sharedObjs += $obj
            if ($s -eq "MSCBShared/ReplayProtection.cpp") { $replayObj = $obj }
        } else {
            Write-Host "SHARED BUILD FAILED: $s" -ForegroundColor Red
            $fail++
        }
    }
    & g++ -std=c++14 -w -c @INCLUDES $tempMockWithSerial -o $mockWithSerialObj 2>$null
    & g++ -std=c++14 -w -c @INCLUDES $tempMockNoSerial   -o $mockNoSerialObj   2>$null

    foreach ($t in $tests) {
        $name = $t.BaseName
        $exe  = Join-Path $tempObjDir "$name.exe"
        $raw = Get-Content $t.FullName -Raw

        $usesShared  = ($raw -match 'Gw[A-Z]\w+\.h|Pole[A-Z]\w+\.h')
        $usesReplay  = ($raw -match 'ReplayProtection\.h')
        $usesMock    = ($raw -match 'ArduinoMock\.h|<Arduino\.h>')
        $hasMockImpl = ($raw -match 'define\s+ARDUINO_MOCK_IMPLEMENTATION')
        $hasSerial   = ($raw -match 'MockSerial\s+Serial\s*;')

        $extraObjs = @()
        if ($usesShared) {
            $extraObjs += $sharedObjs
            if (-not $hasMockImpl) {
                $extraObjs += $(if ($hasSerial) { $mockNoSerialObj } else { $mockWithSerialObj })
            }
        } elseif ($usesReplay -and $replayObj) {
            $extraObjs += $replayObj
            if (-not $hasMockImpl) {
                $extraObjs += $(if ($hasSerial) { $mockNoSerialObj } else { $mockWithSerialObj })
            }
        } elseif ($usesMock -and -not $hasMockImpl) {
            $extraObjs += $(if ($hasSerial) { $mockNoSerialObj } else { $mockWithSerialObj })
        }

        # Build (all temporary .o/.exe outputs isolated in $env:TEMP)
        $buildArgs = @("-std=c++14", "-w") + $INCLUDES + @($t.FullName) + $extraObjs + @("-o", $exe)
        $buildOut = & g++ @buildArgs 2>&1
        $buildOk = ($LASTEXITCODE -eq 0)

        if (-not $buildOk) {
            $results += [PSCustomObject]@{ Test=$name; Build="FAIL"; Run="N/A"; Summary="BUILD FAILED" }
            $fail++
            continue
        }

        # Run
        $output = & $exe 2>&1
        $runOk  = ($LASTEXITCODE -eq 0)
        $summary = $output | Select-String "PASSED|FAILED|COMPLETE" | Select-Object -Last 1
        if ($summary) { $summary = $summary.Line.Trim() } else { $summary = if ($runOk) {"OK"} else {"RUNTIME ERROR"} }

        if ($runOk) {
            $pass++
        } else {
            $fail++
        }
        $results += [PSCustomObject]@{ Test=$name; Build="OK"; Run=if($runOk){"PASS"}else{"FAIL"}; Summary=$summary }
    }
} finally {
    Remove-Item $tempObjDir -Recurse -Force -ErrorAction SilentlyContinue
}

Write-Host ""
Write-Host "============================================================"
Write-Host " ALL TESTS SUMMARY"
Write-Host "============================================================"
$results | Format-Table -AutoSize
Write-Host "TOTAL: $pass PASS, $fail FAIL out of $($tests.Count) test files"
if ($fail -gt 0) { exit 1 } else { exit 0 }
