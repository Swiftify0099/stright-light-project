/**
 * @file FieldPole_ESP32.ino
 * @brief MSCB Smart Pole System - Field Pole Node Controller Firmware (R3.2 Production Controller)
 * @version 1.0.0
 * 
 * Hardware Platform: Classic ESP32 ESP-WROOM-32 (30-pin / 38-pin DevKit)
 * Subsystems: SX1278 RA-02 433 MHz LoRa + 6 Feeder Relays + 21 Analog Channels (3x ADS131M08)
 * 
 * DESIGN CONSTRAINTS:
 * - Safe startup logic enabled: All relay outputs driven to OFF on the first clock cycles.
 * - All electrical switching outputs strictly locked in inactive/safe state by default.
 * - Hardware readiness diagnostic audit printed to Serial.
 * - Modular, independent compilation guaranteed.
 */

#include <Arduino.h>
#include <SPI.h>
#include <esp_chip_info.h>
#include "PoleConfig.h"
#include "PoleBoardPins.h"
#include "PoleActuators.h"
#include "PoleMetrology.h"
#include "PoleRadioDriver.h"
#include "PoleStorageManager.h"
#include "PoleMeshRouter.h"
#include "PoleRegistrationClient.h"
#include "PoleHeartbeatSender.h"
#include "PoleFeederManager.h"
#include "PoleFirmwareManager.h"
#include <CommandSecurity.h>
#if __has_include("PoleSecrets.h")
  #include "PoleSecrets.h"
#endif
#include "PoleTimeManager.h"

// =====================================================================
//  GLOBAL STATE & TIMING VARIABLES
// =====================================================================
static uint32_t    s_lastHeartbeatMs = 0;
static uint32_t    s_bootTimeMs = 0;
static bool        s_hardwareAuditPassed = false;
static const char* s_pinConfigSource = "DEFAULT_BOARD_PINS";
static bool        s_pinConfigValid = true;

