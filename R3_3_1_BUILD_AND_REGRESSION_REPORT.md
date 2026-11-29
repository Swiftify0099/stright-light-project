# MSCB SMART POLE R3.3.1 — BUILD & REGRESSION VERIFICATION REPORT

**Branch:** `r3.3.1-pole-discovery-reenrollment-fix` (based on `dbf37c5e264fba3af0012aced3a2c67745e244b0`)  
**Scope Disclaimer:** Host C++ simulation suites exercise real firmware C++ state machines using host-side SPI/NVS/Telegram mocks (`Tests/ArduinoMock.h`). Real SPI SX1278 silicon timing, 433.920 MHz RF link propagation, live Wi-Fi hotspot, and live Telegram Bot polling were **not** executed against physical boards in this session and remain listed in `R3_3_1_HARDWARE_VALIDATION_CHECKLIST.md`.

---

## 1. Key Provisioning & Shared Library Sync Check

- `powershell -ExecutionPolicy Bypass -File .\MSCB_SmartPole_System_R1\scripts\install-mscbshared.ps1` → **`SUCCESS` (`9/9` files synced)** to `C:\Users\panka\Documents\Arduino\libraries\MSCBShared`.
- `python .\MSCB_SmartPole_System_R1\scripts\verify-keys.py` → **`EXIT=0` (`[SUCCESS] Provisioning validated: Gateway and Field Pole keys MATCH perfectly!`)**
  - `Gateway Key Fingerprint   : FP-9E41 (Key Epoch: 1)`
  - `Field Pole Key Fingerprint: FP-9E41 (Key Epoch: 1)`
  - Both local `GwSecrets.h` and `PoleSecrets.h` are gitignored and do not reuse the `.example` key.

---

## 2. Production Arduino Firmware Builds (`arduino-cli`, ESP32 Core)

Both authoritative firmware targets were re-compiled *after* all final source edits:

| Firmware Target | Authoritative Sketch & FQBN | Exit Code | Program Flash Used | Global RAM Used |
|---|---|---:|---|---|
| **Field Pole (Classic ESP32-WROOM-32)** | `MSCB_SmartPole_System_R1/FieldPole_ESP32` (`esp32:esp32:esp32:FlashSize=4M,PartitionScheme=default`) | **`0`** | **432,177 bytes (32%)** / 1,310,720 B max | **32,784 bytes (10%)** / 327,680 B max |
| **Gateway (DOIT ESP32-S3-WROOM N16R8)** | `MSCB_SmartPole_System_R1/Gateway_ESP32S3` (`esp32:esp32:esp32s3:CDCOnBoot=default,FlashSize=16M,PSRAM=opi,PartitionScheme=app3M_fat9M_16MB`) | **`0`** | **1,271,332 bytes (40%)** / 3,145,728 B max | **143,612 bytes (43%)** / 327,680 B max |

---

## 3. Host C++ Regression & R3.3.1 Lifecycle Suite Results

All host binaries compiled with `g++ -std=c++14` against the repaired `FieldPole_ESP32/*.cpp`, `Gateway_ESP32S3/*.cpp`, and `MSCBShared/*.cpp` sources:

| Suite (`MSCB_SmartPole_System_R1/Tests/`) | Build Flags / Profile | Result | Exit Code | Notes |
|---|---|---|---:|---|
| `test_r3_3_1_lifecycle.cpp` | Standard production lock | **52 PASSED, 0 FAILED** | **`0`** | Fresh boot, missing/wrong keys, epoch mismatch, SX1278 `0x12` fault/recovery, busy-loop regression (0 TX/1000 loops), RF params, direct/multi-hop JOIN, duplicate JOIN, `PENDING_APPROVAL`, NVS reboot retention, `/reg_gps`, `APPROVED_WAITING_ACK`→first HB→`ACTIVE`, bounded retry, temp remove + child migration, permanent revoke + signed `REVOKE_ACK` vs offline `UNREACHABLE`, reboot `REVOKED_LOCKED`, two-step restore, expired/wrong-nonce/replay guards, multi-hop re-enrolment & reuse ID |
| `test_r3_2_2_production_lock.cpp` | Production lock enforced | **22 PASSED, 0 FAILED** | **`0`** | Verifies relays remain strictly locked OFF in default production config |
| `test_r3_2_2_registration_telegram.cpp` | Host simulation | **96 PASSED, 0 FAILED** | **`0`** | Registration retry/backoff, Telegram menus (`<= 6` buttons), multi-admin/reconciliation, feeder ACK flows |
| `test_r3_3_functional_repairs.cpp` | Host simulation | **49 PASSED, 0 FAILED** | **`0`** | Unsigned `REVOKE_ACK` rejection, signed `REVOKE_ACK` cleanup, R3.3 regression matrix |
| `test_r3_real_hardware_functional_repair.cpp` | LVDC Bench flags (`-DMSCB_COMMISSIONING_LVDC_PROFILE=1 -DMSCB_BENCH_TEST_PROFILE_ENABLED=1`) | **279 PASSED, 0 FAILED** | **`0`** | Full A–AD suite including low-voltage bench relay actuation (`W.7`) |
| `test_r3_real_hardware_functional_repair.cpp` | Default Production Lock (`MSCB_RELAYS_LOCKED_DISABLED=1`) | **278 PASSED, 1 FAILED** | **`1`** | `W.7 Test relay energized in authorized low-voltage bench mode` fails as expected when production lock (`MSCB_RELAYS_LOCKED_DISABLED=1`) blocks relay energization; all 278 other assertions pass |

---

## 4. What Still Requires Physical Bench Verification

Host simulation mocks SPI register reads, NVS storage, and HTTPS Telegram delivery. Before field deployment, complete every checkbox in [`R3_3_1_HARDWARE_VALIDATION_CHECKLIST.md`](file:///c:/Users/panka/OneDrive/Desktop/PS/R3_3_1_HARDWARE_VALIDATION_CHECKLIST.md) on actual ESP32-S3 + SX1278 and ESP32-WROOM-32 + SX1278 hardware (disconnected-radio `RADIO_FAULT`, live 433.920 MHz RF handshake, Telegram approval wizard, temp remove, permanent revoke, restore, and power-cycle NVS persistence).
