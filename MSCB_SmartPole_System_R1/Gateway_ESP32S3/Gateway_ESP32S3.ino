/**
 * @file Gateway_ESP32S3.ino
 * @brief MSCB Smart Pole System - Main Gateway Controller Firmware (R3.2 Production Controller)
 * @version 1.0.0
 * 
 * Hardware Platform: ESP32-S3-WROOM-1/2 N16R8 DOIT Dual Type-C Development Board
 * Subsystems: SX1278 RA-02 433 MHz LoRa + Wi-Fi + Telegram Bot Architecture
 * 
 * DESIGN CONSTRAINTS:
 * - Safe startup logic enabled.
 * - All electrical switching outputs strictly disabled.
 * - Hardware readiness diagnostic audit printed to Serial.
 * - Modular, independent compilation guaranteed.
 */

#include <Arduino.h>
#include <SPI.h>
#include <WiFi.h>
#if __has_include(<FFat.h>)
  #include <FFat.h>
#endif
#include <esp_chip_info.h>
#include <esp_task_wdt.h>
#if __has_include(<esp_idf_version.h>)
  #include <esp_idf_version.h>
#endif
#include "GwConfig.h"

// Increase loopTask stack from default 8192 to 16384 bytes for Telegram JSON + LoRa + NVS/FFat safety margin
SET_LOOP_TASK_STACK_SIZE(16384);

static void initGatewayLoopWatchdog(uint32_t timeoutSec) {
#if defined(ESP_IDF_VERSION_MAJOR) && (ESP_IDF_VERSION_MAJOR >= 5)
  esp_task_wdt_config_t cfg = {};
  cfg.timeout_ms = timeoutSec * 1000UL;
  cfg.idle_core_mask = 0;
  cfg.trigger_panic = true;
  if (esp_task_wdt_reconfigure(&cfg) == ESP_ERR_INVALID_STATE) {
    esp_task_wdt_init(&cfg);
  }
#else
  esp_task_wdt_init(timeoutSec, true);
#endif
  if (esp_task_wdt_status(NULL) != ESP_OK) {
    esp_task_wdt_add(NULL);
  }
}
#include "GwBoardPins.h"
#include "GwRadioDriver.h"
#include "GwNodeRegistry.h"
#include "GwMeshCoordinator.h"
#include "GwHeartbeatMonitor.h"
#include "GwWiFiManager.h"
#include "GwTelegramBot.h"
#include "GwFirmwareManager.h"
#include "GwScheduleManager.h"
#include "GwNetworkQueue.h"
#include "GwCommandEngine.h"
#include "GwAuditLog.h"
#include <CommandSecurity.h>

// =====================================================================
//  GLOBAL STATE & TIMING VARIABLES
// =====================================================================
static uint32_t s_lastHeartbeatMs = 0;
static uint32_t s_lastHealthCheckMs = 0;
static uint32_t s_bootTimeMs = 0;
static bool     s_hardwareAuditPassed = false;

