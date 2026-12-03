# MSCB Smart Pole R3.4 — Complete Repair & Architecture Fix Report

**Release**: R3.4 (`r3.4-complete-system-functional-repair`)  
**Production Lock Status**: `MSCB_RELAYS_LOCKED_DISABLED == 1` enforced (`BuildConfig.h`)

---

## 1. Summary of Functional Repairs & Modularization

1. **Single Authoritative Command Engine (`RC-01`..`RC-04`, `RC-08`)**:
   - Introduced [GwCommandTypes.h](file:///c:/Users/panka/OneDrive/Desktop/PS/MSCB_SmartPole_System_R1/Gateway_ESP32S3/GwCommandTypes.h), [GwCommandTargetResolver.h/.cpp](file:///c:/Users/panka/OneDrive/Desktop/PS/MSCB_SmartPole_System_R1/Gateway_ESP32S3/GwCommandTargetResolver.cpp), and [GwCommandEngine.h/.cpp](file:///c:/Users/panka/OneDrive/Desktop/PS/MSCB_SmartPole_System_R1/Gateway_ESP32S3/GwCommandEngine.cpp); refactored [GwNetworkQueue.h/.cpp](file:///c:/Users/panka/OneDrive/Desktop/PS/MSCB_SmartPole_System_R1/Gateway_ESP32S3/GwNetworkQueue.cpp) into a delegation facade.
   - Unified all 10 target modes (`SINGLE_POLE_FEEDER`, `SINGLE_POLE_ALL`, `SINGLE_POLE_MASK`, `LOGICAL_FEEDER_ALL_POLES`, `EXPLICIT_POLE_GROUP`, `SUBGW_LOCAL`, `SUBGW_SUBTREE` BFS, `ALL_ACTIVE_POLES`, `EMERGENCY_OFF`).
   - Fixed single/logical feeder `wireGroupMask` (`0x00`), enforced `GW_CMD_ALL_SETTLE_MS` (`6,500 ms`) spacing for `0x00`/`0xF0` multi-feeder frames, restricted automatic retries (`maxRetries = 2`) strictly to `CMD_TARGET_EMERGENCY_OFF`, and added [GwMeshCoordinator::releaseTrackedCommandSeq()](file:///c:/Users/panka/OneDrive/Desktop/PS/MSCB_SmartPole_System_R1/Gateway_ESP32S3/GwMeshCoordinator.cpp#L1834) so pre-empted ON batches immediately release tracked mesh slots.

2. **Telegram Modular Split & ESP32-S3 Flash Compliance (`RC-06`, `RC-10`)**:
   - Split monolithic `GwTelegramBot.cpp` by extracting [GwAuditLog.h/.cpp](file:///c:/Users/panka/OneDrive/Desktop/PS/MSCB_SmartPole_System_R1/Gateway_ESP32S3/GwAuditLog.cpp), [GwTgParser.h/.cpp](file:///c:/Users/panka/OneDrive/Desktop/PS/MSCB_SmartPole_System_R1/Gateway_ESP32S3/GwTgParser.cpp), [GwTgMenuBuilder.h/.cpp](file:///c:/Users/panka/OneDrive/Desktop/PS/MSCB_SmartPole_System_R1/Gateway_ESP32S3/GwTgMenuBuilder.cpp), [GwTgOutbox.cpp](file:///c:/Users/panka/OneDrive/Desktop/PS/MSCB_SmartPole_System_R1/Gateway_ESP32S3/GwTgOutbox.cpp), and [GwTgScreens.cpp](file:///c:/Users/panka/OneDrive/Desktop/PS/MSCB_SmartPole_System_R1/Gateway_ESP32S3/GwTgScreens.cpp).
   - Replaced duplicate command/callback/reply branches in [GwTelegramBot.cpp](file:///c:/Users/panka/OneDrive/Desktop/PS/MSCB_SmartPole_System_R1/Gateway_ESP32S3/GwTelegramBot.cpp) with lookup tables (`kReplyBtns`, `kSlashScreens`, `kExactCbScreens`, `kPagedCb`, `kActionPats`), shared helpers (`appendPagedPoleRowsKb`, `reportInvalidCallbackParams`, `sendWizardInactive`, `cmdPingPole`, `activateWizardForPending`), and delegated `cmdStatus()` -> `showDashboard()`.
   - Paginated `showScheduleFeederSelect()` across two compliant pages (`<= 6` inline buttons per page).
   - Brought `Gateway_ESP32S3.ino` `--clean` compiled flash footprint down to `1,307,148` bytes (`99%` of the `1,310,720`-byte default partition ceiling).

3. **Field Pole Safety, Time Sync & Reboot Telemetry (`RC-05`, `RC-07`, `RC-09`)**:
   - Updated [PoleFeederManager::executeFeederSwitch()](file:///c:/Users/panka/OneDrive/Desktop/PS/MSCB_SmartPole_System_R1/FieldPole_ESP32/PoleFeederManager.cpp#L245-L248) so active emergency stop returns `FEEDER_ACK_REJECTED_FAULT`.
   - Fixed [GwScheduleManager::broadcastMeshTimeSyncWithStatus()](file:///c:/Users/panka/OneDrive/Desktop/PS/MSCB_SmartPole_System_R1/Gateway_ESP32S3/GwScheduleManager.cpp#L179-L183) to update `initialSyncSent = true` and `lastMeshSyncMs = millis()` on successful TX so `service()` does not emit a duplicate immediate sync frame.
   - Added `sanitizeLoadedPoleTelemetry()` in `GwNodeRegistry.cpp` so restored `lastSeenTimestamp` > `nowSec` never underflows to a ~49,710-day stale duration after reboot.

4. **Test Runners, Legacy Archive Protection & Cleanup (`RC-11`, `RC-12`)**:
   - Added 4 R3.4 suites (`80` checks total) to `MSCB_SmartPole_System_R1/Tests/`, synchronized all `36` suites in `run_all_tests.ps1`, and fixed the `$tempBinDir` premature deletion bug in [build_and_test.ps1](file:///c:/Users/panka/OneDrive/Desktop/PS/MSCB_SmartPole_System_R1/Tests/build_and_test.ps1).
   - Untracked `34` cached build files in `MSCB_SmartPole_System_R1/build_gw/`, removed `scratch/test_ads131m08.exe` + exact-duplicate root P2P/R3.2.1 copies, restored/verified `Sender/` (`64` files) & `Resivers/` (`62` files) bit-identical to `65cccfa7`, and updated CI workflows (`r3-4-verification.yml`, `r3-2-2-*.yml`).

---

## 2. Final Verification Results

| Verification Check | Result |
| :--- | :--- |
| `install-mscbshared.ps1` | `9/9` shared files synced |
| `verify-keys.py` | `[SUCCESS]` matching key fingerprint `FP-9E41` (Epoch `1`) |
| `arduino-cli` Gateway (`esp32s3`) | **PASS** — `1,307,148` B flash (`99%`), `172,780` B RAM (`52%`) |
| `arduino-cli` Field Pole (`esp32`) | **PASS** — `448,657` B flash (`34%`), `33,688` B RAM (`10%`) |
| `build_and_test.ps1` | **PASS** — `235 PASSED, 0 FAILED` |
| `run_all_tests.ps1` | **PASS** — `36 PASS, 0 FAIL out of 36 test files` |

For full defect line-level traceability, see [R3_4_ROOT_CAUSE_MATRIX.md](file:///c:/Users/panka/OneDrive/Desktop/PS/MSCB_SmartPole_System_R1/Documentation/R3_4_ROOT_CAUSE_MATRIX.md) and [R3_4_TEST_EVIDENCE.md](file:///c:/Users/panka/OneDrive/Desktop/PS/MSCB_SmartPole_System_R1/Documentation/R3_4_TEST_EVIDENCE.md).
