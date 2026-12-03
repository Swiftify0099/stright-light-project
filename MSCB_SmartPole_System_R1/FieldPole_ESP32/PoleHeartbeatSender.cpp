/**
 * @file PoleHeartbeatSender.cpp
 * @brief MSCB Smart Pole Node - Periodic Heartbeat Uplink Implementation
 * @version 1.0.0
 */

#include "PoleHeartbeatSender.h"
#include "PoleMeshRouter.h"
#include "PoleRegistrationClient.h"
#include "PoleTimeManager.h"
#if __has_include("../MSCBShared/CommandSecurity.h")
  #include "../MSCBShared/CommandSecurity.h"
#elif __has_include(<CommandSecurity.h>)
  #include <CommandSecurity.h>
#else
  #include "CommandSecurity.h"
#endif
#include <math.h>
#include <string.h>

PoleHeartbeatSender poleHeartbeat;

PoleHeartbeatSender::PoleHeartbeatSender() :
  lastHeartbeatMs(0), heartbeatsSent(0), acksReceived(0), hbSeqNonce(1)
{
}

bool PoleHeartbeatSender::begin() {
  lastHeartbeatMs = millis();
  hbSeqNonce = poleStorage.nextBootHeartbeatSeqBase() + 1;
  if (hbSeqNonce == 0) hbSeqNonce = 1;
  return true;
}

void PoleHeartbeatSender::sendHeartbeat() {
  if (poleStorage.isRevokedLocked()) return;
  NodeRegClientState regSt = poleRegClient.getState();
  bool handshakePending = (regSt == REG_CLIENT_WAITING_FOR_HANDSHAKE ||
                           poleStorage.getRegState() == REG_CLIENT_WAITING_FOR_HANDSHAKE);
  if (!poleStorage.isRegistered() && !handshakePending) return;

  uint16_t poleId = poleStorage.getAssignedPoleId();
  if (!mscbIsValidAssignedPoleId(poleId)) return;
  if (!cmdSecurity.isKeyProvisioned()) return;

  PktHeartbeatPingPayload hb;
  memset(&hb, 0, sizeof(hb));
  hb.poleId = poleId;
  hb.primaryParent = poleMesh.getPrimaryParent();
  hb.backupParent = poleMesh.getBackupParent();
  hb.rank = poleMesh.getMyRank();
  hb.healthState = (poleActuators.getDriverState() == ACTUATOR_STATE_READY) ? NODE_HEALTH_OK : NODE_HEALTH_WARNING;
  hb.feederStateMask = poleActuators.getActiveRelayMask();
  hb.auxFeedbackMask = poleFeederMgr.readContactorAuxMask();
  hb.mcbStatusMask = poleFeederMgr.readMcbTripMask();
  hb.auxFeedbackValid = poleFeederMgr.isAuxHardwareDetected() ? 1 : 0;
  hb.mcbStatusValid = poleFeederMgr.isAuxHardwareDetected() ? 1 : 0;
  hb.uptimeSec = millis() / 1000;
  hb.busVoltageV = NAN;
  for (uint8_t ch = 1; ch <= 3; ch++) {
    if (poleMetrology.getMeasurementValidity(ch) == MEAS_VALID) {
      float v = poleMetrology.getChannelValue(ch);
      if (!isnan(v)) {
        hb.busVoltageV = v;
        break;
      }
    }
  }

  float sumCurr = 0.0f;
  bool anyValidCt = false;
  for (uint8_t f = 0; f < 6; f++) {
    for (uint8_t ph = 0; ph < 3; ph++) {
      uint8_t lCh = (uint8_t)(4 + f * 3 + ph);
      if (poleMetrology.getMeasurementValidity(lCh) == MEAS_VALID) {
        float iVal = poleMetrology.getFeederCurrent(f, ph);
        if (!isnan(iVal)) {
          sumCurr += iVal;
          anyValidCt = true;
        }
      }
    }
  }
  hb.totalCurrentA = anyValidCt ? sumCurr : NAN;

  if (poleRegClient.getMacAddress()) {
    memcpy(hb.macAddress, poleRegClient.getMacAddress(), 6);
  }
  hb.sessionToken = (poleRegClient.getSessionToken() != 0) ? poleRegClient.getSessionToken() : poleStorage.getSessionToken();
  hbSeqNonce++;
  if (hbSeqNonce == 0) hbSeqNonce = 1;
  hb.seqNonce = hbSeqNonce;

  if (!cmdSecurity.computeHeartbeatAuth(hb, hb.authTag)) return;

  lastHeartbeatMs = millis();
  if (poleMesh.sendUplinkPacket(PKT_HEARTBEAT_PING, (const uint8_t*)&hb, sizeof(PktHeartbeatPingPayload), PRIO_ROUTINE)) {
    heartbeatsSent++;
  }
}

