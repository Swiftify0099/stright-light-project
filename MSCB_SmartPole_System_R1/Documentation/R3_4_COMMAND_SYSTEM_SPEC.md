# MSCB Smart Pole R3.4 — Unified Command Execution Engine Specification

## 1. Single Source of Truth Architecture

All switching operations route exclusively through **`GwCommandTargetResolver`** + **`GwCommandEngine`**. Parallel batch schedulers (`GwTelegramBot` legacy `netBatch*` arrays) have been eliminated, and `GwNetworkQueue` is a thin compatibility facade delegating directly to `gwCmdEngine` (`GwNetworkQueue.cpp L52-127`).

---

## 2. All 10 Supported Target Kinds (`CommandTargetKind`)

| Target Kind | Enum Value | Description | Wire `feederId` / `groupMask` | Executor Mode |
| :--- | :---: | :--- | :--- | :--- |
| One Feeder on One Pole | `CMD_TARGET_SINGLE_FEEDER` (1) | Targets single channel `F1..F6` if not deactivated | `feederId=1..6`, `groupMask=0x00` | Immediate single slot (`singleSlots[8]`) |
| Single Pole Logical | `CMD_TARGET_SINGLE_POLE` (2) | Targets controllable active feeders on pole | `0x00`, active mask (`<=0x3F`) | Single slot |
| All 6 Feeders on Pole | `CMD_TARGET_POLE_ALL_FEEDERS` (3) | Targets active feeders (`0x3F & ~disabled`) | `0x00`, active mask | Single slot |
| Selected Feeder Mask on Pole | `CMD_TARGET_POLE_FEEDER_MASK` (4) | Intersects caller bitmask (`0..0x3F`) with active feeders | `0xF0`, masked bits (`groupMask`) | Single slot |
| Logical Feeder Across Network | `CMD_TARGET_LOGICAL_FEEDER_NETWORK` (5) | Controls channel `F<1..6>` across all active poles | `feederId=1..6`, `groupMask=0x00` | Bounded batch (`activeBatch`) |
| Selected Pole Group | `CMD_TARGET_POLE_GROUP` (6) | Explicit `explicitPoleIds[0..explicitPoleCount-1]` | `0x00`/`1..6` per request | Bounded batch |
| Sub-GW Local Relays Only | `CMD_TARGET_SUBGW_LOCAL` (7) | Switches ONLY the Sub-GW's own 6 relays (`routing untouched`) | `0x00`, active mask | Single slot |
| Full Sub-GW Subtree | `CMD_TARGET_SUBGW_SUBTREE` (8) | Cycle-safe BFS across Sub-GW root + all active descendants | `0x00`, active mask per node | Bounded batch |
| Every Eligible Active Pole | `CMD_TARGET_ALL_ACTIVE_POLES` (9) | Switches all `POLE_STATUS_ACTIVE` poles (`PENDING_ACK` skipped) | `0x00`, active mask per pole | Bounded batch |
| Emergency ALL OFF | `CMD_TARGET_EMERGENCY_OFF` (10) | **Preempts** active batch, overrides `disabledFeederMask`, cuts all `0x3F` OFF | `0x00`, `0x3F`, `maxRetries=2` | Bounded high-priority batch |

---

## 3. Protocol Envelope, Retry Safety & Settlement Rules

- **Wire Group Mask Invariant (`GwCommandEngine.cpp L55-59`)**: Packets targeting a single feeder (`feederId 1..6`) always place `0x00` in `PktFeederCmdPayload::groupMask`; `0xF0` group packets carry the filtered 6-bit mask; `0x00` all-feeder packets carry `0x3F` / active mask.
- **Multi-Feeder Stagger Settlement (`GW_CMD_ALL_SETTLE_MS = 6500UL`)**: Non-emergency multi-feeder dispatches inside `dispatchNextBatchTargets()` wait up to `6500 ms` per step (or early exit as soon as `batchInFlightCount == 0`) so Field Pole 500 ms x 6 relay switching finishes cleanly before the next mesh wave.
- **No Blind ON Retries (`GW_CMD_MAX_RETRIES = 0`)**: Timed-out normal commands fail cleanly as `CMD_EXEC_TIMEOUT` / `CMD_EXEC_UNREACHABLE` rather than blindly re-sending stale ON actions; only `CMD_TARGET_EMERGENCY_OFF` enables `maxRetries = 2` (`GwCommandEngine.cpp L291-292`).
- **Preemption & Tracked-Slot Reclamation (`GwMeshCoordinator::releaseTrackedCommandSeq`)**: Calling `gwCmdEngine.cancelBatch(...)`, completing a terminal ACK, or timing out immediately clears the corresponding `GwMeshCoordinator::trackedCommands[16]` slot so emergency preemption cannot fail with `"ACK tracker full"`.

---

## 4. Truthful Outcome Classification (`CommandExecStatus`)

| Status | Meaning | Telegram Verdict Header |
| :--- | :--- | :--- |
| `CMD_EXEC_CONFIRMED_AUX` | Terminal ACK + physical auxiliary dry contact verified | `✅ *COMMAND VERIFIED (Contactor AUX)*` |
| `CMD_EXEC_CONFIRMED_OUTPUT_NO_AUX` | Terminal ACK + GPIO driven; AUX hardware missing/unwired (`AUX Not Connected` / `UNAVAILABLE`) | `✅ *OUTPUT CONFIRMED (AUX Not Connected)*` |
| `CMD_EXEC_PARTIAL` | Subset confirmed while other feeder channels rejected or timed out | Per-pole failure breakdown |
| `CMD_EXEC_REJECTED` | Safety lock (`MSCB_RELAYS_LOCKED_DISABLED == 1`), `MCB_TRIPPED`, fault, or invalid auth | `🚨 *MCB TRIPPED / FAULT*` or `❌ *COMMAND REJECTED*` |
| `CMD_EXEC_TIME_UNSYNCED` | Field pole clock not synchronized (`FEEDER_ACK_REJECTED_TIME_UNSYNCED`) -> triggers `requestMeshTimeSyncSoon(200)` | Defer notice + automatic TimeSync |
| `CMD_EXEC_TIMEOUT` / `CMD_EXEC_UNREACHABLE` | No terminal ACK within `GW_CMD_TARGET_TIMEOUT_MS` (10s) or offline/unroutable | `❌ *COMMAND TIMEOUT*` / `🔴 *TARGET UNREACHABLE*` |
