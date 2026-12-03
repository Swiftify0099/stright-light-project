/**
 * @file PoleFeederManager.cpp
 * @brief MSCB Smart Pole Node - Six-Feeder Command & Auxiliary Feedback Manager Implementation
 * @version 1.0.0
 */

#include "PoleFeederManager.h"
#include "PoleMetrology.h"
#include "PoleTimeManager.h"
#if defined(ARDUINO)
  #include <SPI.h>
#endif
#include <math.h>
#include <string.h>

PoleFeederManager poleFeederMgr;

// MCP23S17 SPI Register Map
#define MCP23S17_IODIRA   0x00
#define MCP23S17_IODIRB   0x01
#define MCP23S17_IOCON    0x0A
#define MCP23S17_GPPUA    0x0C
#define MCP23S17_GPPUB    0x0D
#define MCP23S17_GPIOA    0x12
#define MCP23S17_GPIOB    0x13
#define MCP23S17_OLATA    0x14
#define MCP23S17_OLATB    0x15

PoleFeederManager::PoleFeederManager() :
  benchTestMode(false),
  auxHardwareDetected(false),
#if !defined(ARDUINO)
  simAuxMask(0),
  simMcbMask(0),
#endif
  pendingStaggerMask(0),
  pendingStaggerAction(0),
  lastStaggerStepMs(0),
  activeCommandSeq(0),
  lastMcbAlertMask(0),
  lastMcbAlertMs(0),
  lastWeldedAlertMask(0),
  lastWeldedAlertMs(0),
  lastCoilFailAlertMask(0),
  lastCoilFailAlertMs(0),
  voltFaultLatched(false),
  lastVoltFaultCode(0),
  lastVoltFaultPhaseMask(0),
  lastVoltFaultMs(0),
  currFaultLatched(false),
  lastOcAlertMask(0),
  lastCurrFaultMs(0)
{
}

void PoleFeederManager::resetSupervisionState() {
  lastMcbAlertMask = 0;
  lastMcbAlertMs = 0;
  lastWeldedAlertMask = 0;
  lastWeldedAlertMs = 0;
  lastCoilFailAlertMask = 0;
  lastCoilFailAlertMs = 0;
  voltFaultLatched = false;
  lastVoltFaultCode = 0;
  lastVoltFaultPhaseMask = 0;
  lastVoltFaultMs = 0;
  currFaultLatched = false;
  lastOcAlertMask = 0;
  lastCurrFaultMs = 0;
}

#if defined(ARDUINO)
/** Write a single MCP23S17 register inside an SPI Mode 0 transaction. */
static void mcpWriteReg(uint8_t reg, uint8_t val) {
  SPI.beginTransaction(SPISettings(4000000, MSBFIRST, SPI_MODE0));
  poleSelectSpiDevice(POLE_SPI_DEV_MCP23S17);
  SPI.transfer(0x40); // Opcode Write (A2=A1=A0=0)
  SPI.transfer(reg);
  SPI.transfer(val);
  poleSelectSpiDevice(POLE_SPI_DEV_DESELECT);
  SPI.endTransaction();
}

/** Read a single MCP23S17 register inside an SPI Mode 0 transaction. */
static uint8_t mcpReadReg(uint8_t reg) {
  SPI.beginTransaction(SPISettings(4000000, MSBFIRST, SPI_MODE0));
  poleSelectSpiDevice(POLE_SPI_DEV_MCP23S17);
  SPI.transfer(0x41); // Opcode Read (A2=A1=A0=0)
  SPI.transfer(reg);
  uint8_t val = SPI.transfer(0x00);
  poleSelectSpiDevice(POLE_SPI_DEV_DESELECT);
  SPI.endTransaction();
  return val;
}
#endif

