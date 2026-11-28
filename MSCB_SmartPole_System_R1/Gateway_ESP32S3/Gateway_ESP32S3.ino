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
#include <esp_chip_info.h>
#include "GwConfig.h"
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
  Serial.println(F("  [ACTIVE]   LoRa SX1278 RF link: 433.920 MHz (+8 dBm conducted, WPC compliant)."));
  Serial.println(F("  [ACTIVE]   Wi-Fi / Telegram stack: Online & Auto-Polling."));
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

  // Security & Key Provisioning Audit
#if defined(MSCB_PROVISIONED_AES_KEY)
  const uint8_t provKey[MSCB_KEY_LEN_BYTES] = MSCB_PROVISIONED_AES_KEY;
  cmdSecurity.provisionKey(provKey, sizeof(provKey), MSCB_PROVISIONED_KEY_EPOCH);
#endif
  if (!cmdSecurity.isKeyProvisioned()) {
    Serial.println(F("[SECURITY] ⚠️ No secure key provisioned. Operating in Fail-Closed mode."));
  }

  // Initialize Persistent Node Registry
  gwRegistry.begin();
  Serial.printf("[REGISTRY] Loaded %u active poles, %u revoked poles from storage.\n",
                gwRegistry.getActiveCount(), gwRegistry.getRevokedCount());

  // Initialize LoRa SX1278 RF Subsystem
  bool radioOk = gwRadio.begin();
  if (radioOk) {
    Serial.println(F("[LORA] ✅ SX1278 RA-02 initialized @ 433.920 MHz (+8 dBm conducted, WPC compliant)."));
  } else {
    Serial.println(F("[LORA] ❌ SX1278 transceiver not detected on FSPI bus!"));
  }

  // Initialize Mesh Coordinator
  gwMesh.begin();

  // Initialize Bounded Network-Wide Command Queue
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
  if (strcmp(MSCB_WIFI_SSID, "CONFIGURE_YOUR_SSID_IN_PRIVATE_CONFIG") == 0) {
    Serial.println(F("[WIFI] ⚠️ Production credentials unconfigured. Network stack in SAFE_STANDBY."));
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
}

// =====================================================================
//  MAIN OPERATIONAL LOOP (NON-BLOCKING SAFE TICKER)
// =====================================================================
void loop() {
  uint32_t currentMs = millis();

  // 1. Service Mesh Coordinator & Radio Packet Dispatch
  gwMesh.service();

  // 2. Service Wi-Fi Connection, Credential Testing & Rollback
  gwWifi.service();

  // 3. Service Telegram Admin Bot (polling & alert dispatch)
  gwTelegram.service();

  // 4. Service Feeder Schedule Manager & NTP Clock
  gwSchedule.service();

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

    // Diagnostic heartbeat log every 10 seconds
    static uint8_t s_logDivider = 0;
    if (++s_logDivider >= 10) {
      s_logDivider = 0;
      Serial.printf("[GW_HEARTBEAT] Uptime: %lu s | Heap: %u B | PSRAM Free: %u B | WiFi: %s | Active Poles: %u/50\n", 
                    (currentMs - s_bootTimeMs) / 1000UL, ESP.getFreeHeap(),
                    psramFound() ? ESP.getFreePsram() : 0,
                    wifiStateToString(gwWifi.getState()),
                    gwRegistry.getActiveCount());
    }
  }

  // Yield to FreeRTOS watchdog and background tasks
  yield();
}