// =====================================================================
//  SAFE DIAGNOSTIC SYSTEM BANNER
// =====================================================================
void printPoleDiagnosticBanner() {
  Serial.println(F("\n========================================================"));
  Serial.println(F("       MSCB SMART POLE & FEEDER AUTOMATION SYSTEM       "));
  Serial.println(F("       FIELD POLE CONTROLLER FIRMWARE (R3.2 PROD)       "));
  Serial.println(F("========================================================"));
  Serial.printf("Firmware Version : %d.%d.%d (%s)\n", 
                MSCB_FW_VERSION_MAJOR, MSCB_FW_VERSION_MINOR, MSCB_FW_VERSION_PATCH, MSCB_SYSTEM_CODENAME);
  Serial.printf("Build Target     : %s\n", MSCB_CURRENT_TARGET_NAME);
  Serial.printf("Default Node ID  : 0x%04X (%s)\n", POLE_DEFAULT_NODE_ADDRESS, POLE_DEFAULT_STRING_ID);
  Serial.printf("Feeder Relays    : %d Channels (All Locked INACTIVE)\n", POLE_NUM_FEEDERS);
  Serial.printf("Measurement Plan : %d Channels (18 Feeder Currents + 3 Bus Voltages)\n", POLE_TOTAL_MEASUREMENT_CH);
  Serial.println(F("--------------------------------------------------------"));
  
  // Chip & Memory Diagnostics
  esp_chip_info_t chipInfo;
  esp_chip_info(&chipInfo);
  Serial.printf("CPU Model        : ESP32 Classic (Cores: %d, Rev: %d)\n", chipInfo.cores, chipInfo.revision);
  Serial.printf("CPU Clock Freq   : %u MHz\n", getCpuFrequencyMhz());
  Serial.printf("Flash Chip Size  : %u MB (Speed: %u MHz)\n", 
                ESP.getFlashChipSize() / (1024 * 1024), ESP.getFlashChipSpeed() / 1000000);
  Serial.printf("Free Heap DRAM   : %u bytes\n", ESP.getFreeHeap());

  Serial.println(F("--------------------------------------------------------"));
  Serial.printf("Pin Config Source: %s (Validation: %s)\n",
                s_pinConfigSource, s_pinConfigValid ? "PASS" : "FAIL");
  Serial.println(F("ACTIVE RUNTIME HARDWARE PIN ALLOCATION (ESP32-WROOM-32):"));
  Serial.println(F("  [VSPI Bus & LoRa SX1278]:"));
  Serial.printf("    LoRa SCK     : GPIO %d (VSPI Native)\n", POLE_LORA_SCK_PIN);
  Serial.printf("    LoRa MISO    : GPIO %d (VSPI Native)\n", POLE_LORA_MISO_PIN);
  Serial.printf("    LoRa MOSI    : GPIO %d (VSPI Native)\n", POLE_LORA_MOSI_PIN);
  Serial.printf("    LoRa NSS / CS: GPIO %d (Runtime Active, 10k Pullup Required)\n", poleRadio.getNssPin());
  Serial.printf("    LoRa RESET   : GPIO %d (Runtime Active, LOW=Reset)\n", poleRadio.getRstPin());
  Serial.printf("    LoRa DIO0    : GPIO %d (Runtime Active IRQ)\n", poleRadio.getDio0Pin());
  Serial.println(F("  [6 Feeder Relays - Active Runtime Pin Mapping]:"));
  for (uint8_t i = 0; i < 6; ++i) {
    Serial.printf("    Feeder %d     : Board Pin %2d | Label %-4s | Active GPIO %2d (State: LOCKED OFF)\n",
                  i + 1, POLE_FEEDER_RELAY_PHYS_PINS[i], POLE_FEEDER_RELAY_LABELS[i],
                  poleActuators.getFeederPin(i));
  }
  Serial.println(F("    CRITICAL: Physical Pin 24 = Board Label D26 = GPIO 26. (GPIO 24 is NOT used!)"));
  Serial.println(F("  [Analog & Auxiliary Expansion - 74HC139 Decoder & MCP23S17]:"));
  Serial.printf("    Decoder /1E  : GPIO %d (Runtime Active LOW Enable)\n", poleMetrology.getDecoderEnablePin());
  Serial.printf("    Decoder A0   : GPIO %d (Runtime Address Bit 0)\n", poleMetrology.getDecoderA0Pin());
  Serial.printf("    Decoder A1   : GPIO %d (Runtime Address Bit 1)\n", poleMetrology.getDecoderA1Pin());
  Serial.println(F("    /1Y0 (0,0)   : ADS131M08 #1 CS (Feeders 1-3 Currents)"));
  Serial.println(F("    /1Y1 (0,1)   : ADS131M08 #2 CS (Feeders 4-5 Currents + Spare 1)"));
  Serial.println(F("    /1Y2 (1,0)   : ADS131M08 #3 CS (Feeder 6 + Bus V R/Y/B + Spares 2,3)"));
  Serial.println(F("    /1Y3 (1,1)   : MCP23S17 Daughterboard CS (6 MCB + 6 Contactor Aux Inputs)"));
  Serial.printf("    ADC SYNC     : GPIO %d (Runtime Simultaneous Conversion Sync)\n", poleMetrology.getAdcSyncPin());
  Serial.printf("    ADC 1 DRDY   : GPIO %d (Input-Only Pin)\n", poleMetrology.getAdcDrdyPin(0));
  Serial.printf("    ADC 2 DRDY   : GPIO %d (Input-Only Pin)\n", poleMetrology.getAdcDrdyPin(1));
  Serial.printf("    ADC 3 DRDY   : GPIO %d (Input-Only Pin)\n", poleMetrology.getAdcDrdyPin(2));
  Serial.printf("    GPIO39 Auth  : GPIO %d (Ext 10k Pull-up + 100nF RC + Active-LOW Jumper to GND)\n",
                POLE_PHYSICAL_AUTH_PIN);
  Serial.println(F("--------------------------------------------------------"));
  Serial.println(F("SAFETY INTERLOCK STATUS:"));
  Serial.printf("  [PROFILE]  Active Safety Profile : %s\n", poleActuators.getSafetyProfileName());
  Serial.printf("  [LOCK]     Relays Locked Disabled: %s\n",
                poleActuators.areRelaysLockedDisabled() ? "YES (FAIL-CLOSED)" : "UNLOCKED (LVDC ONLY)");
  Serial.printf("  [HW-EMER]  Hardware Relay Interlock: %s\n",
                poleActuators.isHardwareEmergencyInterlockImplemented() ? "IMPLEMENTED" : "NOT IMPLEMENTED");
  Serial.println(F("  [ENFORCED] All 6 Feeder Relay pins set to OFF at boot before peripheral init."));
  Serial.println(F("  [ENFORCED] Strapping Pin 12 detached from feeder relays."));
  Serial.println(F("========================================================\n"));
}