bool PoleFeederManager::detectMcp23s17() {
#if defined(ARDUINO)
  // Step 1: Write verification pattern 0x55 to GPPUA
  mcpWriteReg(MCP23S17_GPPUA, 0x55);

  // Step 2: Read back to confirm physical presence on SPI bus
  uint8_t readback = mcpReadReg(MCP23S17_GPPUA);

  if (readback == 0x55) {
    auxHardwareDetected = true;

    // Step 3: Configure Port A (MCB aux) and Port B (Contactor aux) as inputs
    mcpWriteReg(MCP23S17_IODIRA, 0xFF);
    mcpWriteReg(MCP23S17_IODIRB, 0xFF);

    // Step 4: Enable internal 100k pull-ups on all input pins
    mcpWriteReg(MCP23S17_GPPUA, 0xFF);
    mcpWriteReg(MCP23S17_GPPUB, 0xFF);

    Serial.println(F("[FEEDER_MGR] ✅ MCP23S17 I/O Expander verified on SPI bus (Pull-ups active)."));
    return true;
  }
#endif
  auxHardwareDetected = false;
  return false;
}

bool PoleFeederManager::begin() {
  resetSupervisionState();
#if !defined(ARDUINO)
  simAuxMask = 0;
  simMcbMask = 0;
#endif
  detectMcp23s17();
  return true;
}

uint8_t PoleFeederManager::readContactorAuxMask() {
  if (!auxHardwareDetected) return 0;
#if defined(ARDUINO)
  uint8_t portb = mcpReadReg(MCP23S17_GPIOB);
  // Active-Low: 100k pull-up to 3.3V (Open = HIGH, Closed/Engaged = LOW)
  return ((~portb) & 0x3F);
#else
  return (simAuxMask & 0x3F);
#endif
}

uint8_t PoleFeederManager::readMcbTripMask() {
  if (!auxHardwareDetected) return 0;
#if defined(ARDUINO)
  uint8_t porta = mcpReadReg(MCP23S17_GPIOA);
  // Active-Low: Pulled HIGH normally; Contact to GND when tripped = LOW
  return ((~porta) & 0x3F);
#else
  return (simMcbMask & 0x3F);
#endif
}

ContactorState PoleFeederManager::getContactorState(uint8_t feederId1Based) {
  if (!auxHardwareDetected) return CONTACTOR_UNAVAILABLE;
  if (feederId1Based < 1 || feederId1Based > 6) return CONTACTOR_UNKNOWN;
  uint8_t mask = readContactorAuxMask();
  return (mask & (1 << (feederId1Based - 1))) ? CONTACTOR_CLOSED : CONTACTOR_OPEN;
}

McbState PoleFeederManager::getMcbState(uint8_t feederId1Based) {
  if (!auxHardwareDetected) return MCB_UNAVAILABLE;
  if (feederId1Based < 1 || feederId1Based > 6) return MCB_UNKNOWN;
  uint8_t mask = readMcbTripMask();
  return (mask & (1 << (feederId1Based - 1))) ? MCB_TRIPPED : MCB_HEALTHY;
}

void PoleFeederManager::sendAckUplink(uint8_t feederId, uint32_t seqNumber, FeederCommandAckState ackState) {
  PktFeederAckPayload ack;
  ack.poleId = poleStorage.getAssignedPoleId();
  ack.feederId = feederId;
  ack.sequenceNumber = seqNumber;
  ack.ackState = ackState;
  ack.currentRelayMask = poleActuators.getActiveRelayMask();
  ack.currentAuxMask = readContactorAuxMask();
  ack.currentMcbMask = readMcbTripMask();
  ack.auxFeedbackValid = auxHardwareDetected ? 1 : 0;
  ack.mcbStatusValid = auxHardwareDetected ? 1 : 0;

  poleMesh.sendUplinkPacket(PKT_CMD_FEEDER_ACK, (const uint8_t*)&ack, sizeof(PktFeederAckPayload), PRIO_COMMAND);
}

