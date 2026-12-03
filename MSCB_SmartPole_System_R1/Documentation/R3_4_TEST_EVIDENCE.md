# MSCB Smart Pole R3.4 — Verified Test & Build Evidence

All results below were directly executed and observed after the final source code, script, and build edits on branch `r3.4-complete-system-functional-repair`.

> [!NOTE]
> Native C++ test suites run against host mock hardware (`ArduinoMock.h`, simulated LoRa wire frames, and mock Telegram HTTP transport) via MinGW `g++`. `arduino-cli` compiles verify real ESP32 (`xtensa-esp32`) and ESP32-S3 (`xtensa-esp32s3`) toolchains, memory footprints, and `static_assert` pin guards. Live RF airtime, ADS131M08 SPI ADC sampling, and live `api.telegram.org` HTTPS transport were **not** executed on physical hardware during this session.

---

## 1. Shared Library Synchronization & Key Provisioning Integrity

### `MSCB_SmartPole_System_R1\scripts\install-mscbshared.ps1`
- **Status**: `EXIT 0`
- **Observed Result**: `Files Installed (9/9): library.properties, BuildConfig.h, CommandSecurity.h, CommandSecurity.cpp, NetworkTypes.h, Protocol.h, ReplayProtection.h, ReplayProtection.cpp, StorageTypes.h` -> `c:\Users\panka\Documents\Arduino\libraries\MSCBShared`.

### `python MSCB_SmartPole_System_R1/scripts/verify-keys.py`
- **Status**: `EXIT 0`
- **Observed Result**:
  - `Gateway Source   : GwSecrets.h`
  - `Field Pole Source: PoleSecrets.h`
  - `Gateway Key Fingerprint   : FP-9E41 (Key Epoch: 1)`
  - `Field Pole Key Fingerprint: FP-9E41 (Key Epoch: 1)`
  - `[SUCCESS] Provisioning validated: Gateway and Field Pole keys MATCH perfectly! No raw key bytes were printed or logged.`

---

## 2. Official ESP32 / ESP32-S3 Toolchain Compilations (`arduino-cli 1.6.0`, `esp32:esp32 4.0.0`)

| Target Sketch | FQBN | Program Flash Used | Global RAM Used | Result |
| :--- | :--- | :--- | :--- | :--- |
| **Gateway** (`Gateway_ESP32S3.ino`, `--clean`) | `esp32:esp32:esp32s3:PSRAM=opi,FlashSize=16M` | `1,307,148 bytes` (`99%` of `1,310,720` B max; `3,572` B headroom) | `172,780 bytes` (`52%` of `327,680` B max; `154,900` B local headroom) | **PASS (Exit 0)** |
| **Field Pole** (`FieldPole_ESP32.ino`) | `esp32:esp32:esp32` | `448,657 bytes` (`34%` of `1,310,720` B max) | `33,688 bytes` (`10%` of `327,680` B max; `293,992` B local headroom) | **PASS (Exit 0)** |

---

## 3. Integrated Verification Script (`build_and_test.ps1`)

Executed `powershell -ExecutionPolicy Bypass -File "MSCB_SmartPole_System_R1\Tests\build_and_test.ps1"`:
- **R3.2.2 — Registration & Telegram Verification** (`test_r3_2_2_registration_telegram.cpp`): **Build OK -> PASS** (`112 PASSED, 0 FAILED`)
- **R4 — 6-Node Mesh, Sub-Gateways, Anti-Dup & Telegram Control** (`test_r4_6node_mesh_telegram.cpp`): **Build OK -> `R4 SUMMARY: 123 PASSED, 0 FAILED`**
- **Combined Summary**: **`ALL SUITES COMPLETE: 235 PASSED, 0 FAILED` (Exit 0)**

---

## 4. Full Host Native Suite (`run_all_tests.ps1` — 36 / 36 PASS)

Executed `powershell -ExecutionPolicy Bypass -File "MSCB_SmartPole_System_R1\Tests\run_all_tests.ps1"` -> **`TOTAL: 36 PASS, 0 FAIL out of 36 test files` (Exit 0)**:

