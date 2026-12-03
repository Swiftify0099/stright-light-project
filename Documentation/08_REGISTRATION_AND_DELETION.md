# 08 — MSCB Smart Pole Automation System: Dynamic Registration & Deletion Engine

**Document ID**: MSCB-DOC-08  
**Classification**: Device Lifecycle & Access Control  
**Firmware Baseline**: Gateway `GW_V10` / Field Pole `POLE_V10`  
**Date**: November 2026  
**Status**: Authoritative Handover Documentation  

---

## 1. Dynamic Node Registration Workflow

To eliminate hardcoded node lists and simplify field commissioning, new field poles undergo a dynamic zero-touch discovery and administrative authorization protocol:

```mermaid
sequenceDiagram
    autonumber
    participant Node as New Field Pole (ESP32)
    participant Parent as Neighbor Relay Node
    participant GW as Master Gateway (ESP32-S3)
    actor Admin as Telegram Administrator

    Note over Node: State: DISCOVERING (Relays Locked Inactive)
    Node->>Parent: Broadcast JOIN_REQ (Hardware MAC, Nonce, HMAC)
    Parent->>GW: Forward Multi-Hop JOIN_REQ (Link RSSI/SNR)
    Note over GW: Validate HMAC & Nonce; Check Blacklist
    GW->>Admin: Telegram Alert: "🆕 New Pole Detected! MAC: A4:CF:12:..."
    Note over Admin: Admin presses [Approve] button in Telegram
    Admin->>GW: Telegram Callback: REG_APPROVE:A4CF12...
    Note over GW: Assign Unique Logical ID: POLE-0005 & FDR-0025..0030
    GW->>Parent: Unicast JOIN_ACCEPT (Logical ID, Mesh Key, Feeder Mask)
    Parent->>Node: Deliver JOIN_ACCEPT
    Note over Node: Persist ID & Keys to NVS; Transition to ACTIVE
    Note over Node: Relays Unlocked; Telemetry Cadence Starts
    Node->>GW: Telemetry Beacon (Initial 21-Channel Readings)
    GW->>Admin: Telegram Confirmation: "✅ Pole POLE-0005 Active!"
```

---

## 2. Dynamic ID Allocation & Feeder Naming

When an administrator approves a node in Telegram, the Gateway executes automated logical ID generation:

1. **Pole Logical ID Generation**:
   - Sequential, zero-padded identifier: `POLE-0001` through `POLE-0050`.
   - Guaranteed collision-free across restarts via persistent NVS tracking.
2. **Feeder Identifier Allocation**:
   - Each pole is automatically provisioned with 6 logical feeders:
     $$\text{Feeder ID Base} = (Node\_Index - 1) \times 6 + 1$$
     $$\text{Feeder IDs} = \text{FDR-}(Base) \dots \text{FDR-}(Base + 5)$$
   - For example, `POLE-0002` receives `FDR-0007` through `FDR-0012`.
3. **Capacity Ceiling Enforcement**:
   - The Gateway strictly enforces a 50-node limit (`MAX_NODES = 50`).
   - If a 51st unprovisioned node attempts registration, the Gateway rejects the request with code `REG_ERR_CAPACITY_FULL` and alerts the administrator.

---

## 3. Node Deletion & Two-Phase Persistent Revocation Engine (R2 Release)

When a pole is decommissioned, physically damaged, or suspected of compromise, an administrator executes permanent deletion from Telegram. In the R2 firmware release, this engine operates as a strictly transactional, fail-safe Two-Phase Commit with full rollback protection:

### 3.1 Two-Phase Transactional Deletion Flow

```mermaid
sequenceDiagram
    autonumber
    actor Admin as Telegram Administrator
    participant TG as Gateway Telegram Bot
    participant Reg as GwNodeRegistry
    participant Mesh as GwMeshCoordinator
    participant Pole as Field Pole Node
    participant Child as Downstream Children

    Admin->>TG: Command: /delete_<poleId>
    TG->>Admin: Confirmation Dialog: "⚠️ Confirm permanent deletion?"
    Admin->>TG: Command: /confirm_delete_<poleId>
    TG->>Reg: deleteAndRevokePoleEx(poleId, adminId, reason)
    
    Note over Reg: 1. Validate Target Pole exists in Active Registry
    Note over Reg: 2. Check Capacity (Capacity: 64 records)
    Note over Reg: If full -> Return DELETE_ERR_REVOCATION_FULL (ACTIVE POLE PRESERVED!)
    Note over Reg: 3. Take Staged Snapshot of Registry State
    Note over Reg: 4. Create PermanentRevocationRecord with CRC32
    Note over Reg: 5. Remove Target from Active Array
    Note over Reg: 6. Migrate Downstream Children to Gateway (Rank 1)
    Note over Reg: 7. Atomic Commit to NVS (Schema V2 with CRC32)
    Note over Reg: If NVS Write Fails -> ROLLBACK to Snapshot!

    Reg-->>TG: DELETE_SUCCESS (Transaction Committed)
    TG->>Mesh: sendRevokeCommand(poleId, mac, txId, reason)
    Mesh->>Pole: LoRa Downlink: PKT_CMD_REVOKE_POLE
    Note over Pole: 1. De-energize all 6 relay coils immediately
    Note over Pole: 2. Store REG_CLIENT_REVOKED_LOCKED in NVS
    Note over Pole: 3. Stop periodic heartbeat transmission
    Pole-->>Mesh: LoRa Uplink: PKT_CMD_REVOKE_ACK
    TG->>Admin: Telegram Alert: "✅ POLE Deleted & Permanently Revoked in NVS!"
```