FeederCommandAckState PoleFeederManager::executeFeederSwitch(uint8_t feederId1Based, uint8_t action) {
  if (feederId1Based < 1 || feederId1Based > 6) {
    return FEEDER_ACK_REJECTED_FAULT;
  }
  uint8_t chIdx = feederId1Based - 1;
  uint8_t chBit = (uint8_t)(1U << chIdx);

  bool targetOn = false;
  switch (action) {
    case MSCB_FEEDER_ACT_OFF:
      targetOn = false;
      break;
    case MSCB_FEEDER_ACT_ON:
      targetOn = true;
      break;
    case MSCB_FEEDER_ACT_TOGGLE:
      targetOn = !poleActuators.isRelayCommandedOn(chIdx);
      break;
    case MSCB_FEEDER_ACT_DEACTIVATE:
    case MSCB_FEEDER_ACT_REMOVE:
      poleStorage.setFeederDeactivated(feederId1Based, true);
      pendingStaggerMask &= (uint8_t)~chBit;
      targetOn = false;
      break;
    case MSCB_FEEDER_ACT_ACTIVATE:
      poleStorage.setFeederDeactivated(feederId1Based, false);
      targetOn = false; // Restore to SAFE OFF; never auto-energize
      break;
    default:
      return FEEDER_ACK_REJECTED_FAULT;
  }

  // 1. De-energizing path (OFF / DEACTIVATE / REMOVE / ACTIVATE / TOGGLE->OFF)
  if (!targetOn) {
    bool offOk = poleActuators.requestRelayOff(chIdx, "COMMAND_OFF");
    if (!offOk) return FEEDER_ACK_HARDWARE_FAULT;
    if (!auxHardwareDetected) return FEEDER_ACK_FEEDBACK_NOT_CONNECTED;
    // Physical contactors require 20-80ms to open (arc quenching).
    delay(50);
    uint8_t auxMask = readContactorAuxMask();
    bool auxClosed = (auxMask & chBit) != 0;
    return (!auxClosed) ? FEEDER_ACK_COMPLETED : FEEDER_ACK_FEEDBACK_UNAVAILABLE;
  }

  // 2. Permanent Revocation Lock: switching ON strictly prohibited when revoked
  if (poleStorage.isRevokedLocked()) {
    return FEEDER_ACK_REJECTED_LOCKED;
  }

  // 3. Unregistered Pole: reject ON
  if (!poleStorage.isRegistered()) {
    return FEEDER_ACK_REJECTED_LOCKED;
  }

  // 4. Per-Feeder Deactivation/Removal Lock: reject ON until explicitly activated
  if (poleStorage.isFeederDeactivated(feederId1Based)) {
    return FEEDER_ACK_REJECTED_LOCKED;
  }

  // 4b. Emergency shutdown latch: reject ON distinctly before generic driver-ready check
  if (poleActuators.isEmergencyActive() ||
      poleActuators.getDriverState() == ACTUATOR_STATE_EMERGENCY_STOP) {
    return FEEDER_ACK_REJECTED_FAULT;
  }

  // 5. Actuator Driver Diagnostic Fault: reject ON
  if (!poleActuators.isDiagnosticPassed() || poleActuators.getDriverState() != ACTUATOR_STATE_READY) {
    return FEEDER_ACK_HARDWARE_FAULT;
  }

  // 6. Centralized Safety Lock (MSCB_RELAYS_LOCKED_DISABLED)
  if (poleActuators.areRelaysLockedDisabled()) {
    return FEEDER_ACK_REJECTED_LOCKED;
  }

  // 7. Refuse closing onto an already tripped MCB if hardware supervision is present
  if (auxHardwareDetected && (readMcbTripMask() & chBit) != 0) {
    poleActuators.requestRelayOff(chIdx, "MCB_TRIPPED_ABORT");
    return FEEDER_ACK_MCB_TRIPPED;
  }

  // 8. Drive Relay Output ON
  bool success = poleActuators.requestRelayOn(chIdx, "COMMAND_ON");
  if (!success) {
    return FEEDER_ACK_HARDWARE_FAULT;
  }

  // 9. Verify Auxiliary Feedback Hardware
  // Strictly NEVER treat GPIO output readback as proof of contactor state!
  if (!auxHardwareDetected) {
    return FEEDER_ACK_FEEDBACK_NOT_CONNECTED;
  }

  // Physical contactors require mechanical pull-in time before reading Port B aux contacts
  delay(50);

  // Check MCB trip status before concluding contactor closed/unavailable
  uint8_t mcbMask = readMcbTripMask();
  if ((mcbMask & chBit) != 0) {
    poleActuators.requestRelayOff(chIdx, "MCB_TRIPPED_ABORT");
    return FEEDER_ACK_MCB_TRIPPED;
  }

  // Verify physical contactor closure
  uint8_t auxMask = readContactorAuxMask();
  bool auxClosed = (auxMask & chBit) != 0;
  if (!auxClosed) {
    return FEEDER_ACK_FEEDBACK_UNAVAILABLE;
  }

  return FEEDER_ACK_CONTACTOR_CLOSED;
}

