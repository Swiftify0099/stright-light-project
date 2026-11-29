/**
 * @file PoleFeederManager.cpp
 * @brief MSCB Smart Pole Node - Six-Feeder Command & Auxiliary Feedback Manager Implementation
 * @version 1.0.0
 */

#include "PoleFeederManager.h"
#include "PoleTimeManager.h"
#if defined(ARDUINO)
  #include <SPI.h>
#endif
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
  pendingStaggerMask(0),
  pendingStaggerAction(0),
  lastStaggerStepMs(0),
  activeCommandSeq(0),
  lastMcbAlertMask(0),
  lastMcbAlertMs(0)
{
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
  return 0;
#endif
}

uint8_t PoleFeederManager::readMcbTripMask() {
  if (!auxHardwareDetected) return 0;
#if defined(ARDUINO)
  uint8_t porta = mcpReadReg(MCP23S17_GPIOA);
  // Active-Low: Pulled HIGH normally; Contact to GND when tripped = LOW
  return ((~porta) & 0x3F);
#else
  return 0;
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

  // 1. All OFF commands must remain safe and idempotent
  if (action == 0) {
    bool offOk = poleActuators.requestRelayOff(chIdx, "COMMAND_OFF");
    if (!offOk) return FEEDER_ACK_HARDWARE_FAULT;
    // Check contactor auxiliary if present
    if (!auxHardwareDetected) return FEEDER_ACK_FEEDBACK_NOT_CONNECTED;
    // FIX H3: Physical contactors require 20–80ms to open (arc quenching).
    // Reading the auxiliary immediately after de-energizing will almost always
    // return "closed" and report a false FEEDBACK_UNAVAILABLE. Wait 50ms first.
    delay(50);
    uint8_t auxMask = readContactorAuxMask();
    bool auxClosed = (auxMask & (1 << chIdx)) != 0;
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

  // 4. Actuator Driver Diagnostic Fault: reject ON
  if (!poleActuators.isDiagnosticPassed() || poleActuators.getDriverState() != ACTUATOR_STATE_READY) {
    return FEEDER_ACK_HARDWARE_FAULT;
  }

  // 5. Centralized Safety Lock (MSCB_RELAYS_LOCKED_DISABLED)
  if (poleActuators.areRelaysLockedDisabled()) {
    return FEEDER_ACK_REJECTED_LOCKED;
  }

  // 6. Drive Relay Output ON
  bool success = poleActuators.requestRelayOn(chIdx, "COMMAND_ON");
  if (!success) {
    return FEEDER_ACK_HARDWARE_FAULT;
  }

  // 7. Verify Auxiliary Feedback Hardware
  // Strictly NEVER treat GPIO output readback as proof of contactor state!
  if (!auxHardwareDetected) {
    return FEEDER_ACK_FEEDBACK_NOT_CONNECTED;
  }

  // If auxiliary hardware is present, verify contactor closure
  uint8_t auxMask = readContactorAuxMask();
  bool auxClosed = (auxMask & (1 << chIdx)) != 0;
  if (!auxClosed) {
    return FEEDER_ACK_FEEDBACK_UNAVAILABLE;
  }

  // Check MCB trip status
  uint8_t mcbMask = readMcbTripMask();
  if ((mcbMask & (1 << chIdx)) != 0) {
    return FEEDER_ACK_MCB_TRIPPED;
  }

  return FEEDER_ACK_CONTACTOR_CLOSED;
}

bool PoleFeederManager::processCommandPayload(const PktFeederCmdPayload &cmd) {
  // 1. Progression: RECEIVED
  sendAckUplink(cmd.feederId, cmd.sequenceNumber, FEEDER_ACK_RECEIVED);

  // 2. Progression: ACCEPTED & Security Envelope Verification
  // Reconstruct envelope for verification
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

  // Derive current UTC epoch from authenticated mesh time anchor
  uint32_t nowEpoch = poleTimeMgr.getCurrentEpoch();

  // Time-sync gate: only enforce when the pole has a valid synchronized epoch.
  // If time is NOT synced, skip the expiry check entirely but still enforce HMAC.
  // This allows field deployment without NTP while keeping replay protection active.
  // If time IS synced and command is expired, reject it.
  if (poleTimeMgr.isTimeSynced() && cmd.commandAction != 0) {
    uint32_t nowEpochCheck = poleTimeMgr.getCurrentEpoch();
    if (nowEpochCheck > 1700000000UL && cmd.expiryEpochSec > 0 &&
        nowEpochCheck > cmd.expiryEpochSec) {
      sendAckUplink(cmd.feederId, cmd.sequenceNumber, FEEDER_ACK_REJECTED_STALE);
      return false;
    }
  }

  // Destination node ID: poleStorage.getAssignedPoleId()
  // Current UTC Epoch: nowEpoch
  CommandAuthResult authRes = cmdSecurity.verifyCommand(
    env,
    poleStorage.getAssignedPoleId(),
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

  sendAckUplink(cmd.feederId, cmd.sequenceNumber, FEEDER_ACK_ACCEPTED);

  // 3. Command Execution
  if (cmd.feederId >= 1 && cmd.feederId <= 6) {
    // Single Feeder Execution
    FeederCommandAckState finalState = executeFeederSwitch(cmd.feederId, cmd.commandAction);
    sendAckUplink(cmd.feederId, cmd.sequenceNumber, finalState);
    return (finalState == FEEDER_ACK_COMPLETED || finalState == FEEDER_ACK_CONTACTOR_CLOSED || finalState == FEEDER_ACK_FEEDBACK_NOT_CONNECTED);
  } else if (cmd.feederId == 0xF0) {
    // Group Staggered Execution: reject new group ON if already busy
    if (cmd.commandAction != 0 && pendingStaggerMask != 0) {
      sendAckUplink(cmd.feederId, cmd.sequenceNumber, FEEDER_ACK_REJECTED_FAULT);
      return false;
    }
    if (cmd.commandAction == 0) pendingStaggerMask = 0; // Emergency OFF preempts
    executeGroupSwitch(cmd.groupMask, cmd.commandAction);
    activeCommandSeq = cmd.sequenceNumber;
    return true;
  } else if (cmd.feederId == 0x00) {
    // All Feeders Staggered Execution: reject new all ON if already busy
    if (cmd.commandAction != 0 && pendingStaggerMask != 0) {
      sendAckUplink(cmd.feederId, cmd.sequenceNumber, FEEDER_ACK_REJECTED_FAULT);
      return false;
    }
    if (cmd.commandAction == 0) pendingStaggerMask = 0; // Emergency OFF preempts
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

void PoleFeederManager::checkMcbFaults() {
  if (!auxHardwareDetected || !poleStorage.isRegistered() || !poleMesh.isGatewayReachable()) {
    return;
  }
  uint32_t now = millis();
  uint8_t mcbMask = readMcbTripMask();
  uint8_t activeMask = poleActuators.getActiveRelayMask();
  uint8_t newlyTripped = (uint8_t)((mcbMask & ~lastMcbAlertMask) & 0x3F);
  // Emit real hardware MCB trip alert if an MCB newly tripped (or cooldown elapsed while tripped on an ON feeder)
  bool repeatAlertDue = ((mcbMask & activeMask) != 0) && (lastMcbAlertMs == 0 || (uint32_t)(now - lastMcbAlertMs) >= 60000UL);
  if (newlyTripped != 0 || repeatAlertDue) {
    lastMcbAlertMs = now;
    PktElectricalAlertPayload ev;
    memset(&ev, 0, sizeof(ev));
    ev.poleId = poleStorage.getAssignedPoleId();
    ev.alertCode = ELEC_ALERT_MCB_TRIP;
    ev.feederMask = mcbMask;
    ev.busVoltageV = NAN;
    ev.peakCurrentA = NAN;
    uint32_t ep = poleTimeMgr.getCurrentEpoch();
    ev.timestampSec = (ep >= 1700000000UL) ? ep : (now / 1000UL);
    poleMesh.sendUplinkPacket(PKT_ALERT_OVERCURRENT, (const uint8_t*)&ev, sizeof(ev), PRIO_CRITICAL);
  }
  lastMcbAlertMask = mcbMask;
}

void PoleFeederManager::service() {
  poleActuators.servicePhysicalAuthorization();
  checkMcbFaults();
  if (pendingStaggerMask == 0) return;

  uint32_t now = millis();
  // 500ms stagger between sequential feeder coil activations
  if (now - lastStaggerStepMs >= POLE_FEEDER_STAGGER_INTERVAL_MS) {
    lastStaggerStepMs = now;

    // Find next bit in pendingStaggerMask
    for (uint8_t i = 0; i < 6; i++) {
      if (pendingStaggerMask & (1 << i)) {
        pendingStaggerMask &= ~(1 << i);
        FeederCommandAckState state = executeFeederSwitch(i + 1, pendingStaggerAction);
        sendAckUplink(i + 1, activeCommandSeq, state);
        break;
      }
    }
  }
}
