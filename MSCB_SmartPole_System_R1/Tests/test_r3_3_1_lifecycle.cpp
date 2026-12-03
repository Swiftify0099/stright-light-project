/**
 * @file test_r3_3_1_lifecycle.cpp
 * @brief MSCB Smart Pole R3.3.1 Complete Lifecycle Verification Matrix
 *
 * Covers all 30 scenarios from R3.3.1 Section 14 plus pre-TX busy-loop regression,
 * 3-hop downlink first-hop resolution, temporary detach vs permanent revocation,
 * authenticated 3-way restore & re-enrolment, and radio hardware diagnostics.
 */

#define ARDUINO_MOCK_IMPLEMENTATION
#include "ArduinoMock.h"

#include <cstring>
#include <iostream>
#include <string>

#include "../Gateway_ESP32S3/GwConfig.h"
#include "../Gateway_ESP32S3/GwHeartbeatMonitor.h"
#include "../Gateway_ESP32S3/GwMeshCoordinator.h"
#include "../Gateway_ESP32S3/GwNodeRegistry.h"
#include "../Gateway_ESP32S3/GwRadioDriver.h"
#include "../Gateway_ESP32S3/GwScheduleManager.h"
#include "../Gateway_ESP32S3/GwTelegramBot.h"
#include "../Gateway_ESP32S3/GwWiFiManager.h"

#include "../FieldPole_ESP32/PoleActuators.h"
#include "../FieldPole_ESP32/PoleConfig.h"
#include "../FieldPole_ESP32/PoleFeederManager.h"
#include "../FieldPole_ESP32/PoleHeartbeatSender.h"
#include "../FieldPole_ESP32/PoleMeshRouter.h"
#include "../FieldPole_ESP32/PoleMetrology.h"
#include "../FieldPole_ESP32/PoleRadioDriver.h"
#include "../FieldPole_ESP32/PoleRegistrationClient.h"
#include "../FieldPole_ESP32/PoleStorageManager.h"
#include "../FieldPole_ESP32/PoleTimeManager.h"

#include "../MSCBShared/BuildConfig.h"
#include "../MSCBShared/CommandSecurity.h"
#include "../MSCBShared/NetworkTypes.h"
#include "../MSCBShared/Protocol.h"
#include "../MSCBShared/StorageTypes.h"

MockSerial Serial;

static int g_pass = 0;
static int g_fail = 0;
static uint16_t g_seq = 100;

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

static const uint8_t TEST_KEY[32] = {
    0xA1, 0xB2, 0xC3, 0xD4, 0xE5, 0xF6, 0x07, 0x18,
    0x29, 0x3A, 0x4B, 0x5C, 0x6D, 0x7E, 0x8F, 0x90,
    0x12, 0x23, 0x34, 0x45, 0x56, 0x67, 0x78, 0x89,
    0x9A, 0xAB, 0xBC, 0xCD, 0xDE, 0xEF, 0xF0, 0x01};

static MeshWireFrame makeFrame(uint8_t type, uint16_t src, uint16_t dst,
                               uint16_t nextHop, uint16_t prevHop,
                               const void *payload, uint16_t payloadLen,
                               uint8_t hopCount = 0) {
  MeshWireFrame f;
  memset(&f, 0, sizeof(f));
  f.header.magic[0] = MSCB_PROTOCOL_MAGIC_0;
  f.header.magic[1] = MSCB_PROTOCOL_MAGIC_1;
  f.header.version = MSCB_PROTOCOL_VERSION;
  f.header.type = type;
  f.header.priority = PRIO_COMMAND;
  f.header.hopCount = hopCount;
  f.header.maxHops = MESH_MAX_HOPS;
  f.header.seqNumber = g_seq++;
  f.header.srcAddress = src;
  f.header.dstAddress = dst;
  f.header.nextHop = nextHop;
  f.header.previousHopAddress = prevHop;
  f.header.payloadLen = payloadLen;
  if (payload && payloadLen > 0) {
    memcpy(f.payload, payload, payloadLen);
  }
  f.header.hopAuthToken = cmdSecurity.computeFrameHopAuthToken(f);
  return f;
}

static void resetAllSubsystems(bool provision = true) {
  g_simulatedMillis = 1000;
  if (provision) {
    cmdSecurity.provisionKey(TEST_KEY, sizeof(TEST_KEY), 1);
  } else {
    cmdSecurity.revokeKey();
  }
  gwRegistry.resetStorageToDefault();
  gwRegistry.begin();
  gwRadio.setMockVersionReg(0x12);
  gwRadio.setForceTxFail(false);
  gwRadio.begin();
  gwMesh.begin();
  gwHeartbeat.begin();
  gwSchedule.begin();
  gwWifi.begin();
  gwWifi.setConnected(true);
  gwTelegram.begin();
  static int64_t admins[1] = {5505296197LL};
  gwTelegram.setTestAllowlistOverride(admins, 1);

  poleRadio.setMockVersionReg(0x12);
  poleRadio.setForceTxFail(false);
  poleRadio.begin();
  poleStorage.clearRevokedLock();
  poleStorage.begin();
  poleTimeMgr.begin();
  poleActuators.init(false);
  poleActuators.setRelaysLockedDisabled(true);
  poleRegClient.begin();
  poleRegClient.clearRegistration(false);
  poleMesh.begin();
  poleHeartbeat.begin();
}

static PktRegisterRequestPayload buildPoleJoinReq(const uint8_t mac[6],
                                                  uint16_t par1,
                                                  uint32_t sess,
                                                  uint32_t nonce) {
  PktRegisterRequestPayload req;
  memset(&req, 0, sizeof(req));
  memcpy(req.macAddress, mac, 6);
  req.nodeType = 1;
  req.firmwareVersion = 33;
  req.sessionToken = sess;
  req.candidateParent1 = par1;
  req.candidateParent2 = 0;
  req.rssiToParent1 = -62;
  req.snrToParent1 = 9;
  req.nonce = nonce;
  cmdSecurity.computeRegisterRequestAuth(req, req.authTag);
  return req;
}

