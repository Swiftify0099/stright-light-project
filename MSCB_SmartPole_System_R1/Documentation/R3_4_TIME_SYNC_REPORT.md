# MSCB Smart Pole R3.4 — Mesh Time Synchronization & Scheduling Report

## 1. End-to-End Authenticated Time Synchronization Architecture

1. **Gateway Source (`GwScheduleManager::broadcastMeshTimeSyncWithStatus`, `L140-204`)**:
   - Rejects broadcast if Gateway NTP clock is unsynced (`isTimeSynced() == false`, records `TIME_UNSYNC`) or HMAC key is missing (`TIME_NOKEY`).
   - Builds `PktTimeSyncPayload` (`networkId`, `gatewayNodeId`, `epochSec`, `sequenceNumber`, `keyEpoch`, 32-byte `hmacTag`) and wraps inside authenticated `MeshWireFrame` (`PKT_CMD_TIME_SYNC`).
   - Marks all confirmed active poles `TIME_SYNC_SENT` (never fakes early confirmation before real Field Pole ACKs arrive).
   - **R3.4 Fix**: Sets `if (sent) { initialSyncSent = true; lastMeshSyncMs = millis(); }` so explicit Telegram/API syncs do not immediately double-fire inside `GwScheduleManager::service()`.
2. **Field Pole Verification & Signed ACK (`PoleTimeManager`, `FieldPole_ESP32.ino`)**:
   - Field Pole validates key epoch, monotonic sequence (`> lastAcceptedSeq`), and 256-bit HMAC before anchoring RTC epoch (`TIME_SYNC_CONFIRMED`).
   - Emits `PKT_CMD_TIME_SYNC_ACK` (`poleId`, `sequenceNumber`, `syncedEpochSec`, `status = TIME_SYNC_ACK_OK`, 16-byte `authTag`).
   - Any Sub-GW relays both downstream `PKT_CMD_TIME_SYNC` and upstream `PKT_CMD_TIME_SYNC_ACK`.
3. **Gateway Verification & UI Truth (`GwMeshCoordinator.cpp L1294`, `GwScheduleManager::onTimeSyncAck`)**:
   - Verifies `PktTimeSyncAckPayload` 128-bit `authTag` fail-closed before promoting per-pole state to `TIME_SYNC_CONFIRMED`.
   - `showMeshTimeSync()` renders live counts (`Confirmed`, `Sent`, `Unsynced`, `Failed`) and IST wall-clock (`UTC+05:30`).

---

## 2. Scheduling, Monotonic Auto-OFF & Command Engine Integration

- **Wall-Clock IST Daily Schedules**: Blocked if `!gwSchedule.isTimeSynced()`, preventing erratic switching when NTP is absent; dispatches through `gwCmdEngine.submitRequest(...)` (`sourceTag = "SCHED"`).
- **Monotonic Countdown Auto-OFF Timers (`armAutoOffTimer`)**: Evaluates elapsed `millis()` (`autoOffArmedMsValid[i]`) rather than wall clock during active runtime so NTP step jumps cannot prematurely trigger or skip Auto-OFF; dispatches via `gwCmdEngine` (`sourceTag = "AUTOOFF"`).
- **Safe Reboot Recovery (`GwNodeRegistry::sanitizeLoadedPoleTelemetry`)**: Clamps stale future `lastSeenTimestamp` restored from NVS before `millis()/1000` catches up, preventing unsigned 49,710-day (`49710`) age artifacts.

**Test Evidence**: Verified in `test_r3_4_timesync_schedule_failure_recovery` (`19/19 PASS`) — multi-hop `TIME_SYNC` & tampered ACK fail-closed rejection, monotonic 60s non-premature & 125s Auto-OFF execution, NVS reload `lastSeenTimestamp` reset, daily IST schedule ON, and UTF-8 boundary outbox truncation.
