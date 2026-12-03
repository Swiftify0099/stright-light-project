/**
 * @file test_r3_3_functional_repairs.cpp
 * @brief Regression suite for R3.3 end-to-end functional repairs:
 *   A. Heartbeat NTP Epoch vs Uptime Clock Rebase (no 56-year false outage on NTP sync)
 *   B. Multi-Hop Revocation Route Preservation, Revoke ACK Delivery & NVS REVOKED_LOCKED Ordering
 *   C. Multi-Hop Registration Approval Parent Preservation & Immediate Rejection Frame Emission
 *   D. NaN Unavailable Telemetry Sentinel & Valid Zero-Load Current Handling
 *   F. Diagnostic PING/PONG Round-Trip, Telemetry Refresh & 23-Byte MeshPacketHeader
 */

#define ARDUINO_MOCK_IMPLEMENTATION
#include "ArduinoMock.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <iostream>

#include "../Gateway_ESP32S3/GwConfig.h"
#include "../Gateway_ESP32S3/GwHeartbeatMonitor.h"
#include "../Gateway_ESP32S3/GwMeshCoordinator.h"
#include "../Gateway_ESP32S3/GwNodeRegistry.h"
#include "../Gateway_ESP32S3/GwRadioDriver.h"
#include "../Gateway_ESP32S3/GwScheduleManager.h"
#include "../Gateway_ESP32S3/GwTelegramBot.h"

#include "../FieldPole_ESP32/PoleActuators.h"
#include "../FieldPole_ESP32/PoleConfig.h"
#include "../FieldPole_ESP32/PoleFeederManager.h"
#include "../FieldPole_ESP32/PoleHeartbeatSender.h"
#include "../FieldPole_ESP32/PoleMeshRouter.h"
#include "../FieldPole_ESP32/PoleMetrology.h"
#include "../FieldPole_ESP32/PoleRadioDriver.h"
#include "../FieldPole_ESP32/PoleRegistrationClient.h"
#include "../FieldPole_ESP32/PoleStorageManager.h"

#include "../MSCBShared/CommandSecurity.h"
#include "../MSCBShared/NetworkTypes.h"
#include "../MSCBShared/Protocol.h"

MockSerial Serial;

static int g_pass = 0;
static int g_fail = 0;
static uint16_t g_wireSeq = 1;

#define CHECK(cond, msg)                                                       \
  do {                                                                         \
    if (cond) {                                                                \
      g_pass++;                                                                \
      std::cout << "  [PASS] " << msg << "\n";                                 \
    } else {                                                                   \
      g_fail++;                                                                \
      std::cout << "  [FAIL] " << msg << " (Line " << __LINE__ << ")\n";       \
    }                                                                          \
  } while (0)

static MeshWireFrame makeSignedFrame(uint8_t type, uint16_t src, uint16_t dst,
                                     uint16_t prevHop, const void *payload,
                                     uint16_t payloadLen) {
  MeshWireFrame f;
  memset(&f, 0, sizeof(f));
  f.header.magic[0] = MSCB_PROTOCOL_MAGIC_0;
  f.header.magic[1] = MSCB_PROTOCOL_MAGIC_1;
  f.header.version = MSCB_PROTOCOL_VERSION;
  f.header.type = type;
  f.header.priority = PRIO_COMMAND;
  f.header.hopCount = 0;
  f.header.maxHops = MSCB_DEFAULT_MAX_HOPS;
  f.header.seqNumber = g_wireSeq++;
  f.header.srcAddress = src;
  f.header.dstAddress = dst;
  f.header.nextHop = dst;
  f.header.previousHopAddress = prevHop;
  f.header.payloadLen = payloadLen;
  if (payload && payloadLen > 0) {
    memcpy(f.payload, payload, payloadLen);
  }
  f.header.hopAuthToken = cmdSecurity.computeFrameHopAuthToken(f);
  return f;
}

