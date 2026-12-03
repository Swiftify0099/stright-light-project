# MSCB Smart Pole R3.4 — Modular Software Architecture

## 1. Design Objectives (Arduino IDE & Native C++ Compatible)

Arduino IDE compiles every `.cpp` and `.ino` inside a sketch folder flatly without subdirectory recursion, while copying shared headers/sources from `<Sketchbook>/libraries/MSCBShared`. R3.4 decomposes the monolithic Gateway firmware into cohesive single-responsibility modules inside `MSCB_SmartPole_System_R1/Gateway_ESP32S3/` while preserving clean Arduino compilation and zero shared-library bloat.

---

## 2. Gateway Tier Module Map (`Gateway_ESP32S3/` — 37 Files)

| Module Group | Files | Single Responsibility |
| :--- | :--- | :--- |
| **Sketch Entry & Config** | `Gateway_ESP32S3.ino`, `GwConfig.h`, `GwBoardPins.h`, `GwSecrets.h.example`, `GwTelegramCert.h` | Task scheduling, pin definitions, TLS root CA, config constants |
| **Audit & Event Ring** | `GwAuditLog.h/.cpp` | 32-entry structured circular log (`GW_AUD_INFO/WARN/ERROR`, categories `SYS/REG/CMD/ACK/FAULT/MESH/TIME/ADMIN`), Markdown report builder |
| **Command Subsystem** | `GwCommandTypes.h`, `GwCommandTargetResolver.h/.cpp`, `GwCommandEngine.h/.cpp`, `GwNetworkQueue.h/.cpp` | Authoritative 10-target resolver (`CMD_TARGET_*`), single-slot & bounded batch execution, ACK state classification, retry safety (`GW_CMD_MAX_RETRIES = 0`, `EMERGENCY_OFF` preemption), thin legacy facade |
| **Telegram Transport & Worker** | `GwTelegramBot.h/.cpp` | FreeRTOS Core 0 HTTP worker (`sendHttpTelegram`, `getUpdates`, `answerCallbackQuery`), RX/TX staging queues, allowlist enforcement, callback debounce & 2-step confirmation state machine, table-driven `handleCommand` / `handleCallback`, `serviceTrackedCommands` |
| **Telegram Helpers** | `GwTgParser.h/.cpp`, `GwTgMenuBuilder.h/.cpp` | UTF-8 validation & safe truncation, variation-selector stripping, Markdown escaping, 12-hex MAC parsing, 6-button inline keyboard builder & persistent reply keyboard builder |
| **Telegram Outbox Persistence** | `GwTgOutbox.cpp` | Dirty-masked NVS (`Namespace: mscb_tg_ob`) persistence for queued alerts, persistent `updateId`, token-change offset reset, grouped digest dispatch |
| **Telegram UI Screens** | `GwTgScreens.cpp` | 30+ interactive UI screen builders (`showMainMenu`, `showDashboard`, `showTopologyMenu`, `showSubGatewaysMenu`, `showSubGatewayDetail`, `showPolesMenu`, `showPoleDetail`, `showVoltageDashboard`, `showRegistrationsMenu`, `showWizardPrompt`, `showFeederScheduleMenu`, `showMeshTimeSync`, `showSettingsMenu`, etc.) + shared `appendPagedPoleRowsKb` |
| **Mesh, Registry & Services** | `GwRadioDriver.h/.cpp`, `GwMeshCoordinator.h/.cpp`, `GwNodeRegistry.h/.cpp`, `GwHeartbeatMonitor.h/.cpp`, `GwScheduleManager.h/.cpp`, `GwWiFiManager.h/.cpp`, `GwFirmwareManager.h/.cpp` | SX1278 LoRa driver, mesh routing/forwarding & 16-slot tracked commands (`releaseTrackedCommandSeq`), dual-slot NVS pole registry, offline/cascade monitoring, NTP+IST mesh time sync (`PKT_CMD_TIME_SYNC_ACK`), safe rollback Wi-Fi, ECDSA OTA |

---

## 3. Field Pole Tier Module Map (`FieldPole_ESP32/` — 25 Files)

| Module | Files | Single Responsibility |
| :--- | :--- | :--- |
| **Sketch & Config** | `FieldPole_ESP32.ino`, `PoleConfig.h`, `PoleBoardPins.h`, `PoleSecrets.h.example` | Setup/loop cooperative scheduler & pinout |
| **Radio & Mesh Routing** | `PoleRadioDriver.h/.cpp`, `PoleMeshRouter.h/.cpp` | SX1278 LoRa SPI driver, DAG parent selection, duplicate filter, hop-by-hop `hopAuthToken`, reverse route / descendant forwarding (`handleReceivedWireFrame`) |
| **Identity & Storage** | `PoleRegistrationClient.h/.cpp`, `PoleStorageManager.h/.cpp`, `PoleHeartbeatSender.h/.cpp` | 2-phase `JOIN_REQ`/`JOIN_ACCEPT` enrollment, signed detach/revoke/restore lock state, telemetry & state heartbeats |
| **Command & Relay Safety** | `PoleFeederManager.h/.cpp`, `PoleActuators.h/.cpp` | Auth/replay/expiry/time-sync gate, 6-feeder staggered control, `MSCB_RELAYS_LOCKED_DISABLED == 1` ON interlock, progression ACK uplink, optocoupler AUX & MCB feedback |
| **Time, Metrology & OTA** | `PoleTimeManager.h/.cpp`, `PoleMetrology.h/.cpp`, `PoleFirmwareManager.h/.cpp` | Signed `PKT_CMD_TIME_SYNC` verification & `PKT_CMD_TIME_SYNC_ACK` reply, ADS131M08 21-ch fail-closed metrology, ECDSA OTA verification |

---

## 4. Shared Protocol Library (`MSCBShared/` — 9 Files Fixed)

- `library.properties`, `BuildConfig.h`, `NetworkTypes.h`, `Protocol.h`, `StorageTypes.h`, `CommandSecurity.h/.cpp`, `ReplayProtection.h/.cpp`
- Synchronized into Arduino Sketchbook `libraries/MSCBShared/` via `MSCB_SmartPole_System_R1/scripts/install-mscbshared.ps1`.