bool PoleFeederManager::processCommandPayload(const PktFeederCmdPayload &cmd) {
  uint16_t localId = poleStorage.getAssignedPoleId();
  if (cmd.targetPoleId != localId && cmd.targetPoleId != MSCB_BROADCAST_NODE_ID) {
    return false;
  }

  bool isMultiFeeder = (cmd.feederId == MSCB_FEEDER_ID_ALL ||
                        cmd.feederId == MSCB_FEEDER_ID_GROUP_MASK);
  if (!isMultiFeeder) {
    // 1. Progression: RECEIVED (single-feeder only; multi-feeder sends ACCEPTED directly to avoid LoRa ACK collisions)
    sendAckUplink(cmd.feederId, cmd.sequenceNumber, FEEDER_ACK_RECEIVED);
  }

  // 2. Progression: Security Envelope Verification (destination, epoch, expiry when synced, anti-replay, HMAC)
  AuthenticatedCommandEnvelope env;
  env.networkId = MSCB_CMD_NETWORK_MAGIC;
  env.sourceAddress = MSCB_GATEWAY_NODE_ID;
  env.destAddress = cmd.targetPoleId;
  env.feederId = cmd.feederId;
  env.command = PKT_CMD_FEEDER_SWITCH;
  env.commandParam = cmd.commandAction;
  env.sequenceNumber = cmd.sequenceNumber;
  env.expiryEpochSec = cmd.expiryEpochSec;
  env.keyEpoch = cmdSecurity.getActiveKeyEpoch();
  memcpy(env.hmacTag, cmd.hmacTag, sizeof(env.hmacTag));

  uint32_t nowEpoch = poleTimeMgr.getCurrentEpoch();
  CommandAuthResult authRes = cmdSecurity.verifyCommand(
    env,
    localId,
    nowEpoch
  );
  if (authRes != AUTH_SUCCESS) {
    if (authRes == AUTH_ERR_COMMAND_EXPIRED) {
      sendAckUplink(cmd.feederId, cmd.sequenceNumber, FEEDER_ACK_REJECTED_STALE);
    } else if (authRes == AUTH_ERR_TIME_UNSYNCED) {
      sendAckUplink(cmd.feederId, cmd.sequenceNumber, FEEDER_ACK_REJECTED_TIME_UNSYNCED);
    } else {
      sendAckUplink(cmd.feederId, cmd.sequenceNumber, FEEDER_ACK_REJECTED_FAULT);
    }
    return false;
  }

  // Validate feeder target & action range after authentication
  bool validTarget = (cmd.feederId >= 1 && cmd.feederId <= 6) ||
                     (cmd.feederId == MSCB_FEEDER_ID_ALL) ||
                     (cmd.feederId == MSCB_FEEDER_ID_GROUP_MASK && (cmd.groupMask & 0x3F) != 0);
  if (!validTarget || cmd.commandAction > MSCB_FEEDER_ACT_ACTIVATE) {
    sendAckUplink(cmd.feederId, cmd.sequenceNumber, FEEDER_ACK_REJECTED_FAULT);
    return false;
  }

  sendAckUplink(cmd.feederId, cmd.sequenceNumber, FEEDER_ACK_ACCEPTED);

  bool isDeenergizing = (cmd.commandAction == MSCB_FEEDER_ACT_OFF ||
                         cmd.commandAction == MSCB_FEEDER_ACT_DEACTIVATE ||
                         cmd.commandAction == MSCB_FEEDER_ACT_REMOVE);

  // 3. Command Execution
  if (cmd.feederId >= 1 && cmd.feederId <= 6) {
    FeederCommandAckState finalState = executeFeederSwitch(cmd.feederId, cmd.commandAction);
    sendAckUplink(cmd.feederId, cmd.sequenceNumber, finalState);
    return mscbIsConfirmedOutputFeederAck((uint8_t)finalState);
  } else if (cmd.feederId == MSCB_FEEDER_ID_GROUP_MASK) {
    if (!isDeenergizing && pendingStaggerMask != 0) {
      sendAckUplink(cmd.feederId, cmd.sequenceNumber, FEEDER_ACK_REJECTED_FAULT);
      return false;
    }
    if (isDeenergizing) pendingStaggerMask = 0; // Safety OFF/lockout preempts
    executeGroupSwitch(cmd.groupMask, cmd.commandAction);
    activeCommandSeq = cmd.sequenceNumber;
    return true;
  } else if (cmd.feederId == MSCB_FEEDER_ID_ALL) {
    if (!isDeenergizing && pendingStaggerMask != 0) {
      sendAckUplink(cmd.feederId, cmd.sequenceNumber, FEEDER_ACK_REJECTED_FAULT);
      return false;
    }
    if (isDeenergizing) pendingStaggerMask = 0; // Safety OFF/lockout preempts
    executeAllSwitch(cmd.commandAction);
    activeCommandSeq = cmd.sequenceNumber;
    return true;
  }

  return false;
}