static bool sendSignedJoin(const uint8_t mac[6], uint16_t candParent1,
                           uint32_t sessionToken, uint32_t nonce,
                           uint16_t firstHop) {
  PktRegisterRequestPayload req;
  memset(&req, 0, sizeof(req));
  memcpy(req.macAddress, mac, 6);
  req.nodeType = 1;
  req.firmwareVersion = 10;
  req.sessionToken = sessionToken;
  req.candidateParent1 = candParent1;
  req.candidateParent2 = MSCB_GATEWAY_NODE_ID;
  req.rssiToParent1 = -62;
  req.snrToParent1 = 9;
  req.nonce = nonce;
  if (!cmdSecurity.computeRegisterRequestAuth(req, req.authTag)) {
    return false;
  }
  MeshWireFrame f = makeSignedFrame(
      PKT_REGISTER_REQUEST, MSCB_EPHEMERAL_JOIN_MIN + 1, MSCB_GATEWAY_NODE_ID,
      firstHop, &req, sizeof(req));
  return gwMesh.processIncomingWireFrame(f, -62, 9);
}

int main() {
  std::cout << "========================================================\n";
  std::cout << "  MSCB R3.3 FUNCTIONAL REPAIRS REGRESSION SUITE\n";
  std::cout << "========================================================\n";

  // Provision shared 256-bit test key
  uint8_t key[32];
  for (uint8_t i = 0; i < 32; i++) {
    key[i] = (uint8_t)(0x41U + i);
  }
  CHECK(cmdSecurity.provisionKey(key, sizeof(key), 1),
        "CommandSecurity provisioned 256-bit key");

  g_simulatedMillis = 1000;
  gwRegistry.begin();
  gwHeartbeat.begin();
  gwRadio.begin();
  gwMesh.begin();
  gwSchedule.begin();

  // ------------------------------------------------------------------
  // T1: Heartbeat NTP Epoch vs Uptime Rebase (Bug A)
  // ------------------------------------------------------------------
  std::cout << "\n[T1: HEARTBEAT NTP EPOCH REBASE]\n";
  const uint8_t mac2[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x02};
  CHECK(sendSignedJoin(mac2, MSCB_GATEWAY_NODE_ID, 0x10020001UL, 1,
                       MSCB_EPHEMERAL_JOIN_MIN + 1),
        "Pole 2 JOIN_REQUEST accepted");
  uint16_t id2 = 0;
  CHECK(gwRegistry.approvePending(mac2, id2, "Pole-2", "Sector-A", "ADMIN"),
        "Pole 2 approved");

  // Receive heartbeat at uptime t=10s (pre-NTP sync)
  g_simulatedMillis = 10000;
  gwRegistry.updateNodeTelemetry(id2, MSCB_GATEWAY_NODE_ID, 0, 1, 0, 0, 0,
                                 230.0f, 1.5f, -65, 8, 0, 0);
  gwRegistry.confirmPoleHandshake(id2);
  gwHeartbeat.onHeartbeatReceived(id2, 10);

  g_simulatedMillis = 20000;
  gwHeartbeat.checkHealth(20);
  CHECK(gwHeartbeat.getPoleState(id2) == POLE_STATE_ONLINE,
        "Pre-NTP checkHealth keeps Pole 2 ONLINE at t=20s");

  // Simulate NTP sync jumping nowEpoch to Unix epoch while uptime=20s (age=10s)
  const uint32_t unixSyncEpoch = 1764320000UL;
  gwHeartbeat.checkHealth(unixSyncEpoch);
  CHECK(gwHeartbeat.getPoleState(id2) == POLE_STATE_ONLINE,
        "NTP sync does not cause 56-year false outage for pre-existing pole");
  CHECK(gwHeartbeat.getLastSeen(id2) == unixSyncEpoch - 10,
        "Rebased lastSeenEpoch accurately reflects 10s uptime age");

  // Verify real offline timeout still triggers cleanly in NTP epoch space
  gwHeartbeat.checkHealth(unixSyncEpoch + 130);
  CHECK(gwHeartbeat.getPoleState(id2) == POLE_STATE_OFFLINE,
        "Real >120s silence after NTP rebase detects POLE_STATE_OFFLINE");

  // Bring Pole 2 back online and advance past timeout test
  gwHeartbeat.onHeartbeatReceived(id2, unixSyncEpoch + 135);
  gwHeartbeat.onHeartbeatReceived(id2, unixSyncEpoch + 140);

  // Also test newly discovered pole with uptime lastSeenTimestamp when NTP already synced
  const uint8_t mac2b[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x2B};
  CHECK(sendSignedJoin(mac2b, MSCB_GATEWAY_NODE_ID, 0x1002002BUL, 1,
                       MSCB_EPHEMERAL_JOIN_MIN + 2),
        "Pole 2B JOIN_REQUEST accepted");
  uint16_t id2b = 0;
  CHECK(gwRegistry.approvePending(mac2b, id2b, "Pole-2B", "Sector-A", "ADMIN"),
        "Pole 2B approved");
  g_simulatedMillis = 25000;
  gwRegistry.confirmPoleHandshake(id2b);
  RegisteredPole *p2b = gwRegistry.findPoleById(id2b);
  if (p2b) p2b->lastSeenTimestamp = 15; // 10s before current uptime 25s
  gwHeartbeat.checkHealth(unixSyncEpoch + 145);
  CHECK(gwHeartbeat.getPoleState(id2b) == POLE_STATE_ONLINE,
        "Newly tracked pole with uptime lastSeenTimestamp rebases cleanly to ONLINE");
  CHECK(gwHeartbeat.getLastSeen(id2b) == (unixSyncEpoch + 145) - 10,
        "Newly tracked pole rebased lastSeenEpoch == nowEpoch - 10s");

  // ------------------------------------------------------------------
  // T2: Multi-Hop Revocation Route Preservation & Revoke ACK (Bug B)
  // ------------------------------------------------------------------
  std::cout << "\n[T2: MULTI-HOP REVOCATION & ACK]\n";
  const uint8_t mac3[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x03};
  CHECK(sendSignedJoin(mac3, id2, 0x10030001UL, 1, id2),
        "Multi-hop Pole 3 JOIN_REQUEST via parent Pole 2 accepted");
  uint16_t id3 = 0;
  CHECK(gwRegistry.approvePending(mac3, id3, "Pole-3", "Sector-B", "ADMIN"),
        "Pole 3 approved");
  RegisteredPole *p3 = gwRegistry.findPoleById(id3);
  CHECK(p3 != NULL && p3->primaryParent == id2,
        "Pole 3 registered with multi-hop primaryParent == Pole 2");

  PoleDeleteResult delRes =
      gwRegistry.deleteAndRevokePoleEx(id3, "ADMIN_1", "DECOMMISSION");
  CHECK(delRes == DELETE_SUCCESS, "deleteAndRevokePoleEx succeeded");
  CHECK(gwRegistry.findPoleById(id3) == NULL,
        "findPoleById hides POLE_STATUS_REVOKED pole from active ops");
  RegisteredPole *p3Rev = gwRegistry.findPoleByIdIncludingRevoked(id3);
  CHECK(p3Rev != NULL && p3Rev->primaryParent == id2,
        "findPoleByIdIncludingRevoked preserves multi-hop parent for revocation downlink");

  uint32_t txBeforeRev = gwRadio.getPacketsTx();
  CHECK(gwMesh.sendRevokeCommand(id3, mac3, 99, "DECOMMISSION"),
        "sendRevokeCommand transmitted revocation packet");
  CHECK(gwRadio.getPacketsTx() == txBeforeRev + 1,
        "Radio Tx count incremented on revocation command");

  // Deliver unauthenticated PKT_CMD_REVOKE_ACK first -> must be REJECTED
  PktRevokeAckPayload revAck;
  memset(&revAck, 0, sizeof(revAck));
  memcpy(revAck.macAddress, mac3, 6);
  revAck.poleId = id3;
  snprintf(revAck.txId, sizeof(revAck.txId), "TX_00000063");
  revAck.status = 0;
  revAck.timestamp = 30;
  MeshWireFrame unsignedAckFrame =
      makeSignedFrame(PKT_CMD_REVOKE_ACK, id3, MSCB_GATEWAY_NODE_ID, id2,
                      &revAck, sizeof(revAck));
  unsignedAckFrame.header.seqNumber = 9001;
  unsignedAckFrame.header.hopAuthToken = cmdSecurity.computeFrameHopAuthToken(unsignedAckFrame);
  gwMesh.processIncomingWireFrame(unsignedAckFrame, -68, 7);
  CHECK(gwRegistry.findPoleByIdIncludingRevoked(id3) != NULL,
        "Unsigned PKT_CMD_REVOKE_ACK rejected; pole preserved in pending-revoke table");

  // Deliver authenticated PKT_CMD_REVOKE_ACK with valid authTag
  CHECK(cmdSecurity.computeRevokeAckAuth(revAck, revAck.authTag),
        "Computed HMAC authTag on PKT_CMD_REVOKE_ACK");
  MeshWireFrame ackFrame =
      makeSignedFrame(PKT_CMD_REVOKE_ACK, id3, MSCB_GATEWAY_NODE_ID, id2,
                      &revAck, sizeof(revAck));
  ackFrame.header.seqNumber = 9002;
  ackFrame.header.hopAuthToken = cmdSecurity.computeFrameHopAuthToken(ackFrame);
  CHECK(gwMesh.processIncomingWireFrame(ackFrame, -68, 7),
        "Gateway processed signed PKT_CMD_REVOKE_ACK");
  CHECK(gwRegistry.findPoleByIdIncludingRevoked(id3) == NULL,
        "Pole removed from active routing array after REVOKE_ACK");

  bool revConfirmed = false;
  for (uint8_t i = 0; i < gwRegistry.getRevokedCount(); i++) {
    const PermanentRevocationRecord *rr = gwRegistry.getRevokedByIndex(i);
    if (rr && rr->deliveryStatus == REVOKE_DELIVERY_CONFIRMED) {
      revConfirmed = true;
      break;
    }
  }
  CHECK(revConfirmed, "Revocation record updated to REVOKE_DELIVERY_CONFIRMED");

  // ------------------------------------------------------------------
  // T3: FieldPole Clear-Before-Lock Ordering Preserves REVOKED_LOCKED (Bug B)
  // ------------------------------------------------------------------
  std::cout << "\n[T3: FIELD POLE REVOCATION LOCK PERSISTENCE]\n";
  poleStorage.begin();
  poleStorage.saveRegistration(0x0003, "POLE-3", 0x0002, 0xCAFEBABEUL, false);
  CHECK(poleStorage.isRegistered(), "Field Pole initially registered");
  poleRegClient.clearRegistration();
  poleStorage.setRevokedLocked("GATEWAY_REVOCATION");
  poleRegClient.setRevokedLockedState();
  CHECK(poleStorage.isRevokedLocked(), "poleStorage remains isRevokedLocked()");
  CHECK(poleStorage.getRegState() == REG_CLIENT_REVOKED_LOCKED,
        "poleStorage regState == REG_CLIENT_REVOKED_LOCKED");
  CHECK(poleRegClient.getState() == REG_CLIENT_REVOKED_LOCKED,
        "poleRegClient state == REG_CLIENT_REVOKED_LOCKED");
  CHECK(!poleStorage.isRegistered(), "poleStorage isRegistered() is false");

  // ------------------------------------------------------------------
  // T4: Multi-Hop Approval Parent & Rejection Packet Emission (Bug C)
  // ------------------------------------------------------------------
  std::cout << "\n[T4: MULTI-HOP APPROVAL PARENT & REJECTION EMISSION]\n";
  const uint8_t mac4[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x04};
  CHECK(sendSignedJoin(mac4, id2, 0x10040001UL, 1, id2),
        "Multi-hop Pole 4 JOIN_REQUEST accepted");
  uint16_t id4 = 0;
  CHECK(gwRegistry.approvePending(mac4, id4, "Pole-4", "Sector-C", "ADMIN"),
        "Pole 4 approved");
  RegisteredPole *rp4 = gwRegistry.findPoleByMac(mac4);
  CHECK(rp4 != NULL && rp4->primaryParent == id2,
        "Pole 4 keeps requested multi-hop parent");
  uint16_t parId4 = (rp4 && rp4->primaryParent != 0 &&
                     rp4->primaryParent < MSCB_EPHEMERAL_JOIN_MIN &&
                     rp4->primaryParent != id4)
                        ? rp4->primaryParent
                        : MSCB_GATEWAY_NODE_ID;
  uint32_t txBeforeApp = gwRadio.getPacketsTx();
  CHECK(gwMesh.sendRegisterResponse(mac4, id4, parId4, REG_RESP_APPROVED),
        "Approved response sent preserving multi-hop parent");
  CHECK(gwRadio.getPacketsTx() == txBeforeApp + 1,
        "Approved response incremented radio Tx count");

  const uint8_t mac5[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x05};
  CHECK(sendSignedJoin(mac5, id2, 0x10050001UL, 77, id2),
        "Pole 5 JOIN_REQUEST queued for rejection test");
  PendingRegistration *p5 = gwRegistry.getPendingByMac(mac5);
  CHECK(p5 != NULL, "Pole 5 pending entry located before rejection");
  uint32_t sess5 = p5 ? p5->sessionToken : 0;
  uint32_t nonce5 = p5 ? p5->lastReqNonce : 0;
  uint16_t hop5 = p5 ? p5->firstHopAddress : 0;
  CHECK(gwRegistry.rejectPending(mac5), "rejectPending removed Pole 5");
  uint32_t txBeforeRej = gwRadio.getPacketsTx();
  CHECK(gwMesh.queueRejectionResponse(mac5, REG_RESP_REJECTED_UNAUTHORIZED,
                                        sess5, nonce5, hop5),
        "queueRejectionResponse transmitted frame even after pending entry removed");
  CHECK(gwRadio.getPacketsTx() == txBeforeRej + 1,
        "Rejection response incremented radio Tx count");

  // ------------------------------------------------------------------
  // T5: NaN Sentinel & Valid Zero-Load Current (Bug D)
  // ------------------------------------------------------------------
  std::cout << "\n[T5: NAN SENTINEL & VALID 0.0A CURRENT]\n";
  poleMetrology.begin();
  CHECK(!poleMetrology.areAllAdcsDetected(),
        "Host default has ADCs absent");
  CHECK(std::isnan(poleMetrology.getFeederCurrent(0, 0)),
        "Unavailable ADC feeder current returns NAN");

  gwRegistry.updateNodeTelemetry(id4, id2, 0, 2, 0, 0, 0, 230.0f, NAN, -70, 8,
                                 0, 0);
  CHECK(rp4 != NULL && rp4->currentValid == MEAS_SENSOR_UNAVAILABLE &&
            std::isnan(rp4->lastCurrent),
        "NAN current sets currentValid = MEAS_SENSOR_UNAVAILABLE");

  gwRegistry.updateNodeTelemetry(id4, id2, 0, 2, 0, 0, 0, 230.0f, -1.0f, -70, 8,
                                 0, 0);
  CHECK(rp4 != NULL && rp4->currentValid == MEAS_SENSOR_UNAVAILABLE,
        "Negative current sentinel sets currentValid = MEAS_SENSOR_UNAVAILABLE");

  gwRegistry.updateNodeTelemetry(id4, id2, 0, 2, 0, 0, 0, 230.0f, 0.0f, -70, 8,
                                 0, 0);
  CHECK(rp4 != NULL && rp4->currentValid == MEAS_VALID,
        "Valid 0.0A idle current sets currentValid = MEAS_VALID");

  // ------------------------------------------------------------------
  // T6: Diagnostic PING/PONG, Telemetry Timestamp & 23-Byte Header (Bug F)
  // ------------------------------------------------------------------
  std::cout << "\n[T6: DIAG PING/PONG & PROTOCOL HEADER]\n";
  CHECK(sizeof(MeshPacketHeader) == 23,
        "MeshPacketHeader is 23 bytes (R3.2.2)");

  uint32_t txBeforePing = gwRadio.getPacketsTx();
  MeshWireFrame pingFrame =
      makeSignedFrame(PKT_DIAG_PING, id4, MSCB_GATEWAY_NODE_ID, id2, NULL, 0);
  CHECK(gwMesh.processIncomingWireFrame(pingFrame, -63, 10),
        "Gateway accepted PKT_DIAG_PING");
  CHECK(gwRadio.getPacketsTx() == txBeforePing + 1,
        "Gateway replied with PKT_DIAG_PONG over radio");

  g_simulatedMillis = 45000;
  MeshWireFrame telFrame = makeSignedFrame(
      PKT_TELEMETRY_POLE_SUMMARY, id4, MSCB_GATEWAY_NODE_ID, id2, NULL, 0);
  CHECK(gwMesh.processIncomingWireFrame(telFrame, -64, 9),
        "Gateway processed PKT_TELEMETRY_POLE_SUMMARY");
  CHECK(rp4 != NULL && rp4->lastSeenTimestamp == 45,
        "Telemetry packet refreshed Pole 4 lastSeenTimestamp");

  std::cout << "\n========================================================\n";
  std::cout << "  R3.3 REGRESSION COMPLETE: " << g_pass << " PASSED, "
            << g_fail << " FAILED\n";
  std::cout << "========================================================\n";
  return (g_fail == 0) ? 0 : 1;
}
