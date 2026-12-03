# MSCB SMART POLE R3.3.1 — POLE REMOVAL, RESTORE & RE-ENROLMENT REPORT

**Branch:** `r3.3.1-pole-discovery-reenrollment-fix`  
**Relay Safety Profile:** Default production lock enforced (`MSCB_RELAYS_LOCKED_DISABLED = 1`; `F1=26, F2=25, F3=27, F4=16, F5=17, F6=32`).

---

## 1. Two Distinct Removal Paths (`DEL_PROMPT`)

`GwTelegramBot::showDeleteModeChoice()` (`DEL_PROMPT:<id>`) separates removal into two explicit operational workflows:

| Workflow | Trigger | Gateway Registry Behavior | Blacklist | LoRa Command & ACK | Re-Enrolment Behavior |
|---|---|---|---|---|---|
| **Temporary Remove / Detach** | `REM_CONFIRM:<id>` (`GwNodeRegistry::removePoleTemporarily`) | Removes Pole from `poles[]`, migrates children to former parent (or Gateway), records history in NVS namespace `mscb_detached` (`DetachedPoleHistory`) | **NOT Blacklisted** | Dispatches `PKT_CMD_DETACH_POLE`; Pole locks relays OFF, clears local reg (`clearRegistration(false)`), resets to `UNREGISTERED`, returns signed `PKT_CMD_DETACH_ACK` | Can immediately issue fresh `JOIN_REQ`, appear in Pending Registrations, and be re-approved |
| **Permanent Revoke** | `REV_PROMPT:<id>` → `DEL_CONFIRM:<id>` / `/confirm_delete_<id>` (`deleteAndRevokePoleEx`) | Enters `PermanentRevocationRecord` with `REVOKE_DELIVERY_PENDING`, persists to A/B NVS (`mscb_reg`) | **Blacklisted Permanently** | Dispatches `PKT_CMD_REVOKE_POLE`; active cleanup awaits **signed** `PKT_CMD_REVOKE_ACK` (`DELIVERY_CONFIRMED`) or marks `UNREACHABLE` after retries exhaust | Blocked from `JOIN_REQ` (`REG_RESP_REJECTED_REVOKED`) until admin runs signed Two-Step Restore |

---

## 2. Authenticated Revocation ACK & Offline Unreachable Handling

- `FieldPole_ESP32.ino` verifies `PKT_CMD_REVOKE_POLE` via `cmdSecurity.verifyRevokeCommand()`, immediately shuts down all 6 relays (`poleActuators.setRelaysLockedDisabled(true)`), persists `REG_CLIENT_REVOKED_LOCKED` + `lastRevokedPoleId`, resets router keeping recovery route capability, and transmits HMAC-authenticated `PKT_CMD_REVOKE_ACK` via `cmdSecurity.computeRevokeAckAuth()`.
- `GwMeshCoordinator` verifies incoming `PKT_CMD_REVOKE_ACK` with `cmdSecurity.verifyRevokeAckAuth()` and rejects any unsigned/spoofed ACK before calling `gwRegistry.confirmRevokeDelivery()`.
- `GwMeshCoordinator::serviceControlRetries()` tracks pending revoke/detach/restore commands and marks offline unreachable nodes `REVOKE_DELIVERY_UNREACHABLE` (`UNREACHABLE`) rather than fabricating `DELIVERY_CONFIRMED`.

---

## 3. Authenticated Two-Step Recovery & Restore Flow (`REVOKED_LOCKED → UNREGISTERED → ACTIVE`)

1. **Admin Initiates Restore (`/revoked` → `RST:SEL:<MAC>` or `/restore_<MAC>`):**  
   Gateway displays confirmation card with former Pole ID, MAC, revocation reason, and delivery status, and offers two identity policies:
   - `RST:CONF:<MAC>:1` → `RESTORE_POLICY_REUSE_FORMER_ID` (reuses former ID if still free in `poles[]`, otherwise allocates next free ID).
   - `RST:CONF:<MAC>:0` → `RESTORE_POLICY_ALLOCATE_NEW_ID`.
