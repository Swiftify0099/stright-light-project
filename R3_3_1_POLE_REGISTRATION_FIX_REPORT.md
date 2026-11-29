# MSCB SMART POLE R3.3.1 — POLE REGISTRATION & STATE MACHINE FIX REPORT

**Branch:** `r3.3.1-pole-discovery-reenrollment-fix`  
**Modules Repaired:**  
- `MSCB_SmartPole_System_R1/MSCBShared/StorageTypes.h`, `Protocol.h`, `CommandSecurity.h/.cpp`  
- `MSCB_SmartPole_System_R1/FieldPole_ESP32/FieldPole_ESP32.ino`, `PoleRegistrationClient.h/.cpp`, `PoleMeshRouter.h/.cpp`, `PoleHeartbeatSender.cpp`, `PoleStorageManager.h/.cpp`  
- `MSCB_SmartPole_System_R1/Gateway_ESP32S3/Gateway_ESP32S3.ino`, `GwNodeRegistry.h/.cpp`, `GwMeshCoordinator.h/.cpp`, `GwTelegramBot.h/.cpp`  

---

## 1. Phase 3 — Security Key Provisioning & Secret Hygiene Repair

1. **Removed Exposed Secrets from Public Code:**  
   - Cleared hardcoded Wi-Fi SSID/password, Telegram bot token, chat ID, and numeric admin allowlist from `MSCB_SmartPole_System_R1/Gateway_ESP32S3/GwConfig.h` (defaulting to `""` and `{ 0LL }` count `0`).  
   - Cleared legacy hardcoded credential literals from `mscbSanitizeAuditString()` in `MSCBShared/StorageTypes.h`.  
   - **Security Advisory (Token Rotation):** The Telegram Bot token previously present in public Git history must be treated as compromised and rotated via `@BotFather` (`/revoke`) before deploying to field hardware.
2. **Local Secret Files & Key Parity Validation:**  
   - Created gitignored local `MSCB_SmartPole_System_R1/Gateway_ESP32S3/GwSecrets.h` and `MSCB_SmartPole_System_R1/FieldPole_ESP32/PoleSecrets.h` containing a freshly generated matching non-example 32-byte key (`FP-9E41`, `MSCB_PROVISIONED_KEY_EPOCH = 1`).  
   - Hardened `CommandSecurity::provisionKey()` to reject all-`0x00` and all-`0xFF` keys, added `CommandSecurity::isUsingExampleKey()` so production firmware rejects `.example` keys fail-closed (`FAIL_CLOSED_EXAMPLE_KEY_REJECTED`), and hardened `scripts/verify-keys.py` to reject local `GwSecrets.h`/`PoleSecrets.h` reusing the `.example` key.
3. **Diagnostic Redaction & Visibility:**  
   - Boot and `[GW_DIAG]` / `[POLE_DIAG]` logs report `KEY_PROVISIONED`, `KEY_EPOCH`, `KEY_FINGERPRINT` (`FP-9E41`), and `AUTH_STATUS` without ever printing raw key bytes or credentials.
4. **Host-Test Keyed Hash Fix:**  
   - Fixed a keyed-hash permutation wrap-around flaw in the host-test-only `#else` branch of `CommandSecurity::computeHmacSha256()` (`CommandSecurity.cpp:106-111`) where `key[0]` was overwritten when `dataLen >= 8`.

---

## 2. Phase 4 — Complete 16-State Field Pole Client & Busy-Loop Elimination

Implemented and mapped all 16 lifecycle states in `MSCBShared/StorageTypes.h` (`NodeRegClientState` + `regClientStateToString()`) and `PoleRegistrationClient.cpp`:

- `UNREGISTERED` (`REG_CLIENT_UNREGISTERED`)
- `RADIO_INITIALIZING` (`REG_CLIENT_RADIO_INITIALIZING`)
- `RADIO_UNAVAILABLE` (`REG_CLIENT_RADIO_UNAVAILABLE`)
- `DISCOVERING_PARENT` (`REG_CLIENT_DISCOVERING_PARENT`)
- `READY_TO_REGISTER` (`REG_CLIENT_READY_TO_REQUEST` / `REG_CLIENT_READY_TO_REGISTER`)
- `REQUEST_TRANSMITTED` (`REG_CLIENT_REQUEST_TRANSMITTED` / `REG_CLIENT_REQUEST_SENT`)
- `WAITING_FOR_GATEWAY` (`REG_CLIENT_WAITING_FOR_GATEWAY`)
- `PENDING_APPROVAL` (`REG_CLIENT_PENDING_APPROVAL`)
- `APPROVAL_RECEIVED` (`REG_CLIENT_APPROVAL_RECEIVED`)
- `WAITING_FOR_HANDSHAKE` (`REG_CLIENT_WAITING_FOR_HANDSHAKE`)
- `REGISTERED` (`REG_CLIENT_REGISTERED`)
- `REGISTRATION_ERROR` (`REG_CLIENT_REGISTRATION_ERROR`)
- `REJECTED` (`REG_CLIENT_REJECTED`)
- `REVOKED_LOCKED` (`REG_CLIENT_REVOKED_LOCKED`)
- `REAUTHORIZE_PENDING` (`REG_CLIENT_REAUTHORIZE_PENDING`)
- `REAUTHENTICATING` (`REG_CLIENT_REAUTHENTICATING`)