// =====================================================================
//  SAFE DIAGNOSTIC SYSTEM BANNER
// =====================================================================
void printGatewayDiagnosticBanner() {
  Serial.println(F("\n========================================================"));
  Serial.println(F("       MSCB SMART POLE & FEEDER AUTOMATION SYSTEM       "));
  Serial.println(F("       MAIN GATEWAY CONTROLLER FIRMWARE (R3.2 PROD)     "));
  Serial.println(F("========================================================"));
  Serial.printf("Firmware Version : %d.%d.%d (%s)\n", 
                MSCB_FW_VERSION_MAJOR, MSCB_FW_VERSION_MINOR, MSCB_FW_VERSION_PATCH, MSCB_SYSTEM_CODENAME);
  Serial.printf("Build Target     : %s\n", MSCB_CURRENT_TARGET_NAME);
  Serial.printf("System Node ID   : 0x%04X (%s)\n", GW_NODE_ADDRESS, GW_STRING_ID);
  Serial.printf("Max Network Scale: %d Field Pole Nodes\n", GW_MAX_MANAGED_POLES);
  Serial.println(F("--------------------------------------------------------"));
  
  // Chip & Memory Diagnostics
  esp_chip_info_t chipInfo;
  esp_chip_info(&chipInfo);
  Serial.printf("CPU Model        : ESP32-S3 (Cores: %d, Rev: %d)\n", chipInfo.cores, chipInfo.revision);
  Serial.printf("CPU Clock Freq   : %u MHz\n", getCpuFrequencyMhz());
  Serial.printf("Flash Chip Size  : %u MB (Speed: %u MHz)\n", 
                ESP.getFlashChipSize() / (1024 * 1024), ESP.getFlashChipSpeed() / 1000000);
  Serial.printf("Free Heap DRAM   : %u bytes\n", ESP.getFreeHeap());

  // PSRAM Verification (N16R8 has 8MB Octal PSRAM)
  if (psramFound()) {
    Serial.printf("PSRAM Detected   : YES (Total: %u KB, Free: %u KB)\n", 
                  ESP.getPsramSize() / 1024, ESP.getFreePsram() / 1024);
  } else {
    Serial.println(F("PSRAM Detected   : NOT DETECTED (Check Tools -> PSRAM: 'OPI PSRAM')"));
  }

  Serial.println(F("--------------------------------------------------------"));
  Serial.println(F("HARDWARE PIN ALLOCATION (ESP32-S3 N16R8):"));
  Serial.printf("  LoRa SCK       : GPIO %d (FSPI Native IOMUX)\n", GW_LORA_SCK_PIN);
  Serial.printf("  LoRa MISO      : GPIO %d (FSPI Native IOMUX)\n", GW_LORA_MISO_PIN);
  Serial.printf("  LoRa MOSI      : GPIO %d (FSPI Native IOMUX)\n", GW_LORA_MOSI_PIN);
  Serial.printf("  LoRa NSS / CS  : GPIO %d (FSPI Native IOMUX)\n", GW_LORA_NSS_PIN);
  Serial.printf("  LoRa RESET     : GPIO %d\n", GW_LORA_RST_PIN);
  Serial.printf("  LoRa DIO0 (IRQ): GPIO %d\n", GW_LORA_DIO0_PIN);
  Serial.printf("  Status LED     : GPIO %d\n", GW_STATUS_LED_PIN);
  Serial.println(F("FORBIDDEN PINS (Octal PSRAM / Flash): GPIO 26 - 37 [LOCKED]"));
  Serial.println(F("RESERVED USB PINS                   : GPIO 19, 20 [USB-CDC/JTAG]"));
  Serial.println(F("--------------------------------------------------------"));
  Serial.println(F("SAFETY INTERLOCK STATUS:"));
  Serial.println(F("  [ENFORCED] All electrical switching outputs are LOCKED INACTIVE."));
  Serial.println(F("  [ENFORCED] High-voltage relay drivers: NONE on Gateway."));
  Serial.println(F("  [CONFIG]   LoRa SX1278 RF link: 433.920 MHz, BW 125kHz, SF10, CR4/5 (+8 dBm, Sync 0x12)."));
  Serial.println(F("  [CONFIG]   Wi-Fi / Telegram stack: Configured (connection status checked after init)."));
  Serial.println(F("========================================================\n"));
}