2. **`REAUTHORIZATION_PENDING` (`GwNodeRegistry::initiatePoleRestore`):**  
   Gateway generates a one-time `restoreSessionToken`, `restoreChallengeNonce`, and `restoreExpiryEpoch` TTL, stores `REVOKE_RESTORE_PENDING`, and **still blocks** normal `JOIN_REQ` until cryptographic handshake finishes.
3. **Direct or Multi-Hop Reappearance (`PKT_ALERT_REVOKED_REAPPEAR`):**  
   When the revoked Field Pole reboots (`REG_CLIENT_REVOKED_LOCKED`), relays stay locked OFF (`HIGH`). It discovers healthy neighbor relays, signs `PKT_ALERT_REVOKED_REAPPEAR` (`computeRevokedReappearAuth()`), and uplinks to Gateway (`3s` initial delay, then `60s`).
4. **Gateway Signed Challenge (`PKT_CMD_RESTORE_CHALLENGE`):**  
   Gateway validates `PKT_ALERT_REVOKED_REAPPEAR` HMAC, sends signed `PKT_CMD_RESTORE_CHALLENGE` (bound to `networkId`, `MAC`, `keyEpoch`, `sessionToken`, `challengeNonce`, `issuedEpoch`, `expiryEpoch`), and routes it direct or multi-hop (`resolveDownlinkFirstHop()` + reverse MAC route cache).
5. **Pole Verification & Signed `RESTORE_ACK` (`PoleRegistrationClient::handleRestoreChallenge`):**  
   Pole checks `verifyRestoreChallenge()`, verifies expiry when UTC synced, rejects any previously consumed `(sessionToken, challengeNonce)` pair via durable NVS ring (`PoleStorageManager`), moves `REVOKED_LOCKED -> REAUTHORIZE_PENDING -> REAUTHENTICATING`, and uplinks signed `PKT_CMD_RESTORE_ACK` (`computeRestoreAckAuth()`).
   - **GPIO39 Physical Authorization Policy:** If `MSCB_ENFORCE_PHYSICAL_REAUTH_PIN` is defined at compile time, `handleRestoreChallenge()` also requires the GPIO39 active-LOW jumper authorization window; by default on field poles where remote LoRa recovery without climbing the pole is required, signed remote LoRa cryptographic challenge suffices while GPIO39 remains wired with external 10k pull-up + 100nF RC filtering.
6. **Gateway Unlock & `PKT_CMD_RESTORE_COMPLETE`:**  
   Gateway validates `verifyRestoreAckAuth()` and `completePoleRestore()`, transitions revocation record to `REVOKE_STATUS_UNREVOKED` / `RESTORE_STATUS_AUTHENTICATED`, and dispatches signed `PKT_CMD_RESTORE_COMPLETE` (`createRestoreComplete()`).
7. **Pole Flash Unlock (Relays Stay Locked OFF) & Re-Enrolment:**  
   Pole verifies `verifyRestoreComplete()`, records `(sessionToken, challengeNonce)` permanently in the consumed-challenge ring (anti-replay across reboots), clears local revocation lock while keeping relays **LOCKED OFF**, resets to `UNREGISTERED`, and immediately executes fresh `JOIN -> PENDING_APPROVAL -> Admin Approval -> First Heartbeat -> ACTIVE`.

---

## 4. Direct Answers to Operational Lifecycle Questions

1. **How does the system detect a new Field Pole automatically?**  
   At boot, `PoleRegistrationClient::begin()` reads real hardware eFuse MAC (`esp_read_mac`), checks radio (`0x12`) and provisioned 32-byte key, searches 3s for Gateway/registered Pole beacons (`DISCOVERING_PARENT`), then sends HMAC-signed `PKT_REGISTER_REQUEST` direct or broadcast to `0xFFFF → 0x0001`. Gateway verifies HMAC, deduplicates by MAC in durable A/B NVS (`pending[]`), returns signed `REG_RESP_PENDING_APPROVAL`, and notifies admin in Telegram.