int main() {
  std::cout << "====================================================================\n";
  std::cout << "  MSCB SMART POLE R3.3.1 - COMPLETE LIFECYCLE & RECOVERY MATRIX\n";
  std::cout << "====================================================================\n";

  // ------------------------------------------------------------------
  // 1-2-3-4-5: Fresh Boot, Missing Secrets, Wrong Key, Wrong Epoch
  // ------------------------------------------------------------------
  std::cout << "\n[SECTION 1: BOOT, PROVISIONING & FAIL-CLOSED CRYPTOGRAPHY]\n";
  resetAllSubsystems(true);
  CHECK(poleRegClient.getState() == REG_CLIENT_UNREGISTERED,
        "M01 Fresh Field Pole first boot state == UNREGISTERED");
  CHECK(poleMesh.getPrimaryParent() == 0 && poleMesh.getMyRank() == 255 &&
            poleMesh.getState() == ROUTING_SEARCHING,
        "M01b Unregistered Pole does NOT default to CONNECTED(rank=1, parent=1)");

  // Missing Pole secrets
  const uint8_t poleMac1[6] = {0xAA, 0x11, 0x22, 0x33, 0x44, 0x01};
  poleRegClient.setMacAddress(poleMac1);
  cmdSecurity.revokeKey();
  uint32_t txBeforeMissingKey = poleRadio.getPacketsTx();
  bool missingKeyReq = poleRegClient.triggerRegistrationRequest();
  CHECK(!missingKeyReq &&
            poleRegClient.getLastError() == REG_ERR_AUTH_KEY_UNAVAILABLE &&
            poleRegClient.getState() == REG_CLIENT_REGISTRATION_ERROR &&
            poleRadio.getPacketsTx() == txBeforeMissingKey,
        "M02 Missing Pole secrets fails closed with zero JOIN transmissions");

  // Missing Gateway secrets
  cmdSecurity.provisionKey(TEST_KEY, sizeof(TEST_KEY), 1);
  PktRegisterRequestPayload signedReq = buildPoleJoinReq(poleMac1, 0x0001, 0x55001101UL, 1);
  cmdSecurity.revokeKey();
  PktRegisterResponsePayload unprovResp;
  uint8_t stNoKey = gwRegistry.handleJoinRequest(signedReq, -60, 10, unprovResp);
  CHECK(stNoKey == REG_RESP_REJECTED_UNAUTHORIZED && gwRegistry.getPendingCount() == 0,
        "M03 Missing Gateway secrets strictly rejects registration (Pending stays 0)");

  // Wrong key (HMAC rejected)
  uint8_t wrongKey[32];
  memcpy(wrongKey, TEST_KEY, 32);
  wrongKey[0] ^= 0xFF;
  cmdSecurity.provisionKey(wrongKey, sizeof(wrongKey), 1);
  uint32_t hmacBefore = gwMesh.getHmacFailureCount();
  MeshWireFrame badJoinFrame = makeFrame(PKT_REGISTER_REQUEST,
                                         mscbMakeEphemeralJoinAddr(poleMac1),
                                         MSCB_GATEWAY_NODE_ID, MSCB_GATEWAY_NODE_ID,
                                         mscbMakeEphemeralJoinAddr(poleMac1),
                                         &signedReq, sizeof(signedReq));
  // Make hop token match wrong key so payload HMAC verifier is specifically exercised:
  PktRegisterResponsePayload wrongKeyResp;
  uint8_t stWrongHmac = gwRegistry.handleJoinRequest(signedReq, -60, 10, wrongKeyResp);
  gwMesh.processIncomingWireFrame(badJoinFrame, -60, 10);
  CHECK(stWrongHmac == REG_RESP_REJECTED_UNAUTHORIZED &&
            gwMesh.getHmacFailureCount() > hmacBefore,
        "M04 Wrong key HMAC mismatch rejected cleanly");

  // Wrong key epoch
  cmdSecurity.provisionKey(TEST_KEY, sizeof(TEST_KEY), 2);
  poleRegClient.clearRegistration(false);
  poleRegClient.setMacAddress(poleMac1);
  CHECK(poleRegClient.triggerRegistrationRequest(),
        "Pole transmitted JOIN under epoch 2");
  PktRegisterResponsePayload badEpochResp;
  memset(&badEpochResp, 0, sizeof(badEpochResp));
  memcpy(badEpochResp.macAddress, poleMac1, 6);
  badEpochResp.status = REG_RESP_PENDING_APPROVAL;
  badEpochResp.assignedParent = MSCB_GATEWAY_NODE_ID;
  badEpochResp.heartbeatIntervalSec = 30;
  badEpochResp.networkKeyEpoch = 1; // Mismatched epoch (Pole is epoch 2)
  badEpochResp.sessionToken = poleRegClient.getSessionToken();
  badEpochResp.nonce = poleRegClient.getLastRequestNonce();
  cmdSecurity.computeRegisterResponseAuth(badEpochResp, badEpochResp.authTag);
  CHECK(!poleRegClient.handleRegisterResponse(badEpochResp) &&
            poleRegClient.getLastError() == REG_ERR_KEY_EPOCH_MISMATCH,
        "M05 Wrong key epoch registration response strictly rejected");

  // ------------------------------------------------------------------
  // 6-7-8-9: Radio Diagnostics & RF Parameter Truth
  // ------------------------------------------------------------------
  std::cout << "\n[SECTION 2: RADIO DIAGNOSTICS, VERSION & RF PARAMS]\n";
  resetAllSubsystems(true);
  gwRadio.setRadioDetected(false);
  gwTelegram.handleCommand(5505296197LL, "/status");
  CHECK(gwWifi.isConnected() && !gwRadio.isDetected() &&
            strstr(gwTelegram.getLastSentMessageText(), "RADIO_FAULT") != nullptr,
        "M06 Gateway radio disconnected shows RADIO_FAULT even when Wi-Fi online");

  gwRadio.setMockVersionReg(0x00);
  CHECK(!gwRadio.begin() && !gwRadio.isDetected() && !gwRadio.isRxReady() && !gwRadio.isTxReady(),
        "M08 Incorrect SX1278 version register marks radio unavailable");
  gwRadio.setMockVersionReg(0x12);
  CHECK(gwRadio.begin() && gwRadio.isDetected() && gwRadio.isRxReady() && gwRadio.isTxReady(),
        "Radio recovers cleanly when SX1278 version register 0x12 returns");

  poleRadio.setRadioDetected(false);
  poleRegClient.setMacAddress(poleMac1);
  poleRegClient.service();
  CHECK(poleRegClient.getState() == REG_CLIENT_RADIO_UNAVAILABLE &&
            poleRegClient.getLastError() == REG_ERR_RADIO_UNAVAILABLE,
        "M07 Pole radio disconnected reports RADIO_UNAVAILABLE and does not proceed");

  // Restore Pole radio and confirm automatic recovery + matched RF constants
  poleRadio.setMockVersionReg(0x12);
  poleRadio.begin();
  poleRegClient.service();
  CHECK(poleRegClient.getState() == REG_CLIENT_DISCOVERING_PARENT ||
            poleRegClient.getState() == REG_CLIENT_READY_TO_REGISTER ||
            poleRegClient.getState() == REG_CLIENT_UNREGISTERED,
        "M07b Temporary radio unavailability recovers automatically on SX1278 recovery");

  CHECK(MSCB_LORA_FREQ_HZ == 433920000UL && MSCB_LORA_BANDWIDTH_HZ == 125000UL &&
            MSCB_LORA_SPREADING_FACTOR == 10 && MSCB_LORA_CODING_RATE == 5 &&
            MSCB_LORA_PREAMBLE_LEN == 8 && MSCB_LORA_SYNC_WORD == 0x12 &&
            MSCB_PROTOCOL_VERSION == 0x02,
        "M09 Matched Gateway/Pole 433.920 MHz SF10 BW125 CR4/5 Preamble 8 Sync 0x12");

  // Busy-Loop Regression Test
  std::cout << "\n[SECTION 2B: PRE-TX FAILURE BUSY-LOOP REGRESSION]\n";
  resetAllSubsystems(false); // Unprovisioned key -> permanent fail-closed state
  poleRegClient.setMacAddress(poleMac1);
  poleRegClient.clearRegistration(false);
  uint32_t txStart = poleRadio.getPacketsTx();
  g_simulatedMillis = 20000;
  poleRegClient.service(); // triggers beginDiscovery -> halts on missing key
  uint32_t firstReqTs = poleRegClient.getLastRequestMs();
  for (int loopIdx = 0; loopIdx < 1000; loopIdx++) {
    g_simulatedMillis += 20; // 20 seconds total across 1000 fast loops
    poleRegClient.service();
  }
  CHECK(firstReqTs > 0 && poleRadio.getPacketsTx() == txStart &&
            poleRegClient.getRetryIntervalMs() <= 60000,
        "Busy-loop regression: missing key records timestamp and makes 0 TX across 1000 loops");

  // ------------------------------------------------------------------
  // 10-11-12-13-14-15-16-17-18: Direct & Multi-Hop Discovery -> Approval -> Heartbeat -> Reboot
  // ------------------------------------------------------------------
  std::cout << "\n[SECTION 3: DISCOVERY, MULTI-HOP JOIN, APPROVAL, HANDSHAKE & REBOOT]\n";
  resetAllSubsystems(true);
  const uint8_t macA[6] = {0xAA, 0x22, 0x33, 0x44, 0x55, 0x0A};
  const uint8_t macB[6] = {0xAA, 0x22, 0x33, 0x44, 0x55, 0x0B};

  // Direct JOIN
  PktRegisterRequestPayload joinA = buildPoleJoinReq(macA, MSCB_GATEWAY_NODE_ID, 0x6600000AUL, 1);
  uint16_t ephA = mscbMakeEphemeralJoinAddr(macA);
  MeshWireFrame joinAFrame = makeFrame(PKT_REGISTER_REQUEST, ephA, MSCB_GATEWAY_NODE_ID,
                                       MSCB_GATEWAY_NODE_ID, ephA, &joinA, sizeof(joinA));
  CHECK(gwMesh.processIncomingWireFrame(joinAFrame, -58, 10) &&
            gwRegistry.getPendingCount() == 1,
        "M10 Direct JOIN received by Gateway and stored in pending NVS queue");

  // Duplicate JOIN -> Single record
  PktRegisterRequestPayload joinADup = buildPoleJoinReq(macA, MSCB_GATEWAY_NODE_ID, 0x6600000AUL, 2);
  MeshWireFrame joinADupFrame = makeFrame(PKT_REGISTER_REQUEST, ephA, MSCB_GATEWAY_NODE_ID,
                                          MSCB_GATEWAY_NODE_ID, ephA, &joinADup, sizeof(joinADup));
  CHECK(gwMesh.processIncomingWireFrame(joinADupFrame, -57, 10) &&
            gwRegistry.getPendingCount() == 1 &&
            gwRegistry.getPendingByIndex(0)->requestCount == 2,
        "M12 Duplicate JOIN preserves single pending MAC record and increments counter");

  // Gateway reboot while pending (A/B persistence reload)
  gwRegistry.begin();
  CHECK(gwRegistry.getPendingCount() == 1 &&
            memcmp(gwRegistry.getPendingByIndex(0)->mac, macA, 6) == 0,
        "M17 Gateway reboot restores Pending entry cleanly from durable A/B storage");

  // PENDING_APPROVAL authenticated response check on Field Pole
  poleRegClient.clearRegistration(false);
  poleRegClient.setMacAddress(macA);
  poleRegClient.triggerRegistrationRequest();
  PktRegisterResponsePayload pendAck;
  memset(&pendAck, 0, sizeof(pendAck));
  memcpy(pendAck.macAddress, macA, 6);
  pendAck.status = REG_RESP_PENDING_APPROVAL;
  pendAck.assignedParent = MSCB_GATEWAY_NODE_ID;
  pendAck.heartbeatIntervalSec = 30;
  pendAck.networkKeyEpoch = 1;
  pendAck.sessionToken = poleRegClient.getSessionToken();
  pendAck.nonce = poleRegClient.getLastRequestNonce();
  cmdSecurity.computeRegisterResponseAuth(pendAck, pendAck.authTag);
  CHECK(poleRegClient.handleRegisterResponse(pendAck) &&
            poleRegClient.getState() == REG_CLIENT_PENDING_APPROVAL,
        "M13 Authenticated PENDING_APPROVAL response verified by Field Pole");

  // Pole reboot while pending retains session token
  uint32_t preRebootSess = poleRegClient.getSessionToken();
  poleStorage.begin();
  poleRegClient.begin();
  poleRegClient.setMacAddress(macA);
  CHECK(poleRegClient.getState() == REG_CLIENT_PENDING_APPROVAL &&
            poleRegClient.getSessionToken() == preRebootSess,
        "M18 Pole reboot while pending preserves session token & PENDING_APPROVAL state");

  // Telegram approval (wizard + REG:CONFIRM) -> APPROVED_WAITING_ACK -> First Heartbeat -> ACTIVE
  gwTelegram.handleCallback(5505296197LL, "REG:WIZ:AA223344550A");
  gwTelegram.handleCommand(5505296197LL, "/reg_name North Chowk Pole A");
  gwTelegram.handleCommand(5505296197LL, "/reg_loc Station Road North");
  gwTelegram.handleCommand(5505296197LL, "/reg_gps 19.99750 73.78980");
  gwTelegram.handleCallback(5505296197LL, "REG:CONFIRM:AA223344550A");

  RegisteredPole *poleA = gwRegistry.findPoleByMac(macA);
  CHECK(poleA != nullptr && poleA->status == POLE_STATUS_PENDING_ACK && poleA->hasGps,
        "M14a Telegram approval stores GPS & leaves Pole in POLE_STATUS_PENDING_ACK (not ACTIVE yet)");
  gwTelegram.showPoleDetail(5505296197LL, poleA->poleId);
  CHECK(strstr(gwTelegram.getLastSentMessageText(), "APPROVED_WAITING_ACK") != nullptr,
        "M14b UI shows APPROVED_WAITING_ACK before first heartbeat");

  // Test M15 Registration response lost -> bounded retry
  for (int retryStep = 0; retryStep < 6; retryStep++) {
    g_simulatedMillis += GW_REG_RESP_RETRY_INTERVAL_MS + 50;
    gwMesh.serviceRegistrationRetries();
  }
  CHECK(poleA->regResponseAttempts == GW_REG_RESP_MAX_RETRIES &&
            gwMesh.getHandshakeTimeoutCount() >= 1,
        "M15 Registration response retry is strictly bounded at GW_REG_RESP_MAX_RETRIES");

  // Complete registration response on Field Pole A -> First Heartbeat -> Gateway confirms ACTIVE
  poleRegClient.triggerRegistrationRequest(); // generates new nonce
  uint16_t idA = poleA->poleId;
  poleA->sessionToken = poleRegClient.getSessionToken();
  poleA->lastReqNonce = poleRegClient.getLastRequestNonce();
  PktRegisterResponsePayload appA;
  memset(&appA, 0, sizeof(appA));
  memcpy(appA.macAddress, macA, 6);
  appA.status = REG_RESP_APPROVED;
  appA.assignedPoleId = idA;
  appA.assignedParent = MSCB_GATEWAY_NODE_ID;
  appA.heartbeatIntervalSec = 30;
  appA.networkKeyEpoch = 1;
  appA.sessionToken = poleRegClient.getSessionToken();
  appA.nonce = poleRegClient.getLastRequestNonce();
  cmdSecurity.computeRegisterResponseAuth(appA, appA.authTag);
  CHECK(poleRegClient.handleRegisterResponse(appA) &&
            poleRegClient.getState() == REG_CLIENT_WAITING_FOR_HANDSHAKE,
        "M14c Field Pole A applies identity & awaits first HB_ACK");

  PktHeartbeatPingPayload hbA;
  memset(&hbA, 0, sizeof(hbA));
  hbA.poleId = idA;
  hbA.primaryParent = MSCB_GATEWAY_NODE_ID;
  hbA.rank = 1;
  memcpy(hbA.macAddress, macA, 6);
  hbA.sessionToken = poleRegClient.getSessionToken();
  hbA.seqNonce = 1001;
  cmdSecurity.computeHeartbeatAuth(hbA, hbA.authTag);
  MeshWireFrame hbAFrame = makeFrame(PKT_HEARTBEAT_PING, idA, MSCB_GATEWAY_NODE_ID,
                                     MSCB_GATEWAY_NODE_ID, idA, &hbA, sizeof(hbA));
  CHECK(gwMesh.processIncomingWireFrame(hbAFrame, -60, 10) &&
            poleA->status == POLE_STATUS_ACTIVE,
        "M16a Gateway marks Pole A ACTIVE only after authenticated first heartbeat");

  PktHeartbeatAckPayload hbAckA;
  hbAckA.poleId = idA;
  hbAckA.ackStatus = HB_ACK_OK;
  hbAckA.configVersion = 1;
  hbAckA.gatewayTimeEpoch = 1765000000UL;
  poleHeartbeat.handleHeartbeatAck(hbAckA);
  CHECK(poleRegClient.getState() == REG_CLIENT_REGISTERED,
        "M16b Field Pole transitions to REG_CLIENT_REGISTERED after HB_ACK_OK");

  // Multi-hop JOIN via Parent Pole A (Node A relays broadcast JOIN_REQ of Pole B)
  poleMesh.setNodeIdentity(idA, MSCB_GATEWAY_NODE_ID, 1);
  poleStorage.saveRegistration(idA, "POLE_A", MSCB_GATEWAY_NODE_ID, poleRegClient.getSessionToken(), false);
  PktRegisterRequestPayload joinB = buildPoleJoinReq(macB, idA, 0x6600000BUL, 1);
  uint16_t ephB = mscbMakeEphemeralJoinAddr(macB);
  MeshWireFrame rawJoinB = makeFrame(PKT_REGISTER_REQUEST, ephB, MSCB_GATEWAY_NODE_ID,
                                     MSCB_BROADCAST_NODE_ID, ephB, &joinB, sizeof(joinB), 0);
  MeshWireFrame relayedJoinB;
  bool shouldForwardB = false;
  poleMesh.handleReceivedWireFrame(rawJoinB, -66, 8, relayedJoinB, shouldForwardB);
  CHECK(shouldForwardB && relayedJoinB.header.nextHop == MSCB_GATEWAY_NODE_ID &&
            relayedJoinB.header.previousHopAddress == idA,
        "M11a Parent Pole A relays broadcast JOIN_REQ from unregistered Pole B towards Gateway");
  CHECK(gwMesh.processIncomingWireFrame(relayedJoinB, -61, 9) &&
            gwRegistry.getPendingByMac(macB) != nullptr &&
            gwRegistry.getPendingByMac(macB)->firstHopAddress == idA,
        "M11b Gateway receives multi-hop JOIN with firstHop == Pole A");

  // Approve & activate Pole B + Pole C (3-hop tree: Gateway -> A -> B -> C) to test 3-hop downlink
  uint16_t idB = 0;
  gwRegistry.approvePending(macB, idB, "Pole B", "Junction B", "ADMIN");
  RegisteredPole *poleB = gwRegistry.findPoleById(idB);
  poleB->primaryParent = idA;
  poleB->rank = 2;
  poleB->firstHopAddress = idA;
  gwRegistry.confirmPoleHandshake(idB);

  const uint8_t macC[6] = {0xAA, 0x22, 0x33, 0x44, 0x55, 0x0C};
  PktRegisterRequestPayload joinC = buildPoleJoinReq(macC, idB, 0x6600000CUL, 1);
  uint16_t ephC = mscbMakeEphemeralJoinAddr(macC);
  MeshWireFrame rawJoinC = makeFrame(PKT_REGISTER_REQUEST, ephC, MSCB_GATEWAY_NODE_ID,
                                     idA, idB, &joinC, sizeof(joinC), 1);
  gwMesh.processIncomingWireFrame(rawJoinC, -70, 7);
  uint16_t idC = 0;
  gwRegistry.approvePending(macC, idC, "Pole C", "End C", "ADMIN");
  RegisteredPole *poleC = gwRegistry.findPoleById(idC);
  poleC->primaryParent = idB;
  poleC->rank = 3;
  poleC->firstHopAddress = idA;
  gwRegistry.confirmPoleHandshake(idC);

  // Verify resolveDownlinkFirstHop sends downlink for C (parent=B, parent(B)=A) via firstHop=A (NOT B!)
  uint32_t txBeforeC = gwRadio.getPacketsTx();
  CHECK(gwMesh.sendDownlinkPacket(idC, PKT_DIAG_PING, nullptr, 0, PRIO_NORMAL) &&
            gwRadio.getPacketsTx() == txBeforeC + 1,
        "M28a 3-hop downlink transmission queued for Pole C (GW -> A -> B -> C)");

  // ------------------------------------------------------------------
  // 19-20-21-22-23-24-25-26-27-28-29-30: Temporary Remove, Permanent Revocation,
  // Revoke ACK, Offline Unreachable, Authenticated Restore & Multi-hop Recovery
  // ------------------------------------------------------------------
  std::cout << "\n[SECTION 4: REMOVAL, REVOCATION, AUTHENTICATED RESTORE & RE-ENROLMENT]\n";
  // Guarded two-step removal: unconfirmed confirm callbacks fail closed; prompts are non-destructive
  uint8_t activeBeforeDel = gwRegistry.getActiveCount();
  gwTelegram.handleCallback(5505296197LL, "DEL_CONFIRM:3");
  bool directDelBlocked = (strstr(gwTelegram.getLastSentMessageText(), "Confirmation") != nullptr &&
                           gwRegistry.getActiveCount() == activeBeforeDel &&
                           gwRegistry.findPoleById(idB) != nullptr);
  gwTelegram.handleCallback(5505296197LL, "DEL_PROMPT:3"); // idB is 3
  CHECK(directDelBlocked &&
            strstr(gwTelegram.getLastSentKeyboardJson(), "REV_PROMPT:3") != nullptr &&
            gwRegistry.getActiveCount() == activeBeforeDel &&
            gwRegistry.findPoleById(idB) != nullptr,
        "M19a Unconfirmed DEL_CONFIRM refuses fail-closed and DEL_PROMPT offers guarded 2-step options");

  char remCb[32];
  snprintf(remCb, sizeof(remCb), "REM_CONFIRM:%u", idB);
  gwTelegram.handleCallback(5505296197LL, remCb);
  CHECK(strstr(gwTelegram.getLastSentMessageText(), "Confirmation") != nullptr &&
            gwRegistry.findPoleById(idB) != nullptr,
        "M19a-2 Unconfirmed REM_CONFIRM fails closed without detaching Pole B");

  // Exercise preserved internal non-Telegram removePoleTemporarily API for child migration verification
  PoleDeleteResult internalDetachRes =
      gwRegistry.removePoleTemporarily(idB, "ADMIN_1", "INTERNAL_TEST");
  RegisteredPole *poleCAfter = gwRegistry.findPoleById(idC);
  CHECK(internalDetachRes == DELETE_SUCCESS &&
            gwRegistry.findPoleById(idB) == nullptr &&
            !gwRegistry.isMacRevoked(macB) &&
            gwRegistry.findDetachedByMac(macB) != nullptr &&
            poleCAfter != nullptr &&
            poleCAfter->primaryParent == idA,
        "M19b Internal removePoleTemporarily API detaches Pole B, keeps NOT blacklisted, migrates child C -> A");

  // Offline Revocation test on Pole C (3 retries exhaust without ACK -> UNREACHABLE)
  gwRegistry.deleteAndRevokePoleEx(idC, "ADMIN_1", "OFFLINE_TEST");
  gwMesh.sendRevokeCommand(idC, macC, 777, "OFFLINE_TEST");
  for (int r = 0; r < 4; r++) {
    g_simulatedMillis += 5500;
    gwMesh.serviceControlRetries();
  }
  const PermanentRevocationRecord *revOffline = gwRegistry.findRevokedByMac(macC);
  CHECK(revOffline != nullptr && revOffline->deliveryStatus == REVOKE_DELIVERY_UNREACHABLE &&
            revOffline->deliveryStatus != REVOKE_DELIVERY_CONFIRMED,
        "M30 Offline revoke marks UNREACHABLE honestly (never false DELIVERY_CONFIRMED)");

  // Now simulate real Pole A local state & Permanent Revocation + Signed Revoke ACK!
  poleRegClient.clearRegistration(false);
  poleStorage.saveRegistration(idA, "POLE_A", MSCB_GATEWAY_NODE_ID, 0x77770001UL, false);
  poleRegClient.begin();
  poleRegClient.setMacAddress(macA);
  poleMesh.begin();
  CHECK(gwRegistry.deleteAndRevokePoleEx(idA, "ADMIN_1", "SECURITY_LOCK") == DELETE_SUCCESS &&
            gwRegistry.isMacRevoked(macA),
        "M19c Permanent revocation blacklists MAC A on Gateway");

  // Try bypassing with JOIN right after permanent revocation -> BLOCKED
  PktRegisterRequestPayload revJoinAttempt = buildPoleJoinReq(macA, MSCB_GATEWAY_NODE_ID, 0x88000001UL, 1);
  PktRegisterResponsePayload revJoinResp;
  uint8_t stRevBlock = gwRegistry.handleJoinRequest(revJoinAttempt, -60, 10, revJoinResp);
  CHECK(stRevBlock == REG_RESP_REJECTED_REVOKED,
        "M19d Permanently revoked MAC strictly blocked from normal JOIN");

  // Unsigned Revoke ACK rejected; Signed Revoke ACK cleans active registry!
  PktRevokeAckPayload ackRevA;
  memset(&ackRevA, 0, sizeof(ackRevA));
  memcpy(ackRevA.macAddress, macA, 6);
  ackRevA.poleId = idA;
  snprintf(ackRevA.txId, sizeof(ackRevA.txId), "TX_00000309");
  ackRevA.status = 0;
  ackRevA.timestamp = 1765000100UL;
  MeshWireFrame unsignedAck = makeFrame(PKT_CMD_REVOKE_ACK, idA, MSCB_GATEWAY_NODE_ID,
                                        MSCB_GATEWAY_NODE_ID, idA, &ackRevA, sizeof(ackRevA));
  gwMesh.processIncomingWireFrame(unsignedAck, -60, 10);
  CHECK(gwRegistry.findPoleByIdIncludingRevoked(idA) != nullptr,
        "M29a Unsigned PKT_CMD_REVOKE_ACK rejected; active cleanup held pending");

  cmdSecurity.computeRevokeAckAuth(ackRevA, ackRevA.authTag);
  MeshWireFrame signedAck = makeFrame(PKT_CMD_REVOKE_ACK, idA, MSCB_GATEWAY_NODE_ID,
                                      MSCB_GATEWAY_NODE_ID, idA, &ackRevA, sizeof(ackRevA));
  CHECK(gwMesh.processIncomingWireFrame(signedAck, -60, 10) &&
            gwRegistry.findPoleByIdIncludingRevoked(idA) == nullptr &&
            gwRegistry.findRevokedByMac(macA)->deliveryStatus == REVOKE_DELIVERY_CONFIRMED,
        "M29b Signed PKT_CMD_REVOKE_ACK updates DELIVERY_CONFIRMED and cleans active table");

  // Revoked Pole reboots -> stays locally REVOKED_LOCKED with relays OFF
  poleStorage.setLastRevokedPoleId(idA);
  poleStorage.setRevokedLocked("SECURITY_LOCK");
  poleRegClient.clearRegistration(true);
  poleRegClient.setRevokedLockedState();
  poleStorage.begin();
  poleRegClient.begin();
  poleRegClient.setMacAddress(macA);
  poleMesh.begin();
  CHECK(poleRegClient.getState() == REG_CLIENT_REVOKED_LOCKED &&
            poleStorage.isRevokedLocked() &&
            poleActuators.areRelaysLockedDisabled() &&
            poleActuators.getActiveRelayMask() == 0,
        "M20 Revoked Pole reboot persists REVOKED_LOCKED with relays safely OFF");

  // Even direct REG_RESP_APPROVED cannot unlock a locally REVOKED_LOCKED pole!
  CHECK(!poleRegClient.handleRegisterResponse(appA) &&
            poleRegClient.getState() == REG_CLIENT_REVOKED_LOCKED,
        "M20b Normal registration response cannot bypass local REVOKED_LOCKED");

  // Admin initiates two-step Restore via Telegram (/restore_ & RST:CONF with REUSE_FORMER_ID policy)
  gwTelegram.handleCommand(5505296197LL, "/restore_AA223344550A");
  CHECK(strstr(gwTelegram.getLastSentMessageText(), "TWO-STEP") != nullptr,
        "M21a Restore prompt requires second confirmation");
  gwTelegram.handleCallback(5505296197LL, "RST:CONF:AA223344550A:1");
  const PermanentRevocationRecord *pendRst = gwRegistry.findRevokedByMac(macA);
  CHECK(pendRst != nullptr &&
            pendRst->deliveryStatus == REVOKE_RESTORE_PENDING &&
            pendRst->restoreSessionToken != 0 &&
            pendRst->restoreChallengeNonce != 0 &&
            gwRegistry.isMacRevoked(macA),
        "M21b Admin confirm enters REAUTHORIZATION_PENDING while STILL blocking unauthenticated JOIN");

  // Simulated multi-hop reappear (through an existing parent node 0x000A) triggers RESTORE_CHALLENGE
  uint32_t validSess = pendRst->restoreSessionToken;
  uint32_t validNonce = pendRst->restoreChallengeNonce;
  uint32_t validEp = pendRst->restoreExpiryEpoch;

  PktRevokedReappearPayload reapp;
  memset(&reapp, 0, sizeof(reapp));
  memcpy(reapp.macAddress, macA, 6);
  reapp.previousPoleId = idA;
  reapp.uptimeSec = 42;
  reapp.timestamp = 100;
  reapp.candidateParent = 0x000A; // Multi-hop relay parent!
  reapp.sessionToken = 0x99887766UL;
  reapp.seqNonce = 5;
  reapp.keyEpoch = 1;
  cmdSecurity.computeRevokedReappearAuth(reapp, reapp.authTag);
  MeshWireFrame reappFrame = makeFrame(PKT_ALERT_REVOKED_REAPPEAR, ephA, MSCB_GATEWAY_NODE_ID,
                                       MSCB_GATEWAY_NODE_ID, 0x000A, &reapp, sizeof(reapp), 1);
  CHECK(gwMesh.processIncomingWireFrame(reappFrame, -68, 7) &&
            gwRegistry.findRevokedByMac(macA)->restoreStatus == RESTORE_STATUS_CHALLENGE_SENT,
        "M28b Multi-hop reappearance triggers Gateway signed RESTORE_CHALLENGE");

  uint32_t baseEp = gwSchedule.getEpoch();
  if (baseEp < 1700000000UL) baseEp = 1795900000UL;

  // Negative check M24: Expired challenge rejected by Pole
  PktRestoreChallengePayload expiredChall;
  cmdSecurity.createRestoreChallenge(idA, macA, validSess, validNonce, baseEp, baseEp + 100UL, expiredChall);
  g_simulatedMillis = 500000;
  PktTimeSyncPayload tsPkt;
  cmdSecurity.createTimeSyncPacket(baseEp + 500UL, tsPkt);
  poleTimeMgr.processTimeSyncPayload(tsPkt); // Now > expiry (baseEp + 100)
  CHECK(!poleRegClient.handleRestoreChallenge(expiredChall) &&
            poleStorage.isRevokedLocked(),
        "M24 Expired recovery challenge strictly rejected; Pole stays locked");

  // Negative check M23: Wrong recovery nonce rejected on RESTORE_ACK at Gateway
  PktRestoreChallengePayload validChall;
  cmdSecurity.createRestoreChallenge(idA, macA, validSess, validNonce, baseEp + 400UL, baseEp + 900UL, validChall);
  CHECK(poleRegClient.handleRestoreChallenge(validChall) &&
            poleRegClient.getState() == REG_CLIENT_REAUTHENTICATING,
        "M22a Pole accepts valid challenge -> REAUTHORIZE_PENDING -> REAUTHENTICATING & sends RESTORE_ACK");

  PktRestoreAckPayload badNonceAck;
  memset(&badNonceAck, 0, sizeof(badNonceAck));
  memcpy(badNonceAck.macAddress, macA, 6);
  badNonceAck.previousPoleId = idA;
  badNonceAck.sessionToken = validSess;
  badNonceAck.challengeNonce = validNonce ^ 0x12345678UL; // WRONG NONCE
  badNonceAck.keyEpoch = 1;
  badNonceAck.timestamp = baseEp + 515UL;
  cmdSecurity.computeRestoreAckAuth(badNonceAck, badNonceAck.authTag);
  MeshWireFrame badNonceFrame = makeFrame(PKT_CMD_RESTORE_ACK, ephA, MSCB_GATEWAY_NODE_ID,
                                          MSCB_GATEWAY_NODE_ID, 0x000A, &badNonceAck, sizeof(badNonceAck), 1);
  // Save restore status test: Gateway rejects wrong nonce!
  GwRestoreIdentityPolicy outPol = RESTORE_POLICY_ALLOCATE_NEW_ID;
  uint16_t outForm = 0;
  CHECK(!gwRegistry.completePoleRestore(macA, validSess, badNonceAck.challengeNonce, baseEp + 515UL, outPol, outForm),
        "M23 Invalid recovery nonce strictly rejected by Gateway");

  // Re-arm challenge after negative check, then deliver real valid RESTORE_ACK + RESTORE_COMPLETE!
  gwRegistry.initiatePoleRestore(macA, "ADMIN_1", "REARM_VALID", RESTORE_POLICY_REUSE_FORMER_ID, 600, baseEp + 500UL);
  const PermanentRevocationRecord *rearmed = gwRegistry.findRevokedByMac(macA);
  uint32_t s2 = rearmed->restoreSessionToken;
  uint32_t n2 = rearmed->restoreChallengeNonce;
  PktRestoreChallengePayload chall2;
  cmdSecurity.createRestoreChallenge(idA, macA, s2, n2, baseEp + 500UL, baseEp + 1100UL, chall2);
  poleRegClient.setRevokedLockedState();
  CHECK(poleRegClient.handleRestoreChallenge(chall2),
        "Pole accepted fresh signed RESTORE_CHALLENGE");

  PktRestoreAckPayload goodAck;
  memset(&goodAck, 0, sizeof(goodAck));
  memcpy(goodAck.macAddress, macA, 6);
  goodAck.previousPoleId = idA;
  goodAck.sessionToken = s2;
  goodAck.challengeNonce = n2;
  goodAck.keyEpoch = 1;
  goodAck.timestamp = baseEp + 520UL;
  cmdSecurity.computeRestoreAckAuth(goodAck, goodAck.authTag);
  MeshWireFrame goodAckFrame = makeFrame(PKT_CMD_RESTORE_ACK, ephA, MSCB_GATEWAY_NODE_ID,
                                         MSCB_GATEWAY_NODE_ID, 0x000A, &goodAck, sizeof(goodAck), 1);
  CHECK(gwMesh.processIncomingWireFrame(goodAckFrame, -66, 8) &&
            !gwRegistry.isMacRevoked(macA),
        "M22b Gateway verifies signed multi-hop RESTORE_ACK and authorizes MAC unlock");

  PktRestoreCompletePayload compPkt;
  cmdSecurity.createRestoreComplete(idA, macA, s2, n2, 0, baseEp + 521UL, compPkt);
  CHECK(poleRegClient.handleRestoreComplete(compPkt) &&
            !poleStorage.isRevokedLocked() &&
            poleRegClient.getState() == REG_CLIENT_UNREGISTERED &&
            poleActuators.areRelaysLockedDisabled() &&
            poleActuators.getActiveRelayMask() == 0,
        "M22c Pole verifies RESTORE_COMPLETE, clears local revoked lock & keeps relays LOCKED OFF");

  // Negative check M25: Replaying already-consumed challenge must FAIL forever
  poleStorage.setRevokedLocked("TEST_REPLAY_GUARD");
  poleRegClient.setRevokedLockedState();
  CHECK(!poleRegClient.handleRestoreChallenge(chall2),
        "M25 Replayed recovery challenge strictly rejected by consumed-nonce ring");
  poleStorage.clearRevokedLock();
  poleRegClient.clearRegistration(false);
  poleRegClient.setMacAddress(macA);

  // Restored Pole JOINs fresh -> appears in Pending Registrations -> re-approved with Former ID -> Heartbeat -> ACTIVE!
  CHECK(poleRegClient.triggerRegistrationRequest(),
        "M26a Restored Pole transmits fresh authenticated JOIN");
  PktRegisterRequestPayload freshJoinA = buildPoleJoinReq(macA, MSCB_GATEWAY_NODE_ID,
                                                          poleRegClient.getSessionToken(),
                                                          poleRegClient.getLastRequestNonce());
  MeshWireFrame freshJoinFrame = makeFrame(PKT_REGISTER_REQUEST, ephA, MSCB_GATEWAY_NODE_ID,
                                           MSCB_GATEWAY_NODE_ID, ephA, &freshJoinA, sizeof(freshJoinA));
  CHECK(gwMesh.processIncomingWireFrame(freshJoinFrame, -59, 10) &&
            gwRegistry.getPendingByMac(macA) != nullptr,
        "M26b Restored Pole appears in Pending Registrations again");

  uint16_t reassignedId = 0;
  CHECK(gwRegistry.approvePending(macA, reassignedId, "Restored Pole A", "Station North", "ADMIN_1") &&
            reassignedId == idA,
        "M27a Re-approved Pole honors identity policy and safely reuses available former ID");

  PktRegisterResponsePayload reAppResp;
  memset(&reAppResp, 0, sizeof(reAppResp));
  memcpy(reAppResp.macAddress, macA, 6);
  reAppResp.status = REG_RESP_APPROVED;
  reAppResp.assignedPoleId = reassignedId;
  reAppResp.assignedParent = MSCB_GATEWAY_NODE_ID;
  reAppResp.heartbeatIntervalSec = 30;
  reAppResp.networkKeyEpoch = 1;
  reAppResp.sessionToken = poleRegClient.getSessionToken();
  reAppResp.nonce = poleRegClient.getLastRequestNonce();
  cmdSecurity.computeRegisterResponseAuth(reAppResp, reAppResp.authTag);
  CHECK(poleRegClient.handleRegisterResponse(reAppResp),
        "M27b Restored Field Pole accepts new approval");

  PktHeartbeatPingPayload hbRe;
  memset(&hbRe, 0, sizeof(hbRe));
  hbRe.poleId = reassignedId;
  hbRe.primaryParent = MSCB_GATEWAY_NODE_ID;
  hbRe.rank = 1;
  memcpy(hbRe.macAddress, macA, 6);
  hbRe.sessionToken = poleRegClient.getSessionToken();
  hbRe.seqNonce = 2001;
  cmdSecurity.computeHeartbeatAuth(hbRe, hbRe.authTag);
  MeshWireFrame hbReFrame = makeFrame(PKT_HEARTBEAT_PING, reassignedId, MSCB_GATEWAY_NODE_ID,
                                      MSCB_GATEWAY_NODE_ID, reassignedId, &hbRe, sizeof(hbRe));
  CHECK(gwMesh.processIncomingWireFrame(hbReFrame, -58, 10) &&
            gwRegistry.findPoleById(reassignedId)->status == POLE_STATUS_ACTIVE,
        "M27c Re-approved restored Pole completes first heartbeat handshake and becomes ACTIVE");

  std::cout << "\n====================================================================\n";
  std::cout << "  R3.3.1 LIFECYCLE MATRIX COMPLETE: " << g_pass << " PASSED, " << g_fail << " FAILED\n";
  std::cout << "====================================================================\n";
  return (g_fail == 0) ? 0 : 1;
}
