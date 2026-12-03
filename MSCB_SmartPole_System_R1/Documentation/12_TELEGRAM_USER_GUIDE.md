# 12 — MSCB Smart Pole Automation System: Telegram Bot Administrator Manual

**Document ID**: MSCB-DOC-12  
**Project**: MSCB Smart Pole System R3.4  
**Classification**: Operations & Field User Manual  
**Interface**: Secure Telegram Bot (HTTPS API)  
**Authoritative Reference**: [R3_4_TELEGRAM_BUTTON_MANIFEST.md](file:///c:/Users/panka/OneDrive/Desktop/PS/MSCB_SmartPole_System_R1/Documentation/R3_4_TELEGRAM_BUTTON_MANIFEST.md)  

---

## 1. Introduction & Authentication Security

The Master Gateway provides an encrypted, mobile-accessible administrative user interface via Telegram. All system management—from dynamic device registration to high-voltage feeder switching—is conducted through interactive inline keyboards.

### 1.1 Security Policy & Session Management
- **Authorized Admin Allowlist**: Only numeric Telegram Chat IDs provisioned during commissioning can interact with the bot. Unauthorized users receive an access denial response and are logged in `GwAuditLog`.
- **Two-Step Confirmation Expiration**: High-impact confirmation cards (e.g. `F_ON`, `P_ALL_ON`/`P_ALL_OFF`, `SUBGW_EXEC`, `SUBTREE_EXEC`, `ALL:EXEC`, `EMERG:EXEC`, `FDR_GRP_EXEC`, `REM_CONFIRM`, `DEL_CONFIRM`) expire after **120 seconds** (`GW_TG_CONFIRM_EXPIRY_MS = 120000UL`) and are single-use.
- **Callback Deduplication**: Double-taps within the callback debounce window (`GW_TG_CB_DEBOUNCE_MS`) are suppressed cleanly while dismissing the Telegram spinner via `answerCallbackQuery`.

---

## 2. Comprehensive 25-Workflow Administrator Guide

### Workflow 1: Opening the Bot
- Open your Telegram mobile or desktop client.
- Search for the provisioned bot username (e.g., `@MSCB_SmartPole_Bot`).
- Send the `/start` command.

### Workflow 2: Administrator Authentication
- If your Telegram User ID is in the approved admin registry, the bot initializes your session and displays the welcome banner with system uptime, firmware version (`GW_V10`), and Wi-Fi SSID.
- If unauthenticated, the bot prompts: `⛔ Access Denied. Contact System Administrator.`

### Workflow 3: Navigating the 6-Button Main Menu & Dashboard
- Send `/start` or `/menu` (or tap `MENU:MAIN`) to view the 6-button Main Menu (`📊 1. Dashboard`, `💡 2. Pole Directory`, `🌲 3. Sub-Gateways`, `🔌 4. Feeder Control`, `📋 5. Registrations`, `⚙️ 6. Settings`).
- Press `📊 1. Dashboard` (`MENU:DASH`) to view Gateway Wi-Fi/RF/Security health, registered Online/Offline node counts, and Quick Shortcuts.

### Workflow 4: Discovering New Poles & Pending Queue
- When an unprovisioned pole powers on cleanly, it transmits an authenticated join request.
- The Gateway deduplicates repeat join packets and sends a one-time Telegram notification (`NEW POLE REGISTRATION REQUEST`) with MAC, firmware, RSSI/SNR, and requested parent.
- Navigate to `📋 5. Registrations` (`MENU:REG:0`) from the Main Menu.

### Workflow 5: Interactive 4-Step Pole Registration Wizard
Approval strictly enforces mandatory non-empty, non-duplicate Display Name and Installation Location (`GwNodeRegistry::approvePending`):
1. Tap `📝 Setup & Approve` (`REG:WIZ:<MAC12>`).
2. **Step 1: Display Name & Step 2: Location** — Reply with text prompts or `/reg_name` / `/reg_loc`.
3. **Step 3: Parent Selection & Optional Area/GPS** — Choose Gateway or eligible active Sub-Gateway parent (`REG:PAR:<MAC12>:<pid>`), or `REG:SKIP` optional fields.
4. **Step 4: Confirm & Approve** — Tap `REG:CONFIRM:<MAC12>`. The Gateway persists `POLE_STATUS_PENDING_ACK` and transmits `PKT_REGISTER_RESPONSE`; full `POLE_STATUS_ACTIVE` is confirmed upon the Field Pole's first signed heartbeat (`confirmPoleHandshake`).

### Workflow 6: Viewing Pole Directory
- Press `💡 Poles` on the dashboard.
- Browse through registered poles using paginated navigation buttons: `[◀ Prev]` and `[Next ▶]`.

### Workflow 7: Inspecting Detailed Pole Status
- Tap any specific pole (e.g., `[📍 North Gate High Mast (POLE_02)]`).
- Displays: Custom Display Name, String ID, Installation Location, Area, Landmark, Operational State, Active Feeder Count, Last Heard Time, Signal Strength (RSSI/SNR), and Mesh Hop Rank.

### Workflow 8: Viewing Network Topology
- Press `🕸️ Network Topology`.
- Renders an ASCII DAG tree showing parent-child hierarchy from Gateway Root to Edge nodes.

### Workflow 9: Inspecting Primary & Backup Parents
- In the Pole Detail screen, examine the routing block:
  - `Primary Parent : POLE-0002 (Rank 1, Cost 25)`
  - `Backup Parent  : POLE-0004 (Rank 2, Cost 52, Path Diverse)`

### Workflow 10: Monitoring 3-Phase Bus Voltage & Real Metrology
- Tap `📈 Live Metrology` (`MENU:VOLT:<pid>`) from a Pole Detail card or `⚡ Voltage` from the Reply Keyboard.
- Displays hardware telemetry if connected; when no ADS131M08 board or valid reading is present, displays `SENSOR UNAVAILABLE` with zero synthetic `50 Hz` / `230 V` fallback.

### Workflow 11: Monitoring Feeder Current & Auxiliary Status
- Open `FDR_VIEW:<pid>:<fid>` or inspect `P_SEL:<pid>` to view per-feeder commanded state, Contactor Aux (`FEEDBACK NOT CONNECTED` if unattached), and MCB Aux (`SENSOR UNAVAILABLE` or real trip state).

### Workflow 12: Inspecting Feeder Dashboard & Explicit Control
- Navigate to `🔌 Feeders` -> `Select Pole` -> Choose pole from directory.
- Displays all 6 feeders (F1 through F6) belonging exclusively to that pole:
  - Custom Feeder Name (e.g. `High Bay LED 1`)
  - Commanded Output State (`⚡ ON` or `⭕ OFF`)
  - Contactor Auxiliary Dry-Contact Feedback (`CLOSED` or `OPEN`)
  - MCB Auxiliary Status (`OK` or `TRIP`)
- Dedicated explicit buttons:
  - `[F1: ON]` / `[F1: OFF]` through `[F6: ON]` / `[F6: OFF]`
  - Immediate Telegram pending status sent upon dispatch.
  - Final confirmation sent ONLY upon receiving the cryptographic Field Pole ACK.

### Workflow 13: Per-Pole ALL Feeders & Logical Feeder Groups
- On `P_SEL:<pid>`, press `P_ALL_ON_CONFIRM:<pid>` -> `P_ALL_ON:<pid>` or `P_ALL_OFF_CONFIRM:<pid>` -> `P_ALL_OFF:<pid>` (6-feeder stagger with mask `0x3F` via `GwCommandEngine`).
- Under `MENU:FGRP`, tap `FDR_GRP_VIEW:<fid>` -> `FDR_GRP_CONF:<fid>:<0|1>` -> `FDR_GRP_EXEC:<fid>:<0|1>` to toggle a single logical circuit (`F1..F6`) across active poles.

### Workflow 14: Network-Wide ALL Feeders Control & Emergency Preempt
- Under `MENU:ALLCTRL`, tap `ALL:CONFIRM:<0|1>` -> `ALL:EXEC:<0|1>` (`CMD_TARGET_ALL_ACTIVE_POLES` via `GwCommandEngine` + `GwNetworkQueue` facade).
- Tap `EMERG:CONF` -> `EMERG:EXEC` (or `/emerg_off`) for `CMD_TARGET_EMERGENCY_OFF`, which cancels any active ON batch and frees tracked mesh slots immediately (`releaseTrackedCommandSeq`) before dispatching priority OFF across all active poles.

### Workflow 15: Sub-Gateway Local Relays vs. Complete Attached Subtree
- From Main Menu `🌲 3. Sub-Gateways` (`MENU:SUBGW:0`), open a Sub-Gateway (`SUBGW_SEL:<pid>`).
- **Local Physical Relays Only**: `SUBGW_CONF:<pid>:<0|1>` -> `SUBGW_EXEC:<pid>:<0|1>` (or `/subgw_on <pid>`, `/subgw_off <pid>`) controls only that node's `F1..F6`.
- **Complete Attached Subtree (Root + Descendants)**: `SUBTREE_CONF:<pid>:<0|1>` -> `SUBTREE_EXEC:<pid>:<0|1>` (or `/subtree_on <pid>`, `/subtree_off <pid>`) resolves a cycle-safe BFS hierarchy via `GwCommandTargetResolver` and dispatches through `GwCommandEngine`.

### Workflow 16: Mesh Time Sync & Feeder Scheduling
- Under `MENU:SCHED`, open `MENU:TIMESYNC` and tap `TIMESYNC:EXEC` to broadcast signed `PKT_CMD_TIME_SYNC` and track `PKT_CMD_TIME_SYNC_ACK` per pole.
- Tap `SCHED:CHOOSE:0` -> `SCHED:P:<pid>` -> `SCHED:FDRS:<pid>:<pg>` (2-page 6-button layout) -> `SCHED:F:<pid>:<fid>` to arm monotonic Auto-OFF countdowns or NTP-gated IST daily ON/OFF schedules (dispatched via `GwCommandEngine`).

### Workflow 17: Temporary Remove, Permanent Revocation & Authenticated Restore
- From `POLE_MANAGE:<pid>` or `MENU:DEL`, choose `DEL_PROMPT:<pid>`:
  - **Temporary Detach (`REM_PROMPT:<pid>` -> `REM_CONFIRM:<pid>`)**: Migrates child poles, sends `PKT_CMD_DETACH_POLE`, does **not** blacklist MAC, permits clean re-enrolment.
  - **Permanent Revoke (`REV_PROMPT:<pid>` -> `DEL_CONFIRM:<pid>`)**: Appends CRC32-protected `PermanentRevocationRecord`, migrates child poles, blacklists MAC.
- From `MENU:REVOKED`, select `RST:SEL:<MAC12>` -> `RST:CONF:<MAC12>:<0|1>` to issue an authenticated 3-way restore challenge (`PKT_CMD_RESTORE_CHALLENGE` -> `RESTORE_ACK` -> `RESTORE_COMPLETE`).

### Workflow 18: Parent Reassignment & Production Lock Notice
- From `MENU:PAR` or `POLE_MANAGE:<pid>`, run `PAR_SEL:<pid>:<pg>` -> `PAR_SET:<pid>:<par>` (or `/reassign <pid> <par|gw>`) with cycle and hop validation.
- While `MSCB_RELAYS_LOCKED_DISABLED == 1` is active in production firmware, ON commands are strictly rejected on Field Poles with `FEEDER_ACK_REJECTED_LOCKED` (relays remain safely de-energized).

### Workflow 19: Configuring Wi-Fi Credentials
- Send command `/wifi` or tap `📶 Wi-Fi Settings`.
- Enter new SSID and Password. The Gateway initiates a 20-second non-destructive connection verification before committing to NVS.

### Workflow 20: Configuring System Timeouts
- Tap `⏱️ Timeouts`.
- Adjust: Heartbeat Interval (default 30s), Node Offline Threshold (default 180s), and LoRa ACK Timeout (default 5000ms).

### Workflow 21: Configuring Electrical Thresholds
- Tap `⚙️ Thresholds`.
- Configure Overcurrent Trip Amperes (default 25.0A), Overvoltage Limit (260 VAC), and Undervoltage Limit (180 VAC).

### Workflow 22: Viewing Real-Time Fault Alerts
- When an electrical or RF anomaly occurs, the bot pushes an instant alert:
  `🚨 FAULT DETECTED: POLE-0003 Feeder 2 Overcurrent (28.4A)! Breaker Tripped.`
- Press `[Acknowledge Alert]` to clear notification buzzer.

### Workflow 23: Auditing Event History Log
- Tap `📜 Event History`.
- Browse the 64-entry circular audit log containing timestamps, fault codes, admin actions, and failover records.

### Workflow 24: Remote Node Configuration
- Tap `🔧 Node Config`.
- Push global configuration updates (e.g. beacon intervals, reporting rates) over the LoRa mesh.

### Workflow 25: Monitoring Firmware Update Status
- Tap `🔄 Firmware Management`.
- View Gateway local firmware version (`GW_V10`), OTA partition status, and remote pole mesh update progress.

---

## 3. Command Execution Feedback Terminology

Operators must understand the critical distinctions between the five stages reported during feeder switching:

```
┌─────────────────────────────────┬───────────────────────────────────────────┐
│ Status Displayed in Telegram    │ Physical Electrical Meaning               │
├─────────────────────────────────┼───────────────────────────────────────────┤
│ 1. 📤 Command Sent              │ Packet transmitted by Gateway; RF transit │
│                                 │ in progress across mesh.                  │
├─────────────────────────────────┼───────────────────────────────────────────┤
│ 2. 📥 Command Accepted          │ Field Pole received packet, validated     │
│                                 │ HMAC, and verified safety interlocks.     │
├─────────────────────────────────┼───────────────────────────────────────────┤
│ 3. ⚙️ Relay Output Changed       │ Microcontroller asserted GPIO pin; pilot   │
│                                 │ optocoupler energized.                    │
├─────────────────────────────────┼───────────────────────────────────────────┤
│ 4. 🧲 Contactor Feedback Confirmed│ Auxiliary dry contact physically closed/   │
│                                 │ opened; contactor movement confirmed.     │
├─────────────────────────────────┼───────────────────────────────────────────┤
│ 5. ✅ Electrical State Verified  │ True-RMS metrology confirmed load current │
│                                 │ flowing (>0.1A for ON, 0A for OFF).       │
└─────────────────────────────────┴───────────────────────────────────────────┘
```