**Key State-Machine & Timing Repairs:**
- **Early Diagnostics & Safe Boot Ordering (`FieldPole_ESP32.ino`):** `Serial.begin()` runs right after preload safe-OFF relay lock; `poleRegClient.begin()` runs *before* `poleMesh.begin()` so real hardware MAC (`esp_read_mac`) seeds the ephemeral node ID (`0xFE00..0xFEFF`).
- **Pre-TX Error Timestamp & Exponential Backoff (`PoleRegistrationClient.cpp:235-282`):** Every pre-TX rejection (invalid MAC, missing radio, payload invalid, unprovisioned key, HMAC fail) records `lastRequestMs = millis()`, updates typed `NodeRegFailReason`, sets `haltedPermanentError` on permanent config faults (0 TX spam across loops), and backs off `retryIntervalMs` (`12s -> 18s -> ... -> 60s`) for recoverable RF issues.
- **Automatic Recovery from Transient Radio Outage:** While in `REG_CLIENT_RADIO_UNAVAILABLE` (or `REGISTRATION_ERROR` with `REG_ERR_RADIO_UNAVAILABLE`), `service()` runs `poleRadio.reinitIfUnavailable(5000)` and automatically resumes discovery once SX1278 returns `0x12`.
- **Never Falsely Advance on Local TX Only:** Failed `sendUplinkPacket()` leaves state untouched, records `REG_ERR_TX_FAILED`, and backs off; successful TX transitions `REQUEST_TRANSMITTED -> WAITING_FOR_GATEWAY`; only a cryptographically verified `REG_RESP_APPROVED` advances to `WAITING_FOR_HANDSHAKE`, and only `HB_ACK_OK` advances to `REGISTERED`.
- **Unconfirmed Session Refresh:** Sessions stalling over 25 minutes refresh before the 30-minute cutoff so waiting poles do not self-lock.

---

## 3. Phase 5 — Reliable Parent Discovery & Multi-Hop Join

- `PoleMeshRouter` unregistered defaults corrected to `primaryParent=0`, `backupParent=0`, `myRank=255`, `state=ROUTING_SEARCHING`.
- Unregistered and revoked poles strictly block beacon emission (`shouldBroadcastBeacon()`), preventing false mesh parents.
- `PoleMeshRouter::begin()` seeds `seqCounter` from hardware RNG (`esp_random()`), uses 10-second `DupCache` TTL, 180-second descendant TTL, backup-parent recovery promotion, and reverse-route caching so multi-hop `JOIN_REQ` and `REVOKED_REAPPEAR` downlinks return cleanly.
- Gateway `GwMeshCoordinator::service()` emits an initial beacon promptly (`1s` after RF init) then continues on the periodic `30s` cadence.
- `GwMeshCoordinator::resolveDownlinkFirstHop()` walks the Gateway parent tree (up to `GW_MESH_MAX_HOPS` = 6 hops) so downlinks to multi-hop Poles always select the immediate first-hop child.

---

## 4. Phase 6 — Gateway Telegram Interface & Handshake Completion

- **Pending Menu (`showRegistrationsMenu()`, `showPendingDetails()`):** Kept inline button budget `<= 6` (`Refresh`, `Configure`, `Approve`, `Details`, `Reject`, `Back`), showing MAC, firmware version, RSSI, SNR, requested parent, first seen timestamp, last request timestamp, request count, and verification status (`lastRejectedReason`).
- **Wizard & GPS Command (`REG:WIZ`, `/reg_name`, `/reg_loc`, `/reg_area`, `/reg_gps`, `/reg_f`, `REG:CONFIRM`):** Added `/reg_gps <lat> <lon>` support alongside mandatory display name & installation location before approval commits.
- **Accurate Active Gate (`POLE_STATUS_PENDING_ACK` → `POLE_STATUS_ACTIVE`):** Telegram detail views show `⏳ APPROVED_WAITING_ACK` after `REG:CONFIRM` until `GwNodeRegistry::confirmPoleHandshake()` verifies the Pole's first authenticated `PKT_HEARTBEAT_PING`, transitioning to `ACTIVE` and dispatching `HB_ACK_OK`. Bounded approval retries stop at `GW_REG_RESP_MAX_RETRIES` (5) without indefinite airtime waste.
