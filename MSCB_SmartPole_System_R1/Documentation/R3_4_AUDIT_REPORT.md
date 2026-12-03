# MSCB Smart Pole R3.4 — Complete System Audit Report

**Branch**: `r3.4-complete-system-functional-repair`  
**Authoritative Codebase**: `MSCB_SmartPole_System_R1/` (`Gateway_ESP32S3/` 37 files, `FieldPole_ESP32/` 25 files, `MSCBShared/` 9 files, `Tests/` 36 native suites)  
**Legacy Archives Preserved**: `Sender/` (64 files) and `Resivers/` (62 files), bit-identical to baseline `65cccfa715d9d4f85ee829b1ab7c343e5093007c`

---

## 1. Executive Summary

Prior to R3.4 remediation, the MSCB Smart Pole system suffered from fragmented execution paths between Telegram UI screens, `GwNetworkQueue`, and `GwMeshCoordinator`, multi-hop ACK tracking mismatches, flash overflow past the default ESP32-S3 partition ceiling (`1,310,720` bytes), missing end-to-end verification of `PKT_CMD_TIME_SYNC_ACK`, subtle schedule/reboot timestamp wrap defects, and legacy/build-cache pollution in Git.

In R3.4, every dependency chain was audited and repaired end-to-end:

1. **Authoritative Single Command Pipeline**: Consolidated single-feeder, pole-all, pole-mask, logical-feeder, explicit-group, Sub-GW local (`SUBGW_CONF:`/`SUBGW_EXEC:`), full Sub-GW BFS Subtree (`SUBTREE_CONF:`/`SUBTREE_EXEC:`), network-wide all, and emergency-OFF (`EMERG:CONF`/`EMERG:EXEC`) into `GwCommandTargetResolver` + `GwCommandEngine`, with `GwNetworkQueue` converted into a thin delegation facade.
2. **Protocol Wire & Settlement Fixes**: Fixed single/logical-feeder `wireGroupMask` (`0x00` vs `0x02`), added `GW_CMD_ALL_SETTLE_MS` (6,500 ms) settlement spacing for staggered `0x00`/`0xF0` batches, enforced `GW_CMD_MAX_RETRIES = 0` on normal commands while keeping `maxRetries = 2` on `CMD_TARGET_EMERGENCY_OFF`, and added `GwMeshCoordinator::releaseTrackedCommandSeq()` so pre-empted batches never exhaust the 16-slot `trackedCommands` table when `EMERGENCY_OFF` preempts.
3. **Field Pole Safety & Interlock Precedence**: Preserved `MSCB_RELAYS_LOCKED_DISABLED == 1` production lock and ordered `PoleFeederManager::executeFeederSwitch()` so `poleActuators.isEmergencyActive()` / `ACTUATOR_STATE_EMERGENCY_STOP` returns `FEEDER_ACK_REJECTED_FAULT` before generic actuator checks.
4. **Modular Telegram & Flash Ceiling Compliance**: Extracted `GwAuditLog`, `GwTgParser`, `GwTgMenuBuilder`, `GwTgOutbox`, and `GwTgScreens` out of monolithic `GwTelegramBot.cpp`; compacted dispatcher tables and UI builders to fit cleanly inside the default `1,310,720`-byte ESP32-S3 partition (`1,307,148` bytes on final `--clean` `arduino-cli` build).
5. **Time Sync, Reboot Telemetry & Schedule Execution**: Verified signed `PKT_CMD_TIME_SYNC_ACK` uplink propagation across 2 hops, fixed `initialSyncSent` duplicate sync suppression in `broadcastMeshTimeSyncWithStatus()`, routed schedules/Auto-OFF timers through `GwCommandEngine`, and preserved boot `lastSeenTimestamp` underflow clamping (`sanitizeLoadedPoleTelemetry()`).

---

## 2. Full End-to-End Dependency Chain Audit

```
Telegram Inline / Reply Keyboard
  -> validateKeyboardJson / normalizeReplyText (GwTgParser, GwTgMenuBuilder)
  -> handleCallback / handleCommand (GwTelegramBot)
  -> Auth Allowlist + Two-Step Confirmation + Debounce (GwTelegramBot)
  -> GwCommandTargetResolver::resolve(GwCommandRequest, GwResolvedTargets)
  -> GwCommandEngine::submitRequest (singleSlots[8] or activeBatch[50])
  -> GwMeshCoordinator::sendFeederCommand -> resolveDownlinkFirstHop -> GwRadioDriver
  -> Intermediate Sub-GW PoleMeshRouter::handleReceivedWireFrame (hop-by-hop HMAC + forward)
  -> Target Leaf PoleMeshRouter -> PoleFeederManager::processCommandPayload
       -> CommandSecurity::verifyCommand + ReplayProtection + TimeSync check
       -> PoleActuators::requestRelayOn/Off (MSCB_RELAYS_LOCKED_DISABLED enforced on ON)
       -> Progression ACKs: RECEIVED -> ACCEPTED -> terminal (CLOSED/NOT_CONNECTED/REJECTED_LOCKED/MCB_TRIPPED)
  -> Reverse Mesh Hop: Sub-GW PoleMeshRouter -> Gateway GwMeshCoordinator::processIncomingWireFrame
  -> GwCommandEngine::onFeederAck -> releaseTrackedCommandSeq -> singleDoneRing / pollCompletedBatch
  -> GwTelegramBot::serviceTrackedCommands -> Real Result Markdown to Authorized Admin Chat
```

---

## 3. Repository, Build & Test Verification Scope

- **Host Native C++ Test Suites**: 36 / 36 suites compiled and passed (`MSCB_SmartPole_System_R1/Tests/run_all_tests.ps1`), including 4 new R3.4 end-to-end suites (`80` new E2E checks across button manifest, 10 target kinds & subtree BFS, TimeSync ACK & recovery, and 2-hop wire frame round-trips).
- **Physical Hardware & Live Network Boundary**: All test runs executed against `ArduinoMock.h` + simulated LoRa frame capture + mock Telegram HTTP API transport on Windows host C++ (`g++`). Live `api.telegram.org` HTTPS transport, real SX1278 RF range tests, ADS131M08 SPI ADC calibration, and 230V/415V mains contactor switching require bench commissioning using real ESP32/ESP32-S3 hardware (see [R3_4_HARDWARE_BENCH_CHECKLIST.md](file:///c:/Users/panka/OneDrive/Desktop/PS/MSCB_SmartPole_System_R1/Documentation/R3_4_HARDWARE_BENCH_CHECKLIST.md)).
