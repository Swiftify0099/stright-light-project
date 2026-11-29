# MSCB SMART POLE R3.3.1 — PHYSICAL HARDWARE VALIDATION CHECKLIST

**Boards Covered:**  
- **Gateway:** 1x DOIT ESP32-S3-WROOM N16R8 + SX1278 RA-02 (`GPIO 12/13/11/10/14/2`)  
- **Field Pole:** 1x Classic ESP32-WROOM-32 DevKit + SX1278 RA-02 (`GPIO 18/19/23/5/14/4`)  
**Relay Safety Rule:** Flash production build with default `MSCB_RELAYS_LOCKED_DISABLED = 1` first; **no 230/415 VAC mains may ever be connected during bench bring-up.**

---

## Phase A — Pre-Flash Desktop Verification

- [ ] Run `powershell -ExecutionPolicy Bypass -File .\MSCB_SmartPole_System_R1\scripts\install-mscbshared.ps1` and verify `9/9` files synced to Arduino `libraries/MSCBShared`.
- [ ] Populate local gitignored `Gateway_ESP32S3/GwSecrets.h` (private hotspot SSID/pass, **freshly rotated `@BotFather` token**, numeric admin Chat ID, 32-byte key + epoch) and identical 32-byte key + epoch in `FieldPole_ESP32/PoleSecrets.h`.
- [ ] Execute `python .\MSCB_SmartPole_System_R1\scripts\verify-keys.py` → must exit 0 (`[SUCCESS]` matching fingerprint, e.g. `FP-9E41`, non-example key).
- [ ] Flash ONLY `MSCB_SmartPole_System_R1/Gateway_ESP32S3/Gateway_ESP32S3.ino` (ESP32S3 Dev Module, 16M Flash, OPI PSRAM) to Gateway, and `MSCB_SmartPole_System_R1/FieldPole_ESP32/FieldPole_ESP32.ino` (ESP32 Dev Module, 4M Flash, PSRAM Disabled) to Field Pole. *(Never flash `Sender/` or `Resivers/`.)*

---

## Phase B — Bench Power-ON & Radio Bring-Up (`115200` baud Serial Monitor)

- [ ] **Gateway disconnected-radio check (optional fault test):** Boot Gateway briefly without SX1278 connected or with NSS disconnected → verify Serial shows `GATEWAY_LORA_DETECTED=NO ... Status=RADIO_FAULT` and Telegram `/status` clearly warns `RADIO_FAULT`, never falsely claiming LoRa online. Reconnect SX1278 (`3.3V`, GND, SCK=12, MISO=13, MOSI=11, NSS=10, RST=14, DIO0=2) and antenna before TX!
- [ ] **Gateway normal boot:** Verify `PSRAM Detected : YES`, `KEY_PROVISIONED=YES KEY_EPOCH=1 AUTH_STATUS=OK_PROVISIONED`, `GATEWAY_LORA_DETECTED=YES GATEWAY_LORA_RX_READY=YES GATEWAY_LORA_TX_READY=YES RegVer=0x12 Status=ONLINE_433_92MHZ`, and `WIFI_CONNECTED=YES`.
- [ ] **Field Pole safe boot:** Measure/verify relay outputs F1–F6 (`GPIO 26, 25, 27, 16, 17, 32`) are all **HIGH (relay coils OFF / de-energized)** from power-up onward. Verify `[SECURITY] KEY_PROVISIONED=YES KEY_EPOCH=1` with matching fingerprint, `FIELD_POLE_LORA_DETECTED=YES ... RegVer=0x12`, and non-zero hardware `[IDENTITY] Real Hardware MAC`.

---

## Phase C — Discovery, Pending Queue, Approval & Handshake

- [ ] Observe Field Pole Serial transition: `DISCOVERING_PARENT` → `READY_TO_REGISTER` → `REQUEST_TRANSMITTED` → `WAITING_FOR_GATEWAY` → `PENDING_APPROVAL`. Confirm `FIELD_POLE_PARENT_FOUND=YES` (`Par=0x0001`), `JoinTx=OK`, `Sess=OK Nonce=OK HMAC=OK`, and zero duplicate records in Gateway NVS (`Pending=1`).
- [ ] Observe Telegram bot sends **`🆕 NEW POLE REGISTRATION REQUEST`** with exact Pole MAC, RSSI, SNR, firmware version, requested parent, and timestamps.
- [ ] Tap **`Configure` / `REG:WIZ`**, enter `/reg_name <Name>`, `/reg_loc <Location>`, optional `/reg_gps <lat> <lon>`, and tap **`Approve` (`REG:CONFIRM`)**.
- [ ] Confirm Telegram Pole detail screen initially displays **`⏳ APPROVED_WAITING_ACK`** (not prematurely active).
- [ ] Wait `<= 5s` for Pole's first authenticated `PKT_HEARTBEAT_PING` → confirm Gateway Serial logs `[REGISTRY] 🤝 Pole 0x.... handshake confirmed -> POLE_STATUS_ACTIVE`, Field Pole Serial logs `[REGISTRATION] ✅ Gateway confirmed first authenticated heartbeat! Pole state is now REGISTERED.`, and Telegram screen refreshes to `ACTIVE` (`HB(TX>=1, ACK>=1)`).
- [ ] Power-cycle **Gateway**, then **Field Pole**, while registered → confirm both restore state cleanly from NVS and resume heartbeat without re-registration.

---

## Phase D — Temporary Remove, Re-Add, Permanent Revoke & Authenticated Restore

- [ ] Tap **Delete Pole** → verify **`Temporary Remove`** vs **`Permanent Revoke`** options appear cleanly.
- [ ] Select **`Temporary Remove` (`REM_CONFIRM`)** → confirm Field Pole receives `PKT_CMD_DETACH_POLE`, returns signed `DETACH_ACK`, keeps relays OFF, becomes `UNREGISTERED`, and **automatically re-discovers and re-appears** in Pending Registrations without being blacklisted.
- [ ] Re-approve the same Field Pole (`ACTIVE`), then execute **`Permanent Revoke` (`DEL_CONFIRM`)**:
  - Confirm Gateway records `DELIVERY_CONFIRMED` after signed `PKT_CMD_REVOKE_ACK`.
  - Reboot Field Pole → confirm `[REG_CLIENT] ⛔ Node is in persistent REVOKED_LOCKED state`, relays remain OFF, and normal `JOIN_REQ` is blocked on Gateway (`Reg=REVOKED_LOCKED`).
- [ ] Execute **Restore (`/revoked` → `RST:SEL` → `RST:CONF`)**:
  - Pick **Reuse Former ID** (or **Allocate New ID**) → confirm Gateway enters `REAUTHORIZATION_PENDING`.
  - Observe signed `PKT_ALERT_REVOKED_REAPPEAR → PKT_CMD_RESTORE_CHALLENGE → PKT_CMD_RESTORE_ACK → PKT_CMD_RESTORE_COMPLETE`.
  - Confirm Field Pole logs `[RESTORE] 🔓 Authenticated RESTORE_COMPLETE verified! Revoked lock cleared (relays LOCKED OFF). Restarting fresh registration.`
  - Approve again in Telegram and verify first heartbeat restores **`ACTIVE`** cleanly!