void PoleFeederManager::executeGroupSwitch(uint8_t groupMask, uint8_t action) {
  pendingStaggerMask = groupMask & 0x3F;
  pendingStaggerAction = action;
  // FIX C1: Saturate to zero to prevent uint32_t underflow when millis() is
  // small (first 500ms of boot). Without this, lastStaggerStepMs would wrap to
  // ~0xFFFFFFxx and the timer condition would never fire, silently skipping
  // ALL feeder steps on cold boot.
  uint32_t now = millis();
  lastStaggerStepMs = (now >= POLE_FEEDER_STAGGER_INTERVAL_MS)
                        ? (now - POLE_FEEDER_STAGGER_INTERVAL_MS)
                        : 0U;
}

void PoleFeederManager::executeAllSwitch(uint8_t action) {
  executeGroupSwitch(0x3F, action);
}

void PoleFeederManager::emergencyShutdownAll(const char* reason) {
  poleActuators.emergencyShutdownAll(reason);
  pendingStaggerMask = 0;
  sendAckUplink(0x00, 0, FEEDER_ACK_COMPLETED);
}

static float getFirstValidBusVoltage() {
  for (uint8_t ch = 1; ch <= 3; ch++) {
    if (poleMetrology.getMeasurementValidity(ch) == MEAS_VALID) {
      float v = poleMetrology.getChannelValue(ch);
      if (!isnan(v)) return v;
    }
  }
  return NAN;
}