// =====================================================================
//  SAFE HARDWARE INITIALIZATION
// =====================================================================
void setup() {
  // Initialize Diagnostic Serial Port
  Serial.begin(MSCB_SERIAL_BAUD_RATE);
  
  // Provide safe startup settling delay for power rails and USB-CDC enumeration
  delay(MSCB_DIAGNOSTIC_BANNER_DELAY_MS);

  // Configure Status LED in safe initial state (OFF)
  pinMode(GW_STATUS_LED_PIN, OUTPUT);
  digitalWrite(GW_STATUS_LED_PIN, LOW);

  // Configure LoRa Control Pins in safe high-impedance / inactive states
  // Keep NSS HIGH (de-selected) to prevent SPI bus contention
  pinMode(GW_LORA_NSS_PIN, OUTPUT);
  digitalWrite(GW_LORA_NSS_PIN, HIGH);

  // Keep LoRa RESET pin HIGH (inactive)
  pinMode(GW_LORA_RST_PIN, OUTPUT);
  digitalWrite(GW_LORA_RST_PIN, HIGH);

  // Configure DIO0 as floating input
  pinMode(GW_LORA_DIO0_PIN, INPUT);

  // Print diagnostic audit
  printGatewayDiagnosticBanner();

  // Initialize Firmware Lifecycle & OTA Manager
  gwFwMgr.init(10);

  // Security & Key Provisioning Audit (Fail-Closed on missing, invalid-length, or example key!)
  const char* authStatusStr = "FAIL_CLOSED_MISSING_KEY";
#if defined(MSCB_PROVISIONED_AES_KEY) && defined(MSCB_PROVISIONED_KEY_EPOCH)
  static const uint8_t provKey[] = MSCB_PROVISIONED_AES_KEY;
  static_assert(sizeof(provKey) == MSCB_KEY_LEN_BYTES, "MSCB_PROVISIONED_AES_KEY must be exactly 32 bytes");
  if (cmdSecurity.provisionKey(provKey, sizeof(provKey), MSCB_PROVISIONED_KEY_EPOCH)) {
  #if !defined(MSCB_ALLOW_EXAMPLE_KEY_TEST)
    if (cmdSecurity.isUsingExampleKey()) {
      cmdSecurity.revokeKey();
      authStatusStr = "FAIL_CLOSED_EXAMPLE_KEY_REJECTED";
    } else {
      authStatusStr = "OK_PROVISIONED";
    }
  #else
    authStatusStr = "OK_TEST_KEY";
  #endif
  } else {
    authStatusStr = "FAIL_CLOSED_INVALID_KEY";
  }
#elif !__has_include("GwSecrets.h")
  authStatusStr = "FAIL_CLOSED_NO_GWSECRETS_H";
#endif
  char keyFp[40];
  cmdSecurity.getKeyFingerprint(keyFp, sizeof(keyFp));
  Serial.printf("[SECURITY] KEY_PROVISIONED=%s KEY_EPOCH=%lu KEY_FINGERPRINT=%s AUTH_STATUS=%s\n",
                cmdSecurity.isKeyProvisioned() ? "YES" : "NO",
                (unsigned long)cmdSecurity.getActiveKeyEpoch(),
                keyFp,
                authStatusStr);

  // Initialize Persistent Node Registry
  gwRegistry.begin();
  Serial.printf("[REGISTRY] Loaded %u active poles, %u pending, %u revoked poles from storage.\n",
                gwRegistry.getActiveCount(), gwRegistry.getPendingCount(), gwRegistry.getRevokedCount());

  // Initialize LoRa SX1278 RF Subsystem
  bool radioOk = gwRadio.begin();
  Serial.printf("[LORA] GATEWAY_LORA_DETECTED=%s GATEWAY_LORA_RX_READY=%s GATEWAY_LORA_TX_READY=%s RegVer=0x%02X Status=%s\n",
                radioOk ? "YES" : "NO",
                gwRadio.isRxReady() ? "YES" : "NO",
                gwRadio.isTxReady() ? "YES" : "NO",
                gwRadio.getVersionRegister(),
                radioOk ? "ONLINE_433_92MHZ" : "RADIO_FAULT");
  if (!radioOk) {
    Serial.println(F("[LORA] 🚨 RADIO_FAULT: SX1278 transceiver not detected on FSPI bus! LoRa mesh offline."));
  }

  // Initialize Audit Log, Mesh Coordinator & Authoritative Command Engine
  gwAuditLog.begin();
  gwMesh.begin();
  gwCmdEngine.begin();
  gwNetworkQueue.begin();

  // Initialize Heartbeat & Offline Monitor
  gwHeartbeat.begin();

  // Initialize Wi-Fi Manager
  gwWifi.begin();

  // Initialize Telegram Bot Interface
  gwTelegram.begin();

  // Initialize Feeder Schedule & NTP Time Synchronization Manager
  gwSchedule.begin();

  // Network Interface Readiness Check
  if (strlen(MSCB_WIFI_SSID) == 0 || strcmp(MSCB_WIFI_SSID, "YOUR_WIFI_SSID") == 0) {
    Serial.println(F("[WIFI] ⚠️ Production credentials unconfigured in local GwSecrets.h. Network stack in SAFE_STANDBY."));
  }

  s_bootTimeMs = millis();
  s_lastHeartbeatMs = s_bootTimeMs;
  s_lastHealthCheckMs = s_bootTimeMs;

  // Never mark hardwareAuditPassed unconditionally! Check actual PSRAM and memory health
  bool psramOk = psramFound();
  if (!psramOk) {
    s_hardwareAuditPassed = false;
    Serial.println(F("[SYSTEM_INIT] ❌ CRITICAL: PSRAM hardware not detected! N16R8 Octal PSRAM required."));
  } else {
    s_hardwareAuditPassed = true;
    Serial.println(F("[SYSTEM_INIT] Gateway initialized successfully in SAFE_STANDBY mode."));
  }

  // Execute post-boot OTA self-tests if pending verification
  gwFwMgr.performBootSelfTest(psramOk, radioOk);

  // Arm 15-second FreeRTOS Task Watchdog on Core 1 loopTask
  initGatewayLoopWatchdog(15);
}