// =====================================================================
//  SAFE HARDWARE INITIALIZATION
// =====================================================================
void setup() {
  // CRITICAL SAFETY STEP 1: IMMEDIATELY DE-ASSERT ALL RELAY OUTPUTS!
  // Preload active-LOW OFF level BEFORE enabling output driver to prevent boot glitches.
  for (uint8_t i = 0; i < 6; ++i) {
    digitalWrite(POLE_FEEDER_RELAY_PINS[i], POLE_RELAY_OFF);
    pinMode(POLE_FEEDER_RELAY_PINS[i], OUTPUT);
    digitalWrite(POLE_FEEDER_RELAY_PINS[i], POLE_RELAY_OFF);
  }

  // Initialize Diagnostic Serial Port IMMEDIATELY after relay safe-OFF so all startup diagnostics are captured
  Serial.begin(MSCB_SERIAL_BAUD_RATE);
  delay(MSCB_DIAGNOSTIC_BANNER_DELAY_MS);

  // Initialize Persistent Storage early to check for saved hardware pin configurations
  poleStorage.begin();

  // Load and apply saved persistent pin configuration or safely fallback (Option A)
  PoleHardwarePinConfig activePinCfg;
  bool pinCfgLoaded = poleStorage.loadPinConfig(activePinCfg);
  if (pinCfgLoaded && validateHardwarePinConfig(activePinCfg)) {
    s_pinConfigSource = "NVS_STORED_PIN_CONFIG";
    s_pinConfigValid = true;
    Serial.println(F("[BOOT] Applying validated NVS hardware pin configuration (schema v2)..."));
  } else {
    s_pinConfigSource = "FACTORY_DEFAULT_FALLBACK";
    Serial.println(F("[BOOT] No valid saved pin configuration found. Falling back to default board pin mapping."));
    activePinCfg = getDefaultHardwarePinConfig();
    s_pinConfigValid = validateHardwarePinConfig(activePinCfg);
  }

  // Apply complete dynamic pin configuration to all subsystems BEFORE peripheral init
  if (!poleActuators.applyPinConfiguration(activePinCfg)) {
    s_pinConfigSource = "EMERGENCY_SAFE_FALLBACK";
    activePinCfg = getDefaultHardwarePinConfig();
    poleActuators.applyPinConfiguration(activePinCfg);
  }
  poleRadio.configurePins(activePinCfg.loraNssPin, activePinCfg.loraRstPin, activePinCfg.loraDio0Pin);
  poleMetrology.configurePins(activePinCfg.decoderEnablePin, activePinCfg.decoderA0Pin, activePinCfg.decoderA1Pin,
                              activePinCfg.adcSyncPin, activePinCfg.adcDrdyPins, activePinCfg.adcChannelMap);

  // Initialize and audit relay actuators WITHOUT overwriting applied pin configuration!
  poleActuators.init(false);
  bool diagOk = poleActuators.validateStartupState();

  // De-select LoRa Chip Select
  pinMode(poleRadio.getNssPin(), OUTPUT);
  digitalWrite(poleRadio.getNssPin(), HIGH);

  // Keep LoRa Reset HIGH (Inactive)
  pinMode(poleRadio.getRstPin(), OUTPUT);
  digitalWrite(poleRadio.getRstPin(), HIGH);

  // Initialize 74HC139 SPI Address Decoder & Deselect all SPI devices
  pinMode(poleMetrology.getDecoderEnablePin(), OUTPUT);
  pinMode(poleMetrology.getDecoderA0Pin(), OUTPUT);
  pinMode(poleMetrology.getDecoderA1Pin(), OUTPUT);
  poleSelectSpiDevice(POLE_SPI_DEV_DESELECT);

  // Initialize Metrology Subsystem (3x ADS131M08)
  SPI.begin(POLE_SPI_SCK_PIN, POLE_SPI_MISO_PIN, POLE_SPI_MOSI_PIN);
  bool metrologyOk = poleMetrology.begin();

  // Initialize SX1278 RA-02 LoRa Radio
  bool radioOk = poleRadio.begin();
  Serial.printf("[LORA] FIELD_POLE_LORA_DETECTED=%s FIELD_POLE_LORA_RX_READY=%s FIELD_POLE_LORA_TX_READY=%s RegVer=0x%02X\n",
                radioOk ? "YES" : "NO",
                poleRadio.isRxReady() ? "YES" : "NO",
                poleRadio.isTxReady() ? "YES" : "NO",
                poleRadio.getVersionRegister());

  // Initialize Mesh Time Synchronization Manager
  poleTimeMgr.begin();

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
#elif !__has_include("PoleSecrets.h")
  authStatusStr = "FAIL_CLOSED_NO_POLESECRETS_H";
#endif
  char keyFp[40];
  cmdSecurity.getKeyFingerprint(keyFp, sizeof(keyFp));
  Serial.printf("[SECURITY] KEY_PROVISIONED=%s KEY_EPOCH=%lu KEY_FINGERPRINT=%s AUTH_STATUS=%s\n",
                cmdSecurity.isKeyProvisioned() ? "YES" : "NO",
                (unsigned long)cmdSecurity.getActiveKeyEpoch(),
                keyFp,
                authStatusStr);

  // Initialize Registration Client BEFORE Mesh Router so real hardware MAC is available for ephemeral join ID!
  poleRegClient.begin();

  // Initialize Mesh Router
  poleMesh.begin();

  // Initialize Heartbeat Sender
  poleHeartbeat.begin();

  // Initialize Feeder Actuator & Feedback Manager
  poleFeederMgr.begin();

  // Optional Isolated LVDC Bench Relay Unlock via private PoleSecrets.h
#if defined(MSCB_BENCH_RELAY_UNLOCK) && (MSCB_BENCH_RELAY_UNLOCK == 1)
  if (diagOk && !poleStorage.isRevokedLocked()) {
    poleActuators.setBenchTestOverride(true);
    poleActuators.setRelaysLockedDisabled(false);
    poleFeederMgr.setBenchTestMode(true);
    Serial.println(F("[ACTUATOR] ⚠️ MSCB_BENCH_RELAY_UNLOCK=1 (PoleSecrets.h): JQC-3F relays UNLOCKED for LVDC bench testing (no GPIO39 jumper required)."));
  }
#endif

  // Initialize Firmware Manager
  poleFwMgr.init(10);

  // Configure Status LED
  pinMode(POLE_STATUS_LED_PIN, OUTPUT);
  digitalWrite(POLE_STATUS_LED_PIN, LOW);

  // Print diagnostic audit
  printPoleDiagnosticBanner();
  const uint8_t* mac = poleRegClient.getMacAddress();
  Serial.printf("[IDENTITY] Real Hardware MAC: %02X:%02X:%02X:%02X:%02X:%02X | Initial State: %s\n",
                mac[0], mac[1], mac[2], mac[3], mac[4], mac[5],
                regClientStateToString(poleRegClient.getState()));

  s_bootTimeMs = millis();
  s_lastHeartbeatMs = s_bootTimeMs;

  // Never mark hardwareAuditPassed unconditionally!
  if (!diagOk || poleActuators.getDriverState() == ACTUATOR_STATE_FAULT || !poleActuators.isGpio12Safe()) {
    s_hardwareAuditPassed = false;
    Serial.println(F("[SYSTEM_INIT] ❌ CRITICAL: Actuator hardware audit FAILED! System locked in FAULT state."));
  } else {
    s_hardwareAuditPassed = true;
    Serial.println(F("[SYSTEM_INIT] Field Pole initialized safely. Relays locked inactive."));
    if (!metrologyOk) {
      Serial.println(F("[SYSTEM_INIT] ⚠️ Metrology: ADS131M08 hardware absent. Zero-simulation enforced: ADC_NOT_CONNECTED."));
    }
  }

  // Execute post-boot OTA self-tests if pending verification
  poleFwMgr.performBootSelfTest(metrologyOk, radioOk);
}