static float getPeakMeasuredCurrent(uint8_t feederMask) {
  float peakI = NAN;
  for (uint8_t f = 0; f < 6; f++) {
    if (feederMask != 0 && (feederMask & (1U << f)) == 0) continue;
    for (uint8_t ph = 0; ph < 3; ph++) {
      uint8_t lCh = (uint8_t)(4 + f * 3 + ph);
      if (poleMetrology.getMeasurementValidity(lCh) == MEAS_VALID) {
        float iVal = poleMetrology.getFeederCurrent(f, ph);
        if (!isnan(iVal) && (isnan(peakI) || iVal > peakI)) {
          peakI = iVal;
        }
      }
    }
  }
  return peakI;
}

void PoleFeederManager::emitElectricalAlert(uint8_t pktType, uint8_t alertCode, uint8_t feederMask,
                                            float busVoltageV, float peakCurrentA) {
  PktElectricalAlertPayload ev;
  memset(&ev, 0, sizeof(ev));
  ev.poleId = poleStorage.getAssignedPoleId();
  ev.alertCode = alertCode;
  ev.feederMask = feederMask;
  ev.busVoltageV = busVoltageV;
  ev.peakCurrentA = peakCurrentA;
  uint32_t ep = poleTimeMgr.getCurrentEpoch();
  uint32_t now = millis();
  ev.timestampSec = (ep >= 1700000000UL) ? ep : (now / 1000UL);
  poleMesh.sendUplinkPacket(pktType, (const uint8_t*)&ev, sizeof(ev), PRIO_CRITICAL);
}

void PoleFeederManager::checkMcbFaults() {
  if (!auxHardwareDetected || !poleStorage.isRegistered() || !poleMesh.isGatewayReachable()) {
    return;
  }
  uint32_t now = millis();
  uint8_t mcbMask = readMcbTripMask();
  uint8_t activeMask = poleActuators.getActiveRelayMask();
  uint8_t newlyTripped = (uint8_t)((mcbMask & ~lastMcbAlertMask) & 0x3F);

  // De-energize any relay whose downstream MCB has physically tripped
  for (uint8_t i = 0; i < 6; i++) {
    uint8_t chBit = (uint8_t)(1U << i);
    if ((mcbMask & chBit) != 0 && poleActuators.isRelayCommandedOn(i)) {
      poleActuators.requestRelayOff(i, "MCB_TRIP_SAFETY_OFF");
    }
  }

  bool repeatAlertDue = (mcbMask != 0) &&
                        ((mcbMask & activeMask) != 0 || (lastMcbAlertMask & mcbMask) != 0) &&
                        (lastMcbAlertMs == 0 || (uint32_t)(now - lastMcbAlertMs) >= POLE_ELECTRICAL_ALERT_COOLDOWN_MS);
  if (newlyTripped != 0 || repeatAlertDue) {
    lastMcbAlertMs = now;
    emitElectricalAlert(PKT_ALERT_OVERCURRENT, ELEC_ALERT_MCB_TRIP, mcbMask,
                        getFirstValidBusVoltage(), getPeakMeasuredCurrent(mcbMask));
  }
  lastMcbAlertMask = mcbMask;
}