### 3.2 Permanent Revocation Blacklist & Capacity Safeguards
1. **64-Record Revocation Capacity**:
   - `MSCB_MAX_REVOCATION_RECORDS` is set to **64**, exceeding the 50 active pole network capacity.
   - **Zero Silent Dropping**: The Gateway never silently evicts, overwrites, or purges existing revocations.
   - **Capacity Guard**: If the revocation list reaches capacity (64), subsequent deletion requests are rejected with `DELETE_ERR_REVOCATION_FULL`. The active pole is **NOT** deleted.
2. **Two-Phase Commit & Rollback**:
   - State changes are persisted to NVS namespace `mscb_reg` with Schema V2.
   - If any Preferences write (`putBytes`, `putUChar`, `putUInt`) fails, the active, revoked, and pending arrays immediately roll back to their pre-transaction snapshot.
3. **Child Route Migration**:
   - Downstream children with the deleted pole as `primaryParent` or `backupParent` are automatically re-routed to the Master Gateway (`MSCB_GATEWAY_NODE_ID`, Rank 1).
4. **Pending Queue Durability**:
   - Pending registration entries are committed to NVS (`mscb_reg`) with discovery metadata (MAC, RSSI, SNR, FW version, parent).
   - If the Gateway reboots while nodes are pending approval, the entire queue is restored upon restart.
5. **Telegram Queue Pagination**:
   - The Telegram interface displays pending devices in paginated pages with one-click `[✅ Approve]` and `[❌ Reject]` controls.

### 3.3 Revoked Pole Reappearance Detection & Re-Authorization (R3.3.1 Update)
1. **Temporary Remove vs Permanent Revoke (`DEL_PROMPT`)**:
   - **Temporary Remove (`REM_CONFIRM`)**: Detaches an active pole cleanly (`PKT_CMD_DETACH_POLE` / signed `PKT_CMD_DETACH_ACK`), preserves history in NVS (`mscb_detached`), migrates dependent child routes, and keeps its MAC **NOT** blacklisted so re-enrolment works immediately.
   - **Permanent Revoke (`DEL_CONFIRM`)**: Appends the MAC to the NVS blacklist (`mscb_reg`), dispatches `PKT_CMD_REVOKE_POLE`, waits for signed `PKT_CMD_REVOKE_ACK` (`DELIVERY_CONFIRMED`) or marks `UNREACHABLE` on retry timeout.
2. **Field Pole Persistent Revocation (`REG_CLIENT_REVOKED_LOCKED`)**:
   - The Field Pole stores `reg_st = REG_CLIENT_REVOKED_LOCKED` in NVS.
   - Upon reboot, it detects its revoked state, forces all 6 relay outputs (`GPIO 26,25,27,16,17,32`) safely OFF (`HIGH`), and suppresses normal heartbeat and `JOIN_REQ` broadcasts.
   - It transmits a signed `PKT_ALERT_REVOKED_REAPPEAR` packet (direct or multi-hop).
3. **Gateway Security Alert**:
   - When the Gateway detects a revoked MAC attempting a join, heartbeat, or reappear frame, it rejects normal access (`REG_RESP_REJECTED_REVOKED`), keeps the blacklist intact, and alerts the Telegram admin (`/revoked`).
4. **Explicit Administrative Authenticated Restore (`RST:SEL` / `RST:CONF`)**:
   - Admin uses `/revoked` or `/restore_<MAC>` -> confirmation prompt showing former Pole ID, MAC, revocation reason, and delivery status.
   - Admin picks Identity Policy: **Reuse Former ID (if free)** or **Allocate New ID** -> Gateway enters `REAUTHORIZATION_PENDING` and issues a one-time cryptographic `PKT_CMD_RESTORE_CHALLENGE` (bound to MAC, session token, key epoch, nonce, and expiry epoch).
   - Field Pole verifies the challenge (plus optional GPIO39 physical window if `MSCB_ENFORCE_PHYSICAL_REAUTH_PIN` is defined), responds with signed `PKT_CMD_RESTORE_ACK`, receives signed `PKT_CMD_RESTORE_COMPLETE`, clears its local revoked lock + NVS replay guard while keeping relays OFF, and starts fresh authenticated registration (`PENDING_APPROVAL` -> Approval -> First Heartbeat -> `ACTIVE`).
5. **16-State Field Pole Client Machine**:
   - Complete R3.3.1 states: `UNREGISTERED`, `RADIO_INITIALIZING`, `RADIO_UNAVAILABLE`, `DISCOVERING_PARENT`, `READY_TO_REGISTER`, `REQUEST_TRANSMITTED`, `WAITING_FOR_GATEWAY`, `PENDING_APPROVAL`, `APPROVAL_RECEIVED`, `WAITING_FOR_HANDSHAKE` (Gateway shows `APPROVED_WAITING_ACK` until first verified `PKT_HEARTBEAT_PING`), `REGISTERED` (`ACTIVE`), `REGISTRATION_ERROR`, `REJECTED`, `REVOKED_LOCKED`, `REAUTHORIZE_PENDING`, `REAUTHENTICATING`.

### 3.4 Telegram Bot Revocation Commands Summary
| Command | Parameter | Permission | Function |
| :--- | :--- | :---: | :--- |
| `/delete_<id>` | Pole ID (e.g. `2`) | Admin Only | Initiates two-step deletion dialog |
| `/confirm_delete_<id>`| Pole ID (e.g. `2`) | Admin Only | Executes transactional deletion & revocation |
| `/revoked` | None | Admin Only | Lists all currently revoked hardware MACs and reasons |
| `/restore_<mac>` | 12 Hex Chars | Admin Only | Prompts for confirmation to un-revoke hardware MAC |
| `/confirm_restore_<mac>`| 12 Hex Chars | Admin Only | Re-authorizes hardware and clears blacklist in NVS |
