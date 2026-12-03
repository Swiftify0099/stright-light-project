# MSCB SMART POLE R3.3.1 — SX1278 RADIO & RF DIAGNOSTICS REPORT

**Modules Repaired:**  
- `MSCB_SmartPole_System_R1/Gateway_ESP32S3/GwRadioDriver.h`, `GwRadioDriver.cpp`  
- `MSCB_SmartPole_System_R1/FieldPole_ESP32/PoleRadioDriver.h`, `PoleRadioDriver.cpp`  
- `MSCB_SmartPole_System_R1/Gateway_ESP32S3/Gateway_ESP32S3.ino`, `GwTelegramBot.cpp`  
- `MSCB_SmartPole_System_R1/FieldPole_ESP32/FieldPole_ESP32.ino`  

---

## 1. Hardware Pin & SPI Bus Mapping Verified

| Parameter | Gateway (`ESP32-S3-WROOM N16R8`) | Field Pole (`Classic ESP32-WROOM-32`) | Match Requirement |
|---|---|---|---|
| **SPI Bus** | FSPI (`loraSpi(FSPI)`) | VSPI (`SPI`) | Independent HW SPI buses |
| **SCK** | `GPIO 12` | `GPIO 18` | Exact board match |
| **MISO** | `GPIO 13` | `GPIO 19` | Exact board match |
| **MOSI** | `GPIO 11` | `GPIO 23` | Exact board match |
| **NSS / CS** | `GPIO 10` | `GPIO 5` (10k pull-up) | CS HIGH before SPI TX/RX |
| **RESET** | `GPIO 14` | `GPIO 14` | Active LOW 10ms pulse, then HIGH |
| **DIO0** | `GPIO 2` | `GPIO 4` | `INPUT` + `REG_IRQ_FLAGS` fallback |

---

## 2. Identical RF Air Settings Confirmed Across Gateway, Field Pole & `BuildConfig.h`

| Parameter | `MSCBShared/BuildConfig.h` Constant | SX1278 Register Programmed | Value |
|---|---|---|---|
| **Frequency** | `MSCB_LORA_FREQ_HZ = 433920000UL` | `FRF = 0x6C 0x7A 0xE1` | **433.920 MHz** |
| **Bandwidth** | `MSCB_LORA_BANDWIDTH_HZ = 125000UL` | `RegModemConfig1 = 0x72` | **125 kHz** (Explicit header) |
| **Spreading Factor** | `MSCB_LORA_SPREADING_FACTOR = 10` | `RegModemConfig2 = 0xA4` | **SF10** (HW Payload CRC ON) |
| **Coding Rate** | `MSCB_LORA_CODING_RATE = 5` | `RegModemConfig1` bit `[3:1]` | **CR 4/5** |
| **LowDataRateOptimize** | — | `RegModemConfig3 = 0x0C` | **LowDataRateOptimize + AGC Auto ON** |
| **Preamble** | `MSCB_LORA_PREAMBLE_LEN = 8` | `RegPreambleLsb = 0x08` | **8 symbols** |
| **Sync Word** | `MSCB_LORA_SYNC_WORD = 0x12` | `RegSyncWord = 0x12` | **Private Sync Word `0x12`** |
| **TX Power** | `MSCB_LORA_TX_POWER_DBM = 8` | `RegPaConfig = 0x86` | **+8 dBm PA_BOOST** (WPC G.S.R. 347(E)) |
| **Protocol** | `MSCB_PROTOCOL_VERSION = 0x02` | Frame Header Magic `MS` | **23-byte `MeshPacketHeader` + CRC-16 CCITT** |

---

## 3. SX1278 Driver Hardening Fixes Implemented (`GwRadioDriver.cpp` & `PoleRadioDriver.cpp`)

1. **Cold Boot Hardware Detection (`#if defined(ARDUINO)`):**  
   Constructors initialize `radioDetected(false), rxReady(false), txReady(false), lastVersionReg(0x00)` on actual ESP32 firmware builds so real hardware never falsely assumes radio presence before `begin()` verifies SPI `REG_VERSION == 0x12` (`lastVersionReg`). Host unit builds (`#else`) retain test compatibility unless mocked unavailable.
2. **FSK → LoRa Sleep Transition Fix (`begin()`):**  
   Per SX1278 datasheet, bit 7 (`LongRangeMode`) can only be changed while in Sleep mode. Both drivers now write `MODE_LOW_FREQ_ON | MODE_SLEEP` first, then `setModeSleep()`, read back `REG_OP_MODE` checking `MODE_LONG_RANGE_MODE`, retry `MODE_SLEEP` fallback if needed, and return `false` (`RADIO_FAULT`) if `REG_FRF_MSB != 0x6C` or `REG_SYNC_WORD != MSCB_LORA_SYNC_WORD`.
3. **DIO0 Polling Fallback (`hasPacket()`):**  
   Checks `digitalRead(DIO0) == HIGH` AND adds a non-blocking **5 ms `REG_IRQ_FLAGS` (`0x40` `IRQ_RX_DONE_MASK`) polling fallback** (incrementing `dio0FallbackHits`) so loose or unrouted `DIO0` wiring does not drop every incoming LoRa packet.
4. **TX IRQ Hygiene & Recovery:**  
   `sendPacket()` maps `REG_DIO_MAPPING_1 = 0x40` (`TxDone`), clears `REG_IRQ_FLAGS_MASK = 0x00` and `REG_IRQ_FLAGS = 0xFF` *before* switching to `MODE_TX`, bounds `TxDone` wait at 2000ms (marking `txReady = false` & `txFailures++` on timeout), and restores `MODE_RX_CONTINUOUS` (`REG_DIO_MAPPING_1 = 0x00`).
5. **LF RSSI & Negative SNR Formula:**  
   Applies SX1278 low-frequency (< 525 MHz) offset `-164 + rawRssi`, adding negative signed `packetSnr / 4` adjustment when `packetSnr < 0`.
6. **Non-Blocking Radio Recovery (`reinitIfUnavailable(5000)`):**  
   Called periodically by `GwMeshCoordinator::service()` and `PoleRegistrationClient::service()` when radio initialization previously failed or `TX_DONE` timed out.

---

## 4. Honest Status Reporting (No False ONLINE State)

Both Serial diagnostics (`[GW_DIAG]` every 10s in `Gateway_ESP32S3.ino`, `[POLE_DIAG]` every 10s in `FieldPole_ESP32.ino`) and Gateway Telegram screens (`showMainMenu`, `showDashboard`, `/status`) report separate independent flags:
- Gateway: `WIFI_CONNECTED`, `GATEWAY_LORA_DETECTED` (`YES` or **`RADIO_FAULT`**), `GATEWAY_LORA_RX_READY`, `GATEWAY_LORA_TX_READY`, `RegVer=0x..`, LoRa TX/RX/CRC/Valid/Invalid/HMAC/Dup/RegRetry/HbTimeout counters, plus `KEY_PROVISIONED` and `KEY_EPOCH`.
- Field Pole: `FIELD_POLE_LORA_DETECTED`, `FIELD_POLE_LORA_TX_READY`, `FIELD_POLE_PARENT_FOUND`, `KEY_PROVISIONED`, `KEY_EPOCH`, `Par`/`Bkp`/`Rank`/`Neighbors`/`BcnAgeMs`/`RSSI`/`SNR`, `Reg`/`Err`/`JoinTx`/`Resp`/`Sess`/`Nonce`/`HMAC`/`HB(TX,ACK)`/`Rev`/`Reauth`/`ADC`.