void PoleFeederManager::checkContactorSupervision() {
  if (!auxHardwareDetected || !poleStorage.isRegistered() || !poleMesh.isGatewayReachable()) {
    return;
  }
  uint32_t now = millis();
  uint8_t auxMask = readContactorAuxMask();
  uint8_t mcbMask = readMcbTripMask();

  uint8_t weldedMask = 0;
  uint8_t coilFailMask = 0;
  for (uint8_t i = 0; i < 6; i++) {
    uint32_t lastSw = poleActuators.getLastSwitchMs(i);
    if (lastSw != 0 && (uint32_t)(now - lastSw) < POLE_CONTACTOR_SETTLE_MS) {
      continue;
    }
    uint8_t chBit = (uint8_t)(1U << i);
    bool cmdOn = poleActuators.isRelayCommandedOn(i);
    bool auxClosed = (auxMask & chBit) != 0;
    bool mcbTripped = (mcbMask & chBit) != 0;

    if (!cmdOn && auxClosed) {
      weldedMask |= chBit;
    } else if (cmdOn && !mcbTripped && !auxClosed) {
      coilFailMask |= chBit;
    }
  }

  uint8_t newlyWelded = (uint8_t)((weldedMask & ~lastWeldedAlertMask) & 0x3F);
  bool repeatWelded = (weldedMask != 0) &&
                      (lastWeldedAlertMs == 0 || (uint32_t)(now - lastWeldedAlertMs) >= POLE_ELECTRICAL_ALERT_COOLDOWN_MS);
  if (newlyWelded != 0 || repeatWelded) {
    lastWeldedAlertMs = now;
    emitElectricalAlert(PKT_ALERT_OVERCURRENT, ELEC_ALERT_CONTACTOR_WELDED, weldedMask,
                        getFirstValidBusVoltage(), getPeakMeasuredCurrent(weldedMask));
  }
  lastWeldedAlertMask = weldedMask;

  uint8_t newlyCoilFail = (uint8_t)((coilFailMask & ~lastCoilFailAlertMask) & 0x3F);
  bool repeatCoil = (coilFailMask != 0) &&
                    (lastCoilFailAlertMs == 0 || (uint32_t)(now - lastCoilFailAlertMs) >= POLE_ELECTRICAL_ALERT_COOLDOWN_MS);
  if (newlyCoilFail != 0 || repeatCoil) {
    lastCoilFailAlertMs = now;
    emitElectricalAlert(PKT_ALERT_OVERCURRENT, ELEC_ALERT_COIL_FAILURE, coilFailMask,
                        getFirstValidBusVoltage(), getPeakMeasuredCurrent(coilFailMask));
  }
  lastCoilFailAlertMask = coilFailMask;
}

