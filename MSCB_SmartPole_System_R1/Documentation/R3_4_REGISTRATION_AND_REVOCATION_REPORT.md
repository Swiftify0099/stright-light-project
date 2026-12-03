# MSCB Smart Pole R3.4 — Registration, Removal, Revocation & Restore Report

## 1. Enrollment & Identity Lifecycle Architecture

All dynamic discovery, approval, temporary removal, permanent revocation, and authenticated restoration workflows are managed authoritatively by [GwNodeRegistry.h](file:///c:/Users/panka/OneDrive/Desktop/PS/MSCB_SmartPole_System_R1/Gateway_ESP32S3/GwNodeRegistry.h) / [GwNodeRegistry.cpp](file:///c:/Users/panka/OneDrive/Desktop/PS/MSCB_SmartPole_System_R1/Gateway_ESP32S3/GwNodeRegistry.cpp) on the Gateway and [PoleRegistrationClient.cpp](file:///c:/Users/panka/OneDrive/Desktop/PS/MSCB_SmartPole_System_R1/FieldPole_ESP32/PoleRegistrationClient.cpp) on each Field Pole.

### Capacity & Storage Bounds

| Registry Structure | Constant | Limit | Source |
| :--- | :--- | :--- | :--- |
| Managed Active Poles | `GW_MAX_MANAGED_POLES` (`MSCB_MAX_POLE_NODES`) | `50` | `GwConfig.h` |
| Pending Approval Queue | `GW_MAX_PENDING_REGISTRATIONS` | `16` | `GwNodeRegistry.h` |
| Permanent Revocation Records | `MSCB_MAX_REVOCATION_RECORDS` | `64` | `StorageTypes.h` |
| Temporarily Detached History | `GW_MAX_DETACHED_POLES` | `8` | `GwNodeRegistry.h` |
| Revoked Reappearance Trackers | `GW_MAX_REVOKED_INCIDENTS` | `16` | `GwNodeRegistry.h` |

---

## 2. Step-by-Step Lifecycle State Machines

### A. Discovery, Pending Approval & Two-Phase Handshake
1. **Unregistered Pole Join**: `PoleRegistrationClient::triggerRegistrationRequest()` fails closed when the MAC is invalid (`REG_ERR_INVALID_MAC`), LoRa radio is missing (`REG_ERR_RADIO_UNAVAILABLE`), authentication key is unprovisioned (`REG_ERR_AUTH_KEY_UNAVAILABLE`), or TX fails (`REG_ERR_TX_FAILED` with backoff).
2. **Gateway Pending Queue**: Valid join requests enqueue into `pending[]` (deduplicated by MAC so retries do not spam Telegram admins) and emit a single alert (`REG_RESP_PENDING_APPROVAL`).
3. **Mandatory Wizard Approval**: `GwNodeRegistry::approvePending()` enforces:
   - Provisioned HMAC key (`cmdSecurity.isKeyProvisioned()`).
   - MAC not currently revoked (`!isMacRevoked(mac)`).
   - Non-empty, non-duplicate Display Name (`isDisplayNameDuplicate()`) and Installation Location.
   - Parent eligibility validation (`isValidEligibleParent()`), preventing offline/cyclic parents.
   - Initial state is `POLE_STATUS_PENDING_ACK` (`regDeliveryState`), awaiting `PKT_HEARTBEAT` / first handshake confirmation.
4. **Pole Response Validation (`PoleRegistrationClient::handleRegisterResponse`)**:
   - Rejects responses if locally `REG_CLIENT_REVOKED_LOCKED` / `poleStorage.isRevokedLocked()`.
   - Verifies MAC match, non-zero matching `sessionToken`, request `nonce` ring correlation, HMAC-SHA256 tag (`verifyRegisterResponseAuth`), `networkKeyEpoch`, anti-replay status, and valid `assignedPoleId` / `assignedParent`.
   - Transitions Gateway pole record from `POLE_STATUS_PENDING_ACK` -> `POLE_STATUS_ACTIVE` upon `GwNodeRegistry::confirmPoleHandshake()`.

### B. Temporary Removal (Detach) vs. Permanent Revocation
- **Temporary Detach (`GwNodeRegistry::removePoleTemporarily`)**:
  - Migrates direct child poles to the removed pole's `primaryParent` via `removePoleAndMigrateChildren()`.
  - Saves atomic NVS checkpoint with rollback on failure (`Registry` A/B slots) and records metadata into `detachedHistory[]` (`DETACH_DELIVERY_PENDING` -> `DETACH_DELIVERY_CONFIRMED` on `confirmDetachDelivery()`).
  - Does **not** blacklist the MAC: the Field Pole executes `PoleRegistrationClient::handleDetachCommand()` (verifying `verifyDetachCommand()`, shutting down relays via `poleActuators.emergencyShutdownAll("GATEWAY_DETACHED")`, keeping `setRelaysLockedDisabled(true)`, sending signed `PKT_CMD_DETACH_ACK`, and calling `clearRegistration(false)` so future re-enrolment is allowed).
- **Permanent Revocation (`GwNodeRegistry::deleteAndRevokePoleEx`)**:
  - Fails safely if `revokedCount >= MSCB_MAX_REVOCATION_RECORDS` (`DELETE_ERR_REVOCATION_FULL`) instead of silently dropping records.
  - Appends CRC32-protected `PermanentRevocationRecord` (`REVOKE_DELIVERY_PENDING` -> `REVOKE_DELIVERY_SENT` -> `REVOKE_DELIVERY_CONFIRMED`), migrates children, clears feeder state, and preserves transient pending-revoke routing until ACK/unreachable (`confirmRevokeDelivery()`).
  - Atomic rollback restores `poles[]`, `activeCount`, `revoked[]`, and `revokedCount` if `saveRegistry()` fails.

### C. Authenticated Restore & Re-Authorization
1. Admin selects a permanently revoked MAC via `RST:SEL` / `RST:CONF` (calling `GwNodeRegistry::initiatePoleRestore()` with identity policy `RESTORE_POLICY_ALLOCATE_NEW_ID` or `RESTORE_POLICY_REUSE_FORMER_ID`, TTL default `300 s`).
2. `PoleRegistrationClient::handleRestoreChallenge()` verifies revocation state, LoRa readiness, optional `POLE_PHYSICAL_AUTH_PIN` (GPIO 39 jumper when enabled), `verifyRestoreChallenge()`, and anti-replay consumed token storage (`isRestoreChallengeConsumed`), then sends signed `PKT_CMD_RESTORE_ACK`.
3. Gateway completes verification (`completePoleRestore()`), marks the record `REVOKE_STATUS_UNREVOKED` / `RESTORE_STATUS_AUTHENTICATED`, and transmits `PKT_CMD_RESTORE_COMPLETE`.
4. `PoleRegistrationClient::handleRestoreComplete()` verifies `activeRestoreSession` / `activeRestoreNonce`, expiry window, and `verifyRestoreComplete()`, persists `markRestoreChallengeConsumed()`, locks relays OFF, clears local revoked lock, and resets identity to `REG_CLIENT_UNREGISTERED` for clean fresh discovery.

---

## 3. Automated Regression Coverage

Verified on host C++ simulation (`MSCB_SmartPole_System_R1/Tests/run_all_tests.ps1`):
- `test_r3_2_2_registration_telegram`: `112 PASSED, 0 FAILED` (Sections AG–AL covering fail-closed registration, wizard drafts, duplicate rejection, handshake transitions, and spam suppression).
- `test_r3_3_1_lifecycle`: `53 PASSED, 0 FAILED` (Temporary detach vs permanent revoke, child migration, 3-way restore challenge/ACK/complete, replay prevention).
- `test_r1_registration_and_revocation`: `23 PASSED, 0 FAILED`.
- **Hardware Gap**: Actual NVS power-loss interruption, physical GPIO39 jumper toggling, and live over-the-air 433 MHz multi-hop restore exchanges remain pending bench verification on physical ESP32/ESP32-S3 hardware.
