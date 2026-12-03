# MSCB Smart Pole R3.4 — Physical Hardware Bench Commissioning Checklist

> [!CAUTION]
> Keep `MSCB_RELAYS_LOCKED_DISABLED == 1` in `BuildConfig.h` during all initial communication, RF, sensor, and GPIO checks. Never bypass external interlocks or apply 230V/415V AC mains until all LVDC steps below pass without anomalies.

---

## 1. Pre-Flash Checks & Key Provisioning

1. Copy `Gateway_ESP32S3/GwSecrets.h.example` -> `Gateway_ESP32S3/GwSecrets.h` and `FieldPole_ESP32/PoleSecrets.h.example` -> `FieldPole_ESP32/PoleSecrets.h` (both gitignored).
2. Populate matching Wi-Fi SSID/password, Telegram Bot Token, authorized numeric admin Chat ID(s), `MSCB_PROVISIONED_AES_KEY` (32 unique random bytes, NOT example key), and matching `MSCB_PROVISIONED_KEY_EPOCH`.
3. Run:
   ```powershell
   powershell -ExecutionPolicy Bypass -File "MSCB_SmartPole_System_R1\scripts\install-mscbshared.ps1"
   python MSCB_SmartPole_System_R1\scripts\verify-keys.py
   ```
   Verify `[SUCCESS] Provisioning validated` with matching `FP-xxxx` fingerprint and `Key Epoch`.

---

## 2. Verified Hardware Pinout Check Before Power-On

### Main Gateway (`GwBoardPins.h` — ESP32-S3 N16R8)
- SX1278 LoRa SPI (FSPI): `SCK=GPIO12`, `MISO=GPIO13`, `MOSI=GPIO11`, `NSS=GPIO10`, `RST=GPIO14`, `DIO0=GPIO2`, `DIO1=GPIO1`.
- Diagnostic LEDs: `GW_STATUS_LED_PIN=GPIO21`, `GW_RGB_WS2812_PIN=GPIO48`.
- **Forbidden Pins Verified Unused**: `GPIO26..37` (Octal Flash/PSRAM), `GPIO19..20` (USB), `GPIO43..44` (UART0).

### Field Pole (`PoleBoardPins.h` — ESP32-WROOM-32 30-Pin DevKit)
- SX1278 LoRa SPI (VSPI): `SCK=GPIO18`, `MISO=GPIO19`, `MOSI=GPIO23`, `NSS=GPIO5`, `RST=GPIO14`, `DIO0=GPIO4`.
- 74HC139 SPI Decoder: `/1E=GPIO13`, `A0=GPIO21`, `A1=GPIO22` -> `/1Y0` ADC1, `/1Y1` ADC2, `/1Y2` ADC3, `/1Y3` MCP23S17.
- ADS131M08 Sync/Interrupts: `SYNC=GPIO33`, `DRDY1=GPIO34`, `DRDY2=GPIO35`, `DRDY3=GPIO36`.
- Six Feeder Relays (Active-LOW, safe HIGH on boot): `F1=GPIO26 (D26)`, `F2=GPIO25 (D25)`, `F3=GPIO27 (D27)`, `F4=GPIO16 (RX2)`, `F5=GPIO17 (TX2)`, `F6=GPIO32 (D32)`.
- Commissioning Jumper (`POLE_PHYSICAL_AUTH_PIN=GPIO39`): External `10 kΩ` pull-up to `+3.3V`, `1 kΩ` series resistor, `100 nF` cap to GND (fail-closed HIGH when open, active-LOW when shorted).

---

## 3. Non-Destructive Bench Bring-Up Sequence (LVDC Only)

1. **Diagnostic Sketches First**:
   - Flash `Tests/HardwareTests/HardwareTests.ino` and `Tests/ProtocolTests/ProtocolTests.ino` at `115200` baud; verify all 6 relay pins read `HIGH (SAFE OFF)` and SPI CS lines de-select cleanly.
2. **Flash Authoritative Production Firmware**:
   - Flash `Gateway_ESP32S3/Gateway_ESP32S3.ino` (`ESP32S3 Dev Module`, `Flash: 16MB`, `PSRAM: OPI PSRAM`).
   - Flash `FieldPole_ESP32/FieldPole_ESP32.ino` (`ESP32 Dev Module`, `Flash: 4MB`, `PSRAM: Disabled`).
3. **Gateway Network & Telegram Verification**:
   - Confirm Wi-Fi connection, NTP time acquisition, and `/start` / 6-button Main Menu delivery in authorized Telegram chat.
   - Verify unknown numeric chat IDs are blocked cleanly.
4. **Single-Pole Enrollment & Time Sync**:
   - Power 1 Field Pole (LVDC only). Confirm single `NEW POLE REGISTRATION REQUEST` Telegram notification.
   - Complete wizard (`/pending` -> Display Name + Location -> Parent -> Approve) and verify `POLE_STATUS_ACTIVE` handshake transition.
   - Trigger Mesh Time Sync (`TIMESYNC:EXEC`) and verify `PKT_CMD_TIME_SYNC_ACK` increments ack count.
5. **Production Lock & Multi-Hop Verification**:
   - With `MSCB_RELAYS_LOCKED_DISABLED == 1`, send Feeder ON and confirm Telegram reports `FEEDER_ACK_REJECTED_LOCKED` (relay coil remains de-energized).
   - Bring up a 2nd Field Pole routed through Pole 1 (`parentId != 0x0001`), verify hop-by-hop forwarding, reverse ACK delivery, `SUBGW_EXEC:` (local) vs `SUBTREE_EXEC:` (full subtree), and `EMERG:EXEC`.
6. **Sensor, Detach, Revoke & Restore Verification**:
   - Inspect live Metrology & Feeder screens to verify unavailable sensors show explicit `SENSOR UNAVAILABLE` / `FEEDBACK NOT CONNECTED` (no synthetic fake readings) and connected calibrated ADS131M08 / MCP23S17 channels report real hardware values.
   - Exercise temporary remove (`REM_`), verify re-enrolment succeeds; exercise permanent revoke (`REV_`), verify locked rejection; exercise `RST:CONF` restore challenge -> ACK -> complete flow.
7. **Controlled Relay Commissioning (Authorised Bench / LVDC Only)**:
   - Only when physically isolated and ready for contactor coil testing under site SOP, follow `BuildConfig.h` LVDC commissioning macros on controlled test hardware, verify coil actuation + MCP23S17 aux feedback, then re-lock production builds as required before field mains cut-in.