// =====================================================================
//  MAIN OPERATIONAL LOOP (NON-BLOCKING SAFE TICKER)
// =====================================================================
void loop() {
  uint32_t currentMs = millis();

  // 1. Process Inbound LoRa Radio Packets & Multi-Hop Forwarding
  if (poleRadio.hasPacket()) {
    MeshWireFrame inFrame;
    int16_t rssi = 0;
    int8_t snr = 0;
    if (poleRadio.receivePacket(inFrame, rssi, snr)) {
      MeshWireFrame actionFrame;
      bool sendAction = false;
      bool forMe = poleMesh.handleReceivedWireFrame(inFrame, rssi, snr, actionFrame, sendAction);

      // Multi-Hop Packet Forwarding
      if (sendAction) {
        poleRadio.sendPacket(actionFrame);
      }

      // Local Packet Dispatch (only when packet targets this node or broadcast, not pure relay)
      if (forMe && (!sendAction || inFrame.header.dstAddress == MSCB_BROADCAST_NODE_ID)) {
        switch (inFrame.header.type) {
          case PKT_REGISTER_RESPONSE: {
            if (inFrame.header.payloadLen >= sizeof(PktRegisterResponsePayload)) {
              PktRegisterResponsePayload resp;
              memcpy(&resp, inFrame.payload, sizeof(PktRegisterResponsePayload));
              poleRegClient.handleRegisterResponse(resp);
            }
            break;
          }
          case PKT_HEARTBEAT_ACK: {
            if (inFrame.header.payloadLen >= sizeof(PktHeartbeatAckPayload)) {
              PktHeartbeatAckPayload ack;
              memcpy(&ack, inFrame.payload, sizeof(PktHeartbeatAckPayload));
              poleHeartbeat.handleHeartbeatAck(ack);
            }
            break;
          }
          case PKT_CMD_FEEDER_SWITCH: {
            if (inFrame.header.payloadLen >= sizeof(PktFeederCmdPayload)) {
              PktFeederCmdPayload cmd;
              memcpy(&cmd, inFrame.payload, sizeof(PktFeederCmdPayload));
              poleFeederMgr.processCommandPayload(cmd);
            }
            break;
          }
          case PKT_CMD_TIME_SYNC: {
            if (inFrame.header.payloadLen >= sizeof(PktTimeSyncPayload)) {
              PktTimeSyncPayload syncPkt;
              memcpy(&syncPkt, inFrame.payload, sizeof(PktTimeSyncPayload));
              poleTimeMgr.processTimeSyncPayload(syncPkt);
            }
            break;
          }
          case PKT_CMD_EMERGENCY_SHUTDOWN: {
            poleFeederMgr.emergencyShutdownAll("EMERGENCY_LORA_PKT");
            break;
          }
          case PKT_CMD_REVOKE_POLE: {
            if (inFrame.header.payloadLen >= sizeof(PktRevokeCmdPayload)) {
              PktRevokeCmdPayload rev;
              memcpy(&rev, inFrame.payload, sizeof(PktRevokeCmdPayload));

              CommandAuthResult authRes = cmdSecurity.verifyRevokeCommand(
                rev, poleStorage.getAssignedPoleId(),
                poleRegClient.getMacAddress(), poleTimeMgr.getCurrentEpoch()
              );

              if (authRes != AUTH_SUCCESS) {
                Serial.printf("[SECURITY] 🚨 PKT_CMD_REVOKE_POLE rejected: %s\n",
                              commandAuthResultToString(authRes));
                break;
              }

              Serial.printf("[REVOCATION] ⛔ Received authenticated REVOCATION from Gateway! Reason: %s\n", rev.reason);
              uint16_t prevPoleId = poleStorage.getAssignedPoleId();
              poleActuators.emergencyShutdownAll("GATEWAY_REVOCATION");
              poleActuators.setRelaysLockedDisabled(true);

              // Send signed REVOKE_ACK BEFORE clearing local routing/assigned ID identity
              PktRevokeAckPayload ack;
              memset(&ack, 0, sizeof(ack));
              memcpy(ack.macAddress, poleRegClient.getMacAddress(), 6);
              ack.poleId = prevPoleId;
              strncpy(ack.txId, rev.txId, sizeof(ack.txId) - 1);
              ack.status = 0; // SUCCESS_LOCKED
              uint32_t ep = poleTimeMgr.getCurrentEpoch();
              ack.timestamp = (ep >= 1700000000UL) ? ep : (millis() / 1000UL);
              cmdSecurity.computeRevokeAckAuth(ack, ack.authTag);
              poleMesh.sendUplinkPacket(PKT_CMD_REVOKE_ACK, (const uint8_t*)&ack, sizeof(PktRevokeAckPayload), PRIO_COMMAND);

              // Preserve recovery route & previous ID for future authenticated restore
              poleStorage.setLastRevokedPoleId(prevPoleId);
              poleStorage.setRevokedLocked(rev.reason);
              poleRegClient.clearRegistration(true);
              poleRegClient.setRevokedLockedState();
            }
            break;
          }
          case PKT_CMD_DETACH_POLE: {
            if (inFrame.header.payloadLen >= sizeof(PktDetachCmdPayload)) {
              PktDetachCmdPayload cmd;
              memcpy(&cmd, inFrame.payload, sizeof(PktDetachCmdPayload));
              poleRegClient.handleDetachCommand(cmd);
            }
            break;
          }
          case PKT_CMD_RESTORE_CHALLENGE: {
            if (inFrame.header.payloadLen >= sizeof(PktRestoreChallengePayload)) {
              PktRestoreChallengePayload chall;
              memcpy(&chall, inFrame.payload, sizeof(PktRestoreChallengePayload));
              poleRegClient.handleRestoreChallenge(chall);
            }
            break;
          }
          case PKT_CMD_RESTORE_COMPLETE: {
            if (inFrame.header.payloadLen >= sizeof(PktRestoreCompletePayload)) {
              PktRestoreCompletePayload comp;
              memcpy(&comp, inFrame.payload, sizeof(PktRestoreCompletePayload));
              poleRegClient.handleRestoreComplete(comp);
            }
            break;
          }
          case PKT_DIAG_PING: {
            uint8_t pongPayload[3];
            pongPayload[0] = (uint8_t)(rssi & 0xFF);
            pongPayload[1] = (uint8_t)((rssi >> 8) & 0xFF);
            pongPayload[2] = (uint8_t)snr;
            poleMesh.sendUplinkPacket(PKT_DIAG_PONG, pongPayload, sizeof(pongPayload), PRIO_NORMAL);
            break;
          }
          case PKT_DIAG_PONG: {
            Serial.printf("[DIAG] Received PONG from Gateway/Node 0x%04X (RSSI=%d dBm, SNR=%d dB)\n",
                          inFrame.header.srcAddress, (int)rssi, (int)snr);
            break;
          }
          default:
            break;
        }
      }
    }
  }

  // 2. Service Multi-Hop Mesh Router (parent discovery, failover, beacons)
  poleMesh.service();

  // 3. Service Registration Client (retry if unregistered)
  poleRegClient.service();

  // 4. Service Periodic Heartbeat Sender
  poleHeartbeat.service();

  // 5. Service Feeder Staggering Queue
  poleFeederMgr.service();

  // 6. Service Metrology Subsystem Watchdog & Freshness
  poleMetrology.service();

  // 7. Periodic Output Verification & Real Hardware Electrical Fault Reporting
  poleActuators.verifyAllOutputs();
  {
    static uint32_t s_lastVoltFaultMs = 0;
    static uint32_t s_lastCurrFaultMs = 0;
    static bool s_voltFaultLatched = false;
    static bool s_currFaultLatched = false;
    if (poleStorage.isRegistered() && poleMesh.isGatewayReachable()) {
      // Real Bus Voltage Fault (strictly ONLY when ADS131M08 channel is MEAS_VALID & calibrated)
      if (poleMetrology.getMeasurementValidity(1) == MEAS_VALID) {
        float vr = poleMetrology.getBusVoltageR();
        if (!isnan(vr) && (vr < POLE_MIN_VALID_VOLTAGE_V || vr > POLE_MAX_VALID_VOLTAGE_V)) {
          if (!s_voltFaultLatched || (uint32_t)(currentMs - s_lastVoltFaultMs) >= 60000UL) {
            s_voltFaultLatched = true;
            s_lastVoltFaultMs = currentMs;
            PktElectricalAlertPayload ev;
            memset(&ev, 0, sizeof(ev));
            ev.poleId = poleStorage.getAssignedPoleId();
            ev.alertCode = (vr > POLE_MAX_VALID_VOLTAGE_V) ? ELEC_ALERT_OVERVOLTAGE :
                           ((vr < 20.0f) ? ELEC_ALERT_BUS_VOLTAGE_LOSS : ELEC_ALERT_UNDERVOLTAGE);
            ev.feederMask = poleActuators.getActiveRelayMask();
            ev.busVoltageV = vr;
            ev.peakCurrentA = NAN;
            uint32_t ep = poleTimeMgr.getCurrentEpoch();
            ev.timestampSec = (ep >= 1700000000UL) ? ep : (currentMs / 1000UL);
            poleMesh.sendUplinkPacket(PKT_ALERT_VOLTAGE_FAULT, (const uint8_t*)&ev, sizeof(ev), PRIO_CRITICAL);
          }
        } else {
          s_voltFaultLatched = false;
        }
      }
      // Real Overcurrent Fault (strictly ONLY when CT channel is MEAS_VALID)
      uint8_t ocMask = 0;
      float peakI = 0.0f;
      for (uint8_t f = 0; f < 6; f++) {
        for (uint8_t ph = 0; ph < 3; ph++) {
          uint8_t lCh = (uint8_t)(4 + f * 3 + ph);
          if (poleMetrology.getMeasurementValidity(lCh) == MEAS_VALID) {
            float iVal = poleMetrology.getFeederCurrent(f, ph);
            if (!isnan(iVal) && iVal > POLE_OVERCURRENT_TRIP_A) {
              ocMask |= (1 << f);
              if (iVal > peakI) peakI = iVal;
            }
          }
        }
      }
      if (ocMask != 0) {
        if (!s_currFaultLatched || (uint32_t)(currentMs - s_lastCurrFaultMs) >= 60000UL) {
          s_currFaultLatched = true;
          s_lastCurrFaultMs = currentMs;
          PktElectricalAlertPayload ev;
          memset(&ev, 0, sizeof(ev));
          ev.poleId = poleStorage.getAssignedPoleId();
          ev.alertCode = ELEC_ALERT_OVERCURRENT;
          ev.feederMask = ocMask;
          ev.busVoltageV = poleMetrology.getBusVoltageR();
          ev.peakCurrentA = peakI;
          uint32_t ep = poleTimeMgr.getCurrentEpoch();
          ev.timestampSec = (ep >= 1700000000UL) ? ep : (currentMs / 1000UL);
          poleMesh.sendUplinkPacket(PKT_ALERT_OVERCURRENT, (const uint8_t*)&ev, sizeof(ev), PRIO_CRITICAL);
        }
      } else {
        s_currFaultLatched = false;
      }
    }
  }

  // 8. Periodic Heartbeat Status Flash (1 Hz non-blocking)
  if (currentMs - s_lastHeartbeatMs >= MSCB_STATUS_BLINK_INTERVAL_MS) {
    s_lastHeartbeatMs = currentMs;
    
    // Toggle Status LED
    digitalWrite(POLE_STATUS_LED_PIN, !digitalRead(POLE_STATUS_LED_PIN));

    // Diagnostic heartbeat log every 10 seconds
    static uint8_t s_logDivider = 0;
    if (++s_logDivider >= 10) {
      s_logDivider = 0;
      const uint8_t* mac = poleRegClient.getMacAddress();
      uint32_t bcnAgeMs = poleMesh.getLastBeaconAgeMs();
      Serial.printf("[POLE_DIAG] MAC=%02X:%02X:%02X:%02X:%02X:%02X | FW=%d.%d.%d | FIELD_POLE_LORA_DETECTED=%s FIELD_POLE_LORA_TX_READY=%s FIELD_POLE_PARENT_FOUND=%s\n",
                    mac[0], mac[1], mac[2], mac[3], mac[4], mac[5],
                    MSCB_FW_VERSION_MAJOR, MSCB_FW_VERSION_MINOR, MSCB_FW_VERSION_PATCH,
                    poleRadio.isDetected() ? "YES" : "NO",
                    poleRadio.isTxReady() ? "YES" : "NO",
                    (poleMesh.getPrimaryParent() != 0) ? "YES" : "NO");
      Serial.printf("[POLE_DIAG] KEY_PROVISIONED=%s KEY_EPOCH=%lu | Par=0x%04X Bkp=0x%04X Rank=%u Neighbors=%u BcnAgeMs=%lu RSSI=%d SNR=%d\n",
                    cmdSecurity.isKeyProvisioned() ? "YES" : "NO",
                    (unsigned long)cmdSecurity.getActiveKeyEpoch(),
                    poleMesh.getPrimaryParent(), poleMesh.getBackupParent(), poleMesh.getMyRank(),
                    poleMesh.getNeighborCount(), (unsigned long)bcnAgeMs,
                    poleRadio.getLastRssi(), poleRadio.getLastSnr());
      Serial.printf("[POLE_DIAG] Reg=%s Err=%s | JoinTx=%s (Attempts=%lu LastMs=%lu) | Resp=%s Sess=%s Nonce=%s HMAC=%s | HB(TX=%lu,ACK=%lu) | Rev=%s Reauth=%s | ADC=%s\n",
                    regClientStateToString(poleRegClient.getState()),
                    regFailReasonToString(poleRegClient.getLastError()),
                    poleRegClient.wasLastJoinTxOk() ? "OK" : "FAIL",
                    (unsigned long)poleRegClient.getJoinTxAttempts(),
                    (unsigned long)poleRegClient.getLastRequestMs(),
                    poleRegClient.getLastResponseResultStr(),
                    poleRegClient.wasLastSessionMatchOk() ? "OK" : "NO",
                    poleRegClient.wasLastNonceMatchOk() ? "OK" : "NO",
                    poleRegClient.wasLastHmacMatchOk() ? "OK" : "NO",
                    (unsigned long)poleHeartbeat.getHeartbeatsSent(),
                    (unsigned long)poleHeartbeat.getAcksReceived(),
                    poleStorage.isRevokedLocked() ? "YES" : "NO",
                    poleRegClient.getReauthStateStr(),
                    poleMetrology.areAllAdcsDetected() ? "3_CHIPS_OK" : "ADC_NOT_CONNECTED");
    }
  }

  // Yield to FreeRTOS watchdog and background tasks
  yield();
}