// =====================================================================
//  MAIN OPERATIONAL LOOP (NON-BLOCKING SAFE TICKER)
// =====================================================================
void loop() {
  esp_task_wdt_reset();
  uint32_t currentMs = millis();

  // Attempt bounded LoRa transceiver recovery if SPI/IRQ state dropped
  gwRadio.reinitIfUnavailable(30000UL);

  // 1. Service Mesh Coordinator & Radio Packet Dispatch
  gwMesh.service();

  // 2. Service Wi-Fi Connection, Credential Testing & Rollback
  gwWifi.service();

  // 3. Service Telegram Admin Bot (polling & alert dispatch)
  gwTelegram.service();

  // 4. Service Feeder Schedule Manager, Command Engine & NTP Clock
  gwSchedule.service();
  gwNetworkQueue.service();

  // 5. Periodic Pole Heartbeat & Offline State Check (every 5 seconds)
  if (currentMs - s_lastHealthCheckMs >= 5000) {
    s_lastHealthCheckMs = currentMs;
    uint32_t checkEpoch = gwSchedule.isTimeSynced()
                              ? gwSchedule.getEpoch()
                              : (uint32_t)(currentMs / 1000UL);
    gwHeartbeat.checkHealth(checkEpoch);
  }

  // 5. Periodic Heartbeat Status Flash (1 Hz non-blocking)
  if (currentMs - s_lastHeartbeatMs >= MSCB_STATUS_BLINK_INTERVAL_MS) {
    s_lastHeartbeatMs = currentMs;
    
    // Toggle Status LED
    digitalWrite(GW_STATUS_LED_PIN, !digitalRead(GW_STATUS_LED_PIN));

    // Diagnostic heartbeat & Phase 10 telemetry log every 10 seconds
    static uint8_t s_logDivider = 0;
    if (++s_logDivider >= 10) {
      s_logDivider = 0;
      Serial.printf("[GW_DIAG] Uptime=%lus Heap=%uB MinHeap=%uB StackFree=%uW PSRAM=%uB | WIFI_CONNECTED=%s (%s) | GATEWAY_LORA_DETECTED=%s RX_READY=%s TX_READY=%s RegVer=0x%02X Status=%s\n",
                    (currentMs - s_bootTimeMs) / 1000UL, ESP.getFreeHeap(),
                    ESP.getMinFreeHeap(),
                    (unsigned)uxTaskGetStackHighWaterMark(NULL),
                    psramFound() ? ESP.getFreePsram() : 0,
                    gwWifi.isConnected() ? "YES" : "NO",
                    wifiStateToString(gwWifi.getState()),
                    gwRadio.isDetected() ? "YES" : "NO",
                    gwRadio.isRxReady() ? "YES" : "NO",
                    gwRadio.isTxReady() ? "YES" : "NO",
                    gwRadio.getVersionRegister(),
                    gwRadio.isDetected() ? "LORA_OK" : "RADIO_FAULT");
      Serial.printf("[GW_DIAG] LoRa RX=%lu TX=%lu CRC_Err=%lu LastRSSI=%d LastSNR=%d | ValidPkt=%lu InvalidPkt=%lu HmacFail=%lu Dup=%lu RegRetry=%lu HbTimeout=%lu\n",
                    (unsigned long)gwRadio.getPacketsRx(),
                    (unsigned long)gwRadio.getPacketsTx(),
                    (unsigned long)gwRadio.getCrcErrors(),
                    gwRadio.getLastRssi(),
                    gwRadio.getLastSnr(),
                    (unsigned long)gwMesh.getValidPacketsCount(),
                    (unsigned long)gwMesh.getInvalidPacketsCount(),
                    (unsigned long)gwMesh.getHmacFailureCount(),
                    (unsigned long)gwMesh.getDuplicatesSuppressed(),
                    (unsigned long)gwMesh.getRegResponseRetryCount(),
                    (unsigned long)gwMesh.getHandshakeTimeoutCount());
      Serial.printf("[GW_DIAG] KEY_PROVISIONED=%s KEY_EPOCH=%lu | Active=%u/50 Pending=%u Revoked=%u PendingRestore=%u Detached=%u\n",
                    cmdSecurity.isKeyProvisioned() ? "YES" : "NO",
                    (unsigned long)cmdSecurity.getActiveKeyEpoch(),
                    gwRegistry.getActiveCount(),
                    gwRegistry.getPendingCount(),
                    gwRegistry.getRevokedCount(),
                    gwRegistry.getPendingRestoreCount(),
                    gwRegistry.getDetachedCount());
      const TgDiagCounters &tg = gwTelegram.getDiagnostics();
      Serial.printf("[TG_DIAG] Online=%s Workers=%lu | Upd(rx=%lld acc=%lld proc=%lld) | Q(rx=%u/%u tx=%u/%u) | Cb(ans=%lu/%lu unauth=%lu unk=%lu) | TxKb(ok=%lu fail=%lu inv=%lu) | Err(api=%lu b400=%lu c409=%lu r429=%lu rxOv=%lu txOv=%lu)\n",
                    gwTelegram.isWorkerOnline() ? "YES" : "NO",
                    (unsigned long)tg.activePollingWorkers,
                    (long long)gwTelegram.getLastReceivedUpdateId(),
                    (long long)gwTelegram.getLastAcceptedUpdateId(),
                    (long long)gwTelegram.getLastProcessedUpdateId(),
                    (unsigned)gwTelegram.getRxQueuePendingCount(),
                    (unsigned)gwTelegram.getRxStagingPendingCount(),
                    (unsigned)gwTelegram.getTxQueuePendingCount(),
                    (unsigned)gwTelegram.getTxStagingPendingCount(),
                    (unsigned long)tg.callbackAnswerOkCount,
                    (unsigned long)tg.callbackAnswerFailCount,
                    (unsigned long)tg.unauthorizedCallbackCount,
                    (unsigned long)tg.unknownCallbackCount,
                    (unsigned long)tg.successfulKeyboardSends,
                    (unsigned long)tg.failedKeyboardSends,
                    (unsigned long)tg.invalidMarkupCount,
                    (unsigned long)tg.apiErrorCount,
                    (unsigned long)tg.badRequest400Count,
                    (unsigned long)tg.conflict409Count,
                    (unsigned long)tg.rateLimit429Count,
                    (unsigned long)tg.rxQueueOverflowCount,
                    (unsigned long)tg.txQueueOverflowCount);
    }
  }

  // Yield to FreeRTOS watchdog and background tasks
  yield();
}