| # | Test File | Build | Run | Observed Summary Line |
| :---: | :--- | :---: | :---: | :--- |
| 1 | `test_fifth_pass_50node_traffic` | OK | PASS | `[RECONCILIATION]: 1.280 ms is the RF active listening time...` |
| 2 | `test_fifth_pass_ct_burden_clamp` | OK | PASS | `AFE design and CT BOM remain unapproved until a complete...` |
| 3 | `test_fifth_pass_zmpt101b` | OK | PASS | `- DO NOT claim Class 1.0 before complete physical system mul...` |
| 4 | `test_prompt15_feeder_control` | OK | PASS | `OVERALL STATUS     : ALL TESTS PASSED [100%]` |
| 5 | `test_r1_heartbeat_and_actuators` | OK | PASS | `TEST SUITE 3 SUMMARY: 22 PASSED, 0 FAILED` |
| 6 | `test_r1_metrology_no_fake_data` | OK | PASS | `TEST SUITE 4 SUMMARY: 25 PASSED, 0 FAILED` |
| 7 | `test_r1_protocol_and_mesh` | OK | PASS | `TEST SUITE 1 SUMMARY: 18 PASSED, 0 FAILED` |
| 8 | `test_r1_registration_and_revocation` | OK | PASS | `TEST SUITE 2 SUMMARY: 23 PASSED, 0 FAILED` |
| 9 | `test_r1_security_wifi_ota` | OK | PASS | `TEST SUITE 5 SUMMARY: 25 PASSED, 0 FAILED` |
| 10 | `test_r2_pole_pin_revocation_repair` | OK | PASS | `TEST RESULTS: 49 PASSED, 0 FAILED` |
| 11 | `test_r2_telegram_menu_feeder_flow` | OK | PASS | `STATUS    : ALL 27 TEST SUITES PASSED! [100% SUCCESS]` |
| 12 | `test_r3_2_2_production_lock` | OK | PASS | `PRODUCTION LOCK AUDIT COMPLETE: 22 PASSED, 0 FAILED` |
| 13 | `test_r3_2_2_registration_telegram` | OK | PASS | `R3.2.2 TEST RUN COMPLETE: 112 PASSED, 0 FAILED` |
| 14 | `test_r3_3_1_lifecycle` | OK | PASS | `R3.3.1 LIFECYCLE MATRIX COMPLETE: 53 PASSED, 0 FAILED` |
| 15 | `test_r3_3_3_telegram_button_dispatch` | OK | PASS | `OK` |
| 16 | `test_r3_3_functional_repairs` | OK | PASS | `R3.3 REGRESSION COMPLETE: 49 PASSED, 0 FAILED` |
| 17 | `test_r3_4_button_manifest_acceptance` | OK | PASS | `R3.4 BUTTON MANIFEST SUITE: 18 PASSED, 0 FAILED` |
| 18 | `test_r3_4_command_engine_subtree_e2e` | OK | PASS | `R3.4 COMMAND ENGINE SUITE: 27 PASSED, 0 FAILED` |
| 19 | `test_r3_4_timesync_schedule_failure_recovery` | OK | PASS | `R3.4 TIME SYNC & RECOVERY SUITE: 19 PASSED, 0 FAILED` |
| 20 | `test_r3_4_wire_e2e_pipeline` | OK | PASS | `R3.4 WIRE E2E PIPELINE SUITE: 16 PASSED, 0 FAILED` |
| 21 | `test_r3_real_hardware_functional_repair` | OK | PASS | `TEST RUN COMPLETE: 300 PASSED, 0 FAILED` |
| 22 | `test_r4_6node_mesh_telegram` | OK | PASS | `R4 SUMMARY: 123 PASSED, 0 FAILED` |
| 23 | `test_remediation_pass` | OK | PASS | `Failed : 0` |
| 24 | `test_task1_sx1278_airtime_correction` | OK | PASS | `OK` |
| 25 | `test_task1_zmct103c_metrology` | OK | PASS | `[TEST TASK 1: PASSED ALL CHECKS]` |
| 26 | `test_task2_50node_traffic_model` | OK | PASS | `OK` |
| 27 | `test_task2_lcda05_protection` | OK | PASS | `[TEST TASK 2: PASSED ALL CHECKS]` |
| 28 | `test_task3_afe_protection_redesign` | OK | PASS | `OK` |
| 29 | `test_task3_zmpt101b_metrology` | OK | PASS | `[TEST TASK 3: PASSED ALL CHECKS]` |
| 30 | `test_task4_zmpt101b_frontend` | OK | PASS | `OK` |
| 31 | `test_task5_lora_airtime_mesh` | OK | PASS | `[TEST TASK 5: PASSED ALL CHECKS]` |
| 32 | `test_task6_nonce_crash_safety` | OK | PASS | `Counter overflow strictly failed closed, preventing counter...` |
| 33 | `test_task6_ota_authenticity` | OK | PASS | `[TEST TASK 6: PASSED ALL CHECKS]` |
| 34 | `test_task7_gpio_decoder_safety` | OK | PASS | `OK` |
| 35 | `test_task7_nonce_replay` | OK | PASS | `[TEST TASK 7: PASSED ALL CHECKS]` |
| 36 | `test_task8_gpio_mcb_feedback` | OK | PASS | `[TEST TASK 8: PASSED ALL CHECKS]` |