2. **How does an administrator approve and bring the Pole online?**  
   From Telegram Pending Registrations (`MENU:REG:0`), admin completes wizard `REG:WIZ:<MAC>` (`/reg_name`, mandatory `/reg_loc`, optional `/reg_area`, `/reg_gps`, `/reg_f`) and taps `REG:CONFIRM:<MAC>`. Gateway assigns a logical ID in `POLE_STATUS_PENDING_ACK` (`APPROVED_WAITING_ACK`) and dispatches signed `REG_RESP_APPROVED` (with bounded 5-retry recovery and multi-hop downlink routing). Pole saves identity, sends immediate `PKT_HEARTBEAT_PING`, and Gateway marks it `ACTIVE` (`HB_ACK_OK`) only after verifying the handshake.
3. **What happens during Temporary Removal vs Permanent Revocation?**  
   Temporary Remove (`REM_CONFIRM`) detaches the active entry cleanly (`PKT_CMD_DETACH_POLE`), migrates child poles, stores `DetachedPoleHistory`, and does **not** blacklist the MAC. Permanent Revoke (`DEL_CONFIRM`) blacklists the MAC in durable NVS, transmits `PKT_CMD_REVOKE_POLE`, requires signed `PKT_CMD_REVOKE_ACK` for `DELIVERY_CONFIRMED` (or marks `UNREACHABLE` if offline), and locks the Field Pole into `REG_CLIENT_REVOKED_LOCKED` with relays OFF (`HIGH`).
4. **How does an administrator restore a permanently revoked Pole safely?**  
   Via `/revoked` → `RST:SEL:<MAC>` → `RST:CONF:<MAC>:<1|0>` (`REAUTHORIZATION_PENDING`). The next reboot/reappear triggers the 3-way cryptographic handshake (`PKT_CMD_RESTORE_CHALLENGE → PKT_CMD_RESTORE_ACK → PKT_CMD_RESTORE_COMPLETE`) bound to MAC, session, nonce, key epoch, and expiry before the blacklist and flash lock clear.
5. **What prevents a revoked Pole from bypassing approval or replaying old challenges?**  
   - Blacklisted MACs fail Step 3 of `GwNodeRegistry::handleJoinRequest()` (`REG_RESP_REJECTED_REVOKED`).  
   - Locally locked poles fail Step 0 of `PoleRegistrationClient::handleRegisterResponse()` (`REVOKED_LOCKED` cannot be unlocked by `REG_RESP_APPROVED`).  
   - Consumed `(sessionToken, challengeNonce)` tuples are persisted in a durable NVS ring in `PoleStorageManager` (`isRestoreChallengeConsumed` / `recordConsumedRestoreChallenge`), making challenge replay fail across reboots.
6. **What happens if a revoked Pole tries to re-register without Restore, or is powered OFF during removal/revocation?**  
   - Unrestored revoked `JOIN_REQ` returns signed `REG_RESP_REJECTED_REVOKED`, logs a security alert for admin, and never enters Pending/Active lists.  
   - An offline Pole during revocation exhausts `GW_REVOKE_MAX_RETRIES` cleanly and becomes `REVOKE_DELIVERY_UNREACHABLE`; when it later powers ON, any `JOIN_REQ` or heartbeat is blocked by the Gateway blacklist (`HB_ACK_REVOKED_LOCKED` / `REG_RESP_REJECTED_REVOKED`), which locks the Pole back down remotely.
7. **What happens if a revoked or restored Pole is behind 2–3 hops (no direct Gateway RF reach)?**  
   Unregistered and revoked poles listen to registered neighbor beacons, record `firstHopAddress` on Gateway via `GwMeshCoordinator`, and use `PoleMeshRouter`'s reverse MAC route table + Gateway `resolveDownlinkFirstHop()` parent-tree traversal to forward `JOIN`, `REG_RESP`, `PKT_CMD_REVOKE_POLE`, `PKT_CMD_DETACH_POLE`, `PKT_ALERT_REVOKED_REAPPEAR`, `PKT_CMD_RESTORE_CHALLENGE`, `PKT_CMD_RESTORE_ACK`, and `PKT_CMD_RESTORE_COMPLETE` end-to-end across hops.
8. **Is the production relay lock preserved across all removal/restore states?**  
   Yes. `MSCB_RELAYS_LOCKED_DISABLED = 1` remains enforced, and boot/revoke/detach/restore transitions explicitly call `emergencyShutdownAll()` + `setRelaysLockedDisabled(true)`, leaving GPIOs `26, 25, 27, 16, 17, 32` safely `HIGH` (inactive).