bool PoleHeartbeatSender::sendTelemetrySummary() {
  if (poleStorage.isRevokedLocked() || !poleStorage.isRegistered()) return false;
  if (!poleMesh.isGatewayReachable() || !cmdSecurity.isKeyProvisioned()) return false;
  uint16_t poleId = poleStorage.getAssignedPoleId();
  if (!mscbIsValidAssignedPoleId(poleId)) return false;

  PktPoleTelemetrySummaryPayload tel;
  memset(&tel, 0, sizeof(tel));
  tel.poleId = poleId;
  tel.busVoltageR = (poleMetrology.getMeasurementValidity(1) == MEAS_VALID) ? poleMetrology.getBusVoltageR() : NAN;
  tel.busVoltageY = (poleMetrology.getMeasurementValidity(2) == MEAS_VALID) ? poleMetrology.getBusVoltageY() : NAN;
  tel.busVoltageB = (poleMetrology.getMeasurementValidity(3) == MEAS_VALID) ? poleMetrology.getBusVoltageB() : NAN;
  tel.frequencyHz = poleMetrology.getGridFrequency();
  tel.voltageValidMask = 0;
  if (poleMetrology.getMeasurementValidity(1) == MEAS_VALID && !isnan(tel.busVoltageR)) tel.voltageValidMask |= 0x01;
  if (poleMetrology.getMeasurementValidity(2) == MEAS_VALID && !isnan(tel.busVoltageY)) tel.voltageValidMask |= 0x02;
  if (poleMetrology.getMeasurementValidity(3) == MEAS_VALID && !isnan(tel.busVoltageB)) tel.voltageValidMask |= 0x04;

  float totalCurr = 0.0f;
  bool anyValidCt = false;
  tel.feederCurrentValidMask = 0;
  for (uint8_t f = 0; f < MSCB_FEEDERS_PER_POLE; f++) {
    float fSum = 0.0f;
    bool fValid = false;
    for (uint8_t ph = 0; ph < 3; ph++) {
      uint8_t lCh = (uint8_t)(4 + f * 3 + ph);
      if (poleMetrology.getMeasurementValidity(lCh) == MEAS_VALID) {
        float iVal = poleMetrology.getFeederCurrent(f, ph);
        if (!isnan(iVal)) {
          fSum += iVal;
          totalCurr += iVal;
          fValid = true;
          anyValidCt = true;
        }
      }
    }
    tel.feederCurrentA[f] = fValid ? fSum : NAN;
    if (fValid) tel.feederCurrentValidMask |= (uint8_t)(1U << f);
  }
  tel.totalCurrentA = anyValidCt ? totalCurr : NAN;
  tel.feederStateMask = poleActuators.getActiveRelayMask();
  tel.auxFeedbackMask = poleFeederMgr.readContactorAuxMask();
  tel.mcbStatusMask = poleFeederMgr.readMcbTripMask();
  tel.auxFeedbackValid = poleFeederMgr.isAuxHardwareDetected() ? 1 : 0;
  tel.mcbStatusValid = poleFeederMgr.isAuxHardwareDetected() ? 1 : 0;
  uint32_t ep = poleTimeMgr.getCurrentEpoch();
  tel.timestampSec = (ep >= 1700000000UL) ? ep : (millis() / 1000UL);

  return poleMesh.sendUplinkPacket(PKT_TELEMETRY_POLE_SUMMARY,
                                   (const uint8_t*)&tel,
                                   sizeof(tel),
                                   PRIO_ROUTINE);
}

void PoleHeartbeatSender::handleHeartbeatAck(const PktHeartbeatAckPayload &ack) {
  if (ack.poleId == poleStorage.getAssignedPoleId()) {
    acksReceived++;

    if (ack.ackStatus == HB_ACK_REVOKED_LOCKED) {
      Serial.println(F("[REVOCATION] 🚨 Field Pole locked down permanently due to Gateway revocation in Heartbeat ACK."));
      poleActuators.emergencyShutdownAll("GATEWAY_REVOKED_HB_ACK");
      poleActuators.setRelaysLockedDisabled(true);
      uint16_t prevId = poleStorage.getAssignedPoleId();
      poleStorage.setLastRevokedPoleId(prevId);
      poleStorage.setRevokedLocked("GATEWAY_HB_ACK_REVOKED");
      poleRegClient.clearRegistration(true);
      poleRegClient.setRevokedLockedState();
      poleMesh.resetToUnassignedIdentity(poleRegClient.getMacAddress(), true);
    } else if (ack.ackStatus == HB_ACK_RE_REGISTER_REQUIRED) {
      Serial.println(F("[REGISTRATION] ⚠️ Gateway requested re-registration. Clearing local registration."));
      poleRegClient.clearRegistration(false);
    } else if (ack.ackStatus == HB_ACK_UNKNOWN_NODE) {
      Serial.println(F("[REGISTRATION] ⚠️ Gateway reports unknown node. Resetting local registration."));
      poleRegClient.clearRegistration(false);
    } else if (ack.ackStatus == HB_ACK_OK || ack.ackStatus == HB_ACK_CONFIG_OUTDATED) {
      poleMesh.reportParentDeliveryOutcome(poleMesh.getPrimaryParent(), true);
      if (poleRegClient.getState() == REG_CLIENT_WAITING_FOR_HANDSHAKE ||
          poleRegClient.getState() == REG_CLIENT_APPROVAL_RECEIVED ||
          poleStorage.getRegState() == REG_CLIENT_WAITING_FOR_HANDSHAKE) {
        poleRegClient.confirmHandshakeComplete();
        Serial.println(F("[REGISTRATION] ✅ Gateway confirmed first authenticated heartbeat! Pole state is now REGISTERED."));
      }
    }
  }
}

void PoleHeartbeatSender::service() {
  if (poleStorage.isRevokedLocked()) return;
  bool handshakePending = (poleRegClient.getState() == REG_CLIENT_WAITING_FOR_HANDSHAKE ||
                           poleStorage.getRegState() == REG_CLIENT_WAITING_FOR_HANDSHAKE);
  if (!poleStorage.isRegistered() && !handshakePending) return;

  uint32_t intervalMs = handshakePending ? 5000UL : ((uint32_t)poleStorage.getHeartbeatIntervalSec() * 1000UL);
  if (intervalMs == 0) intervalMs = 30000UL;

  if (poleMesh.consumeHeartbeatTrigger()) {
    sendHeartbeat();
    return;
  }

  if (millis() - lastHeartbeatMs >= intervalMs) {
    sendHeartbeat();
  }
}