void PoleFeederManager::checkMetrologyFaults() {
  if (!poleStorage.isRegistered() || !poleMesh.isGatewayReachable()) {
    return;
  }
  uint32_t now = millis();

  // 1. Real 3-Phase Bus Voltage Fault Check (strictly ONLY when ADS131M08 phase channel is MEAS_VALID)
  uint8_t validPhaseMask = 0;
  uint8_t overMask = 0;
  uint8_t lossMask = 0;
  uint8_t underMask = 0;
  float maxOverV = -1.0f;
  float minLossV = 1000.0f;
  float minUnderV = 1000.0f;

  for (uint8_t p = 0; p < 3; p++) {
    uint8_t ch = (uint8_t)(p + 1);
    if (poleMetrology.getMeasurementValidity(ch) == MEAS_VALID) {
      float v = poleMetrology.getChannelValue(ch);
      if (!isnan(v)) {
        validPhaseMask |= (uint8_t)(1U << p);
        if (v > POLE_MAX_VALID_VOLTAGE_V) {
          overMask |= (uint8_t)(1U << p);
          if (v > maxOverV) maxOverV = v;
        } else if (v < 20.0f) {
          lossMask |= (uint8_t)(1U << p);
          if (v < minLossV) minLossV = v;
        } else if (v < POLE_MIN_VALID_VOLTAGE_V) {
          underMask |= (uint8_t)(1U << p);
          if (v < minUnderV) minUnderV = v;
        }
      }
    }
  }

  uint8_t faultPhaseMask = (uint8_t)(overMask | lossMask | underMask);
  if (faultPhaseMask != 0) {
    uint8_t alertCode = 0;
    float reportV = NAN;
    if (overMask != 0) {
      alertCode = ELEC_ALERT_OVERVOLTAGE;
      reportV = maxOverV;
    } else if (lossMask != 0 && lossMask == validPhaseMask) {
      alertCode = ELEC_ALERT_BUS_VOLTAGE_LOSS;
      reportV = minLossV;
    } else if (lossMask != 0) {
      alertCode = ELEC_ALERT_PHASE_LOSS;
      reportV = minLossV;
    } else {
      alertCode = ELEC_ALERT_UNDERVOLTAGE;
      reportV = minUnderV;
    }

    bool stateEscalated = (!voltFaultLatched ||
                           lastVoltFaultCode != alertCode ||
                           lastVoltFaultPhaseMask != faultPhaseMask);
    bool cooldownDue = (lastVoltFaultMs == 0 || (uint32_t)(now - lastVoltFaultMs) >= POLE_ELECTRICAL_ALERT_COOLDOWN_MS);
    if (stateEscalated || cooldownDue) {
      voltFaultLatched = true;
      lastVoltFaultCode = alertCode;
      lastVoltFaultPhaseMask = faultPhaseMask;
      lastVoltFaultMs = now;
      emitElectricalAlert(PKT_ALERT_VOLTAGE_FAULT, alertCode,
                          poleActuators.getActiveRelayMask(), reportV, NAN);
    }
  } else if (validPhaseMask != 0) {
    voltFaultLatched = false;
    lastVoltFaultCode = 0;
    lastVoltFaultPhaseMask = 0;
  }

  // 2. Real Overcurrent Fault Check across all 6 Feeders x 3 Phases (strictly ONLY MEAS_VALID CTs)
  bool anyValidCt = false;
  uint8_t ocMask = 0;
  float peakI = 0.0f;
  for (uint8_t f = 0; f < 6; f++) {
    for (uint8_t ph = 0; ph < 3; ph++) {
      uint8_t lCh = (uint8_t)(4 + f * 3 + ph);
      if (poleMetrology.getMeasurementValidity(lCh) == MEAS_VALID) {
        anyValidCt = true;
        float iVal = poleMetrology.getFeederCurrent(f, ph);
        if (!isnan(iVal) && iVal > POLE_OVERCURRENT_TRIP_A) {
          ocMask |= (uint8_t)(1U << f);
          if (iVal > peakI) peakI = iVal;
        }
      }
    }
  }

  if (ocMask != 0) {
    uint8_t newOc = (uint8_t)((ocMask & ~lastOcAlertMask) & 0x3F);
    bool cooldownDue = (lastCurrFaultMs == 0 || (uint32_t)(now - lastCurrFaultMs) >= POLE_ELECTRICAL_ALERT_COOLDOWN_MS);
    if (!currFaultLatched || newOc != 0 || cooldownDue) {
      currFaultLatched = true;
      lastOcAlertMask = ocMask;
      lastCurrFaultMs = now;
      emitElectricalAlert(PKT_ALERT_OVERCURRENT, ELEC_ALERT_OVERCURRENT, ocMask,
                          getFirstValidBusVoltage(), peakI);
    }
  } else if (anyValidCt) {
    currFaultLatched = false;
    lastOcAlertMask = 0;
  }
}

void PoleFeederManager::checkElectricalFaults() {
  checkMcbFaults();
  checkContactorSupervision();
  checkMetrologyFaults();
}

void PoleFeederManager::service() {
  poleActuators.servicePhysicalAuthorization();
  checkElectricalFaults();
  if (pendingStaggerMask == 0) return;

  uint32_t now = millis();
  // 500ms quiet gap AFTER each feeder TX so Gateway/Sub-Gateway can receive/forward cleanly
  if (now - lastStaggerStepMs >= POLE_FEEDER_STAGGER_INTERVAL_MS) {
    // Find next bit in pendingStaggerMask
    for (uint8_t i = 0; i < 6; i++) {
      if (pendingStaggerMask & (1 << i)) {
        pendingStaggerMask &= ~(1 << i);
        FeederCommandAckState state = executeFeederSwitch(i + 1, pendingStaggerAction);
        sendAckUplink(i + 1, activeCommandSeq, state);
        lastStaggerStepMs = millis();
        break;
      }
    }
  }
}
