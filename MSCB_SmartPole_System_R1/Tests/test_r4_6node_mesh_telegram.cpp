/**
 * @file test_r4_6node_mesh_telegram.cpp
 * @brief MSCB Smart Pole System - 6-Node Multi-Hop Mesh, Sub-Gateway Failover,
 *        Anti-Duplicate Registration & Telegram Down-Pole Control Suite
 */

#define ARDUINO_MOCK_IMPLEMENTATION
#include "ArduinoMock.h"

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
#include "../Gateway_ESP32S3/GwHeartbeatMonitor.h"
#include "../Gateway_ESP32S3/GwMeshCoordinator.h"
#include "../Gateway_ESP32S3/GwNetworkQueue.h"
#include "../Gateway_ESP32S3/GwNodeRegistry.h"
#include "../Gateway_ESP32S3/GwRadioDriver.h"
#include "../Gateway_ESP32S3/GwScheduleManager.h"
#include "../Gateway_ESP32S3/GwTelegramBot.h"
#include "../Gateway_ESP32S3/GwWiFiManager.h"
#include "../MSCBShared/CommandSecurity.h"
#include "../MSCBShared/NetworkTypes.h"
#include "../MSCBShared/Protocol.h"

#include <cmath>
#include <cstring>
#include <iostream>
#include <set>
#include <string>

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

static uint32_t g_mockHookCalls = 0;
static TgTransportOutcome mockTelegramSendHook(int64_t chatId, const char *text,
                                               const char *parseMode,
                                               uint32_t &outRetryAfterSec) {
  (void)chatId;
  (void)text;
  (void)parseMode;
  outRetryAfterSec = 0;
  g_mockHookCalls++;
  return TG_TX_OK;
}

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

static PktRegisterRequestPayload makeJoinPayload(const uint8_t mac[6],
                                                 uint16_t parent,
                                                 uint32_t sessTok,
                                                 uint32_t nonce) {
  PktRegisterRequestPayload req;
  memset(&req, 0, sizeof(req));
  memcpy(req.macAddress, mac, 6);
  req.firmwareVersion = 20;
  req.candidateParent1 = parent;
  req.sessionToken = sessTok;
  req.nonce = nonce;
  cmdSecurity.computeRegisterRequestAuth(req, req.authTag);
  return req;
}

static int countKeyboardButtons(const char *kbJson,
                                std::set<std::string> &callbacks) {
  callbacks.clear();
  if (!kbJson || strlen(kbJson) == 0)
    return 0;
  int count = 0;
  const char *pos = kbJson;
  while ((pos = strstr(pos, "\"callback_data\"")) != nullptr) {
    const char *colon = strchr(pos + 15, ':');
    if (!colon)
      break;
    const char *q1 = strchr(colon, '"');
    if (!q1)
      break;
    const char *q2 = strchr(q1 + 1, '"');
    if (!q2)
      break;
    std::string cb(q1 + 1, (size_t)(q2 - (q1 + 1)));
    callbacks.insert(cb);
    count++;
    pos = q2 + 1;
  }
  return count;
}

int main() {
  std::cout << "============================================================"
               "==========\n";
  std::cout << " R4 VERIFICATION: 6-NODE MESH, SUB-GATEWAYS, ANTI-DUP & "
               "TELEGRAM CTRL\n";
  std::cout << "============================================================"
               "==========\n";

  // Provision valid 32-byte non-default test network key
  uint8_t testKey[MSCB_KEY_LEN_BYTES];
  for (int i = 0; i < MSCB_KEY_LEN_BYTES; i++) {
    testKey[i] = (uint8_t)(0xA5U ^ (i * 11U + 3U));
  }
  cmdSecurity.provisionKey(testKey, MSCB_KEY_LEN_BYTES, 1);

  gwRegistry.begin();
  gwMesh.begin();
  gwHeartbeat.begin();
  gwSchedule.begin();
  gwTelegram.begin();
  int64_t adminIds[1] = {5505296197LL};
  gwTelegram.setTestAllowlistOverride(adminIds, 1);
  gwTelegram.setMockSendHook(mockTelegramSendHook);
  gwRadio.begin();
  gwWifi.setConnected(true);

  // ------------------------------------------------------------------
  // 1. Production Safety Lock Integrity on Host Build
  // ------------------------------------------------------------------
  std::cout << "\n[1. PRODUCTION SAFETY LOCK UNCHANGED ON HOST BUILD]\n";
  PoleActuators prodAct;
  prodAct.init();
  CHECK(MSCB_RELAYS_LOCKED_DISABLED == 1,
        "R4.1a Host build keeps MSCB_RELAYS_LOCKED_DISABLED == 1 by default");
  CHECK(prodAct.areRelaysLockedDisabled(),
        "R4.1b Relays stay safety-locked in host build without PoleSecrets.h");

  // ------------------------------------------------------------------
  // 2. Nonce Ring + Ephemeral Address Collision + Unconfirmed Parent Guard
  // ------------------------------------------------------------------
  std::cout << "\n[2. HANDSHAKE NONCE RING & EPHEMERAL 0xFE.. DISAMBIGUATION]\n";
  const uint8_t macA[6] = {0x10, 0x22, 0x33, 0x44, 0x00, 0x0A};
  const uint8_t macB[6] = {0x10, 0x22, 0x33, 0x44, 0x80, 0x0A};
  uint16_t ephA = mscbMakeEphemeralJoinAddr(macA);
  uint16_t ephB = mscbMakeEphemeralJoinAddr(macB);

  poleStorage.begin();
  poleStorage.clearRegistration();
  poleRadio.begin();
  poleRadio.setRadioDetected(true);
  poleMesh.begin();
  poleRegClient.begin();
  poleRegClient.setMacAddress(macA);

  // Two distinct poles send same ephemeral seq=500 -> neither suppressed by MAC-hashed dup cache
  PktRegisterRequestPayload joinA1 =
      makeJoinPayload(macA, MSCB_GATEWAY_NODE_ID, 0x51000001UL, 0x11110001UL);
  PktRegisterRequestPayload joinB1 =
      makeJoinPayload(macB, MSCB_GATEWAY_NODE_ID, 0x52000001UL, 0x22220001UL);

  MeshWireFrame fEph1 =
      makeFrame(PKT_REGISTER_REQUEST, ephA, MSCB_GATEWAY_NODE_ID,
                MSCB_GATEWAY_NODE_ID, ephA, &joinA1, sizeof(joinA1), 0);
  fEph1.header.seqNumber = 500;
  fEph1.header.hopAuthToken = cmdSecurity.computeFrameHopAuthToken(fEph1);

  MeshWireFrame fEph2 =
      makeFrame(PKT_REGISTER_REQUEST, ephA, MSCB_GATEWAY_NODE_ID,
                MSCB_GATEWAY_NODE_ID, ephA, &joinB1, sizeof(joinB1), 0);
  fEph2.header.seqNumber = 500; // Identical (src, seq) but different MAC!
  fEph2.header.hopAuthToken = cmdSecurity.computeFrameHopAuthToken(fEph2);

  CHECK(gwMesh.processIncomingWireFrame(fEph1, -60, 9),
        "R4.2a First ephemeral JOIN accepted");
  CHECK(gwMesh.processIncomingWireFrame(fEph2, -62, 8) &&
            gwRegistry.getPendingByMac(macB) != nullptr,
        "R4.2b Second pole sharing ephemeral src & seq is NOT suppressed in "
        "dup cache");

  // Unapproved (0xFE..) / awaiting-handshake node must NOT act as Sub-Gateway relay
  PktRegisterRequestPayload joinChildViaUnreg =
      makeJoinPayload(macB, poleMesh.getMyNodeId(), 0x52000002UL, 0x22220002UL);
  MeshWireFrame fRelayByUnreg = makeFrame(
      PKT_REGISTER_REQUEST, ephB, MSCB_GATEWAY_NODE_ID, MSCB_BROADCAST_NODE_ID,
      ephB, &joinChildViaUnreg, sizeof(joinChildViaUnreg), 0);
  MeshWireFrame fOutUnreg;
  bool sendUnreg = false;
  poleMesh.handleReceivedWireFrame(fRelayByUnreg, -65, 8, fOutUnreg,
                                   sendUnreg);
  CHECK(!poleMesh.isGatewayReachable() && !sendUnreg,
        "R4.2c Unapproved pole refuses Sub-Gateway JOIN relay");

  // Gateway also rejects JOIN relayed by unknown/unregistered parent 0x0077
  PktRegisterRequestPayload joinBadRelay =
      makeJoinPayload(macB, 0x0077, 0x52000003UL, 0x22220003UL);
  MeshWireFrame fBadRelay =
      makeFrame(PKT_REGISTER_REQUEST, ephB, MSCB_GATEWAY_NODE_ID,
                MSCB_GATEWAY_NODE_ID, 0x0077, &joinBadRelay, sizeof(joinBadRelay), 1);
  uint8_t pendBeforeBad = gwRegistry.getPendingCount();
  uint32_t invBeforeBad = gwMesh.getInvalidPacketsCount();
  gwMesh.processIncomingWireFrame(fBadRelay, -66, 7);
  CHECK(gwMesh.getInvalidPacketsCount() == invBeforeBad + 1 &&
            gwRegistry.getPendingCount() == pendBeforeBad,
        "R4.2d Gateway rejects PKT_REGISTER_REQUEST relayed by unregistered hop");

  // ------------------------------------------------------------------
  // 3. Telegram Wizard UX, Substring Collision Fix, REG:SKIP:<mac>, Anti-Dup
  // ------------------------------------------------------------------
  std::cout << "\n[3. TELEGRAM REGISTRATION WIZARD, REG:SKIP:<MAC> & ANTI-DUP]\n";
  const int64_t chatId = 5505296197LL;
  gwTelegram.handleCallback(chatId, "REG:WIZ:10223344000A");
  CHECK(gwTelegram.getActiveWizard().active,
        "R4.3a Wizard activated for Pole A (10223344000A)");

  // Word "Poles" previously matched strstr("Poles") -> opened Poles Menu!
  gwTelegram.handleCommand(chatId, "/reg_name Poles Junction A");
  PendingRegistration *pendA = gwRegistry.getPendingByMac(macA);
  CHECK(pendA != nullptr &&
            strcmp(pendA->draftDisplayName, "Poles Junction A") == 0,
        "R4.3b /reg_name containing 'Poles' saved cleanly without shortcut hijack");

  // Word "Voltage" previously matched strstr("Voltage") -> opened Voltage Dashboard!
  gwTelegram.handleCommand(chatId, "Voltage Sub Station A");
  CHECK(pendA != nullptr &&
            strcmp(pendA->draftLocation, "Voltage Sub Station A") == 0,
        "R4.3c Plain-text Step 2 containing 'Voltage' saved as Location");

  // Test @botname suffix stripping & slashless reg_area
  gwTelegram.handleCommand(chatId, "reg_area North Zone | Gate 1");
  CHECK(pendA != nullptr && strcmp(pendA->draftArea, "North Zone") == 0 &&
            strcmp(pendA->draftLandmark, "Gate 1") == 0,
        "R4.3d Slashless 'reg_area' parsed correctly");

  // Clear RAM active wizard (simulates reboot), then tap MAC-encoded REG:SKIP:<mac>
  gwTelegram.resetActiveWizard();
  gwTelegram.handleCallback(chatId, "REG:SKIP:10223344000A");
  CHECK(gwTelegram.getActiveWizard().active &&
            gwTelegram.getActiveWizard().currentStep == 4,
        "R4.3e REG:SKIP:<mac> works even without pre-loaded RAM wizard");

  // Duplicate Name Rejection across Pending / Active
  gwTelegram.handleCallback(chatId, "REG:WIZ:10223344800A");
  gwTelegram.handleCommand(chatId, "/reg_name   poles junction a  ");
  PendingRegistration *pendB = gwRegistry.getPendingByMac(macB);
  CHECK(pendB != nullptr && strlen(pendB->draftDisplayName) == 0,
        "R4.3f Case-insensitive trimmed duplicate Display Name rejected");

  // Approve Pole A -> should display Post-Approval Pole Status Card (with P_SEL:2 button)
  gwTelegram.clearLastSent();
  gwTelegram.handleCallback(chatId, "REG:CONFIRM:10223344000A");
  RegisteredPole *poleA = gwRegistry.findPoleByMac(macA);
  CHECK(poleA != nullptr &&
            strstr(gwTelegram.getLastSentMessageText(), "APPROVED") != nullptr &&
            strstr(gwTelegram.getLastSentKeyboardJson(), "P_SEL:") != nullptr,
        "R4.3g Post-approval shows Pole Status Card with Open Control button");

  // Verify A cannot act as Sub-Gateway BEFORE receiving HB_ACK_OK (must become OK pole first)
  poleMesh.resetToUnassignedIdentity(macA, false);
  poleRegClient.setMacAddress(macA);
  poleRegClient.triggerRegistrationRequest();
  PktRegisterResponsePayload appRespA;
  memset(&appRespA, 0, sizeof(appRespA));
  memcpy(appRespA.macAddress, macA, 6);
  appRespA.status = REG_RESP_APPROVED;
  appRespA.assignedPoleId = poleA->poleId;
  appRespA.assignedParent = MSCB_GATEWAY_NODE_ID;
  appRespA.heartbeatIntervalSec = 30;
  appRespA.networkKeyEpoch = cmdSecurity.getActiveKeyEpoch();
  appRespA.sessionToken = poleRegClient.getSessionToken();
  appRespA.nonce = poleRegClient.getLastRequestNonce();
  cmdSecurity.computeRegisterResponseAuth(appRespA, appRespA.authTag);
  poleRegClient.handleRegisterResponse(appRespA);
  CHECK(poleRegClient.getState() == REG_CLIENT_WAITING_FOR_HANDSHAKE,
        "R4.3h-pre Node A transitions into REG_CLIENT_WAITING_FOR_HANDSHAKE");
  delay(2000);
  uint32_t txBeforeOkA = poleRadio.getPacketsTx();
  poleMesh.service();
  CHECK(poleRadio.getPacketsTx() == txBeforeOkA,
        "R4.3h Node A in WAITING_FOR_HANDSHAKE does NOT emit Sub-Gateway beacons yet");

  // Confirm handshake on Gateway & Pole A -> A becomes OK pole & sends prompt initial beacon
  gwRegistry.confirmPoleHandshake(poleA->poleId);
  poleRegClient.confirmHandshakeComplete();
  poleMesh.service();
  CHECK(poleRadio.getPacketsTx() > txBeforeOkA,
        "R4.3i Confirmed OK Pole A promptly emits initial Sub-Gateway beacon");

  // Complete Pole B approval & handshake as 2nd direct OK Sub-Gateway
  gwTelegram.handleCallback(chatId, "REG:WIZ:10223344800A");
  gwTelegram.handleCommand(chatId, "reg_name SubGateway B");
  gwTelegram.handleCommand(chatId, "reg_loc East Corridor");
  gwTelegram.handleCallback(chatId, "REG:CONFIRM:10223344800A");
  RegisteredPole *poleB = gwRegistry.findPoleByMac(macB);
  if (poleB)
    gwRegistry.confirmPoleHandshake(poleB->poleId);
  CHECK(poleB != nullptr && poleB->status == POLE_STATUS_ACTIVE &&
            poleA->poleId != poleB->poleId,
        "R4.3j Both Direct Sub-Gateways A and B active under Gateway");

  // ------------------------------------------------------------------
  // 4. Register Remaining 4 Distant Poles (C, D via A; E via B; F via C = 3 hops!)
  // ------------------------------------------------------------------
  std::cout << "\n[4. 6-NODE MESH TOPOLOGY (GW <-> A,B <-> C,D,E <-> F)]\n";
  const uint8_t macC[6] = {0x10, 0x22, 0x33, 0x44, 0x00, 0x0C};
  const uint8_t macD[6] = {0x10, 0x22, 0x33, 0x44, 0x00, 0x0D};
  const uint8_t macE[6] = {0x10, 0x22, 0x33, 0x44, 0x00, 0x0E};
  const uint8_t macF[6] = {0x10, 0x22, 0x33, 0x44, 0x00, 0x0F};

  auto registerViaHop = [&](const uint8_t mac[6], uint16_t parId, uint16_t firstHop,
                            const char *name, const char *loc, uint32_t tok,
                            uint32_t nonce) -> RegisteredPole * {
    uint16_t eph = mscbMakeEphemeralJoinAddr(mac);
    PktRegisterRequestPayload rq = makeJoinPayload(mac, parId, tok, nonce);
    uint8_t hc = (firstHop == parId) ? 1 : 2;
    MeshWireFrame jf =
        makeFrame(PKT_REGISTER_REQUEST, eph, MSCB_GATEWAY_NODE_ID,
                  MSCB_GATEWAY_NODE_ID, firstHop, &rq, sizeof(rq), hc);
    gwMesh.processIncomingWireFrame(jf, -70, 7);
    uint16_t outId = 0;
    gwRegistry.approvePending(mac, outId, name, loc, "ADMIN_1");
    RegisteredPole *rp = gwRegistry.findPoleByMac(mac);
    if (rp) {
      rp->firstHopAddress = firstHop;
      gwRegistry.confirmPoleHandshake(rp->poleId);
    }
    return rp;
  };

  RegisteredPole *poleC = registerViaHop(
      macC, poleA->poleId, poleA->poleId, "Pole C", "West Branch 1", 0x5301, 1);
  RegisteredPole *poleD = registerViaHop(
      macD, poleA->poleId, poleA->poleId, "Pole D", "West Branch 2", 0x5401, 2);
  RegisteredPole *poleE = registerViaHop(
      macE, poleB->poleId, poleB->poleId, "Pole E", "East Branch 1", 0x5501, 3);
  RegisteredPole *poleF = registerViaHop(
      macF, poleC->poleId, poleA->poleId, "Pole F", "Far End 3-Hop", 0x5601, 4);

  CHECK(poleC && poleD && poleE && poleF &&
            poleC->primaryParent == poleA->poleId && poleC->rank == 2 &&
            poleF->primaryParent == poleC->poleId && poleF->rank == 3,
        "R4.4a 6-pole multi-hop hierarchy A/B->C/D/E->F (rank 1..3) stored");

  // Multi-hop router instances for A (rank 1) and C (rank 2)
  PoleMeshRouter routerA;
  routerA.begin();
  routerA.setNodeIdentity(poleA->poleId, MSCB_GATEWAY_NODE_ID, 1);

  PoleMeshRouter routerC;
  routerC.begin();
  routerC.setNodeIdentity(poleC->poleId, poleA->poleId, 2);

  // Test Broadcast Downlink Forwarding: PKT_CMD_TIME_SYNC from GW -> A -> C
  PktTimeSyncPayload syncPkt;
  cmdSecurity.createTimeSyncPacket(1795436000UL, syncPkt);
  MeshWireFrame syncGwFrame =
      makeFrame(PKT_CMD_TIME_SYNC, MSCB_GATEWAY_NODE_ID, MSCB_BROADCAST_NODE_ID,
                MSCB_BROADCAST_NODE_ID, MSCB_GATEWAY_NODE_ID, &syncPkt,
                sizeof(syncPkt), 0);

  MeshWireFrame syncOutA, syncOutC;
  bool fwdSyncA = false, fwdSyncC = false;
  bool forA = routerA.handleReceivedWireFrame(syncGwFrame, -58, 10, syncOutA,
                                              fwdSyncA);
  bool forC =
      routerC.handleReceivedWireFrame(syncOutA, -66, 8, syncOutC, fwdSyncC);
  CHECK(forA && fwdSyncA && syncOutA.header.hopCount == 1 &&
            syncOutA.header.previousHopAddress == poleA->poleId && forC &&
            fwdSyncC && syncOutC.header.hopCount == 2 &&
            syncOutC.header.previousHopAddress == poleC->poleId,
        "R4.4b Broadcast PKT_CMD_TIME_SYNC consumed & forwarded GW->A->C->F");

  // Child heartbeat establishes trackedChild C on A, and grandchild F (via C) on A
  MeshWireFrame hbFromC = makeFrame(PKT_HEARTBEAT_PING, poleC->poleId,
                                    MSCB_GATEWAY_NODE_ID, poleA->poleId,
                                    poleC->poleId, nullptr, 0, 0);
  hbFromC.header.seqNumber = 5000;
  hbFromC.header.hopAuthToken = cmdSecurity.computeFrameHopAuthToken(hbFromC);
  MeshWireFrame tmpOut;
  bool tmpSend = false;
  routerA.handleReceivedWireFrame(hbFromC, -65, 9, tmpOut, tmpSend);

  MeshWireFrame hbFromF = makeFrame(PKT_HEARTBEAT_PING, poleF->poleId,
                                    MSCB_GATEWAY_NODE_ID, poleA->poleId,
                                    poleC->poleId, nullptr, 0, 1);
  hbFromF.header.seqNumber = 200;
  hbFromF.header.hopAuthToken = cmdSecurity.computeFrameHopAuthToken(hbFromF);
  routerA.handleReceivedWireFrame(hbFromF, -67, 8, tmpOut, tmpSend);

  // Test Child Reboot Sequence Resync (C reboots after 20s and sends seq=3)
  delay(20000);
  MeshWireFrame hbFromCReboot = makeFrame(PKT_HEARTBEAT_PING, poleC->poleId,
                                          MSCB_GATEWAY_NODE_ID, poleA->poleId,
                                          poleC->poleId, nullptr, 0, 0);
  hbFromCReboot.header.seqNumber = 3;
  hbFromCReboot.header.hopAuthToken =
      cmdSecurity.computeFrameHopAuthToken(hbFromCReboot);
  routerA.handleReceivedWireFrame(hbFromCReboot, -64, 9, tmpOut, tmpSend);
  const TrackedChildNode *tcC = routerA.findTrackedChild(poleC->poleId);
  CHECK(tcC != nullptr && tcC->lastSeqNumber == 3 &&
            tcC->state == CHILD_STATE_ONLINE,
        "R4.4c Sub-Gateway A accepts rebooted child C sequence reset (5000->3)");

  // 3-hop Downlink Relay: GW sends feeder command for F -> firstHop A -> C -> F
  uint32_t txBeforeF = gwRadio.getPacketsTx();
  uint32_t fSeq = 0;
  gwSchedule.getEpoch();
  bool sentF = gwMesh.sendFeederCommand(poleF->poleId, 2, 1, 0, fSeq, chatId);
  CHECK(sentF && gwRadio.getPacketsTx() == txBeforeF + 1,
        "R4.4d 3-hop downlink feeder command dispatched from Gateway toward F");
  // Simulate Sub-Gateway A relaying to nextHop C
  MeshWireFrame dlToF =
      makeFrame(PKT_CMD_FEEDER_SWITCH, MSCB_GATEWAY_NODE_ID, poleF->poleId,
                poleA->poleId, MSCB_GATEWAY_NODE_ID, nullptr, 0, 0);
  MeshWireFrame dlViaA;
  bool fwdDlA = false;
  routerA.handleReceivedWireFrame(dlToF, -60, 9, dlViaA, fwdDlA);
  CHECK(fwdDlA && dlViaA.header.nextHop == poleC->poleId &&
            dlViaA.header.previousHopAddress == poleA->poleId,
        "R4.4e Sub-Gateway A forwards 3-hop downlink toward direct child C");

  // ------------------------------------------------------------------
  // 5. Failover, Dead Parent Eviction & Stale Child-Offline Suppression
  // ------------------------------------------------------------------
  std::cout << "\n[5. SUB-GATEWAY FAILOVER, STALE ALERT SUPPRESSION & PING]\n";
  routerC.updateNeighborsFromBeacon(poleA->poleId, 1, MSCB_GATEWAY_NODE_ID, -60,
                                    9);
  routerC.updateNeighborsFromBeacon(poleB->poleId, 1, MSCB_GATEWAY_NODE_ID, -68,
                                    7);
  routerC.selectBestParents();
  CHECK(routerC.getPrimaryParent() == poleA->poleId &&
            routerC.getBackupParent() == poleB->poleId,
        "R4.5a Pole C selects A as primary and B as backup parent");

  // Simulate A power loss for >90s, while B still refreshes its beacon
  delay(95000);
  routerC.updateNeighborsFromBeacon(poleB->poleId, 1, MSCB_GATEWAY_NODE_ID, -67,
                                    8);
  routerC.triggerFailover();
  CHECK(routerC.getPrimaryParent() == poleB->poleId &&
            routerC.getNeighborCount() == 1 &&
            routerC.consumeHeartbeatTrigger(),
        "R4.5b Failover switches C->B, evicts dead neighbor A, & triggers immediate HB");

  // Gateway learns C roamed to B via heartbeat
  gwRegistry.updateNodeTelemetry(poleC->poleId, poleB->poleId, 0, 2, 0, 0, 0,
                                 230.0f, 1.2f, -66, 8, 0, 0);
  uint32_t gwEp = gwSchedule.getEpoch();
  gwHeartbeat.onHeartbeatReceived(poleC->poleId, gwEp);
  GwAlertEvent dummyEv;
  while (gwHeartbeat.popNextAlert(dummyEv)) {}

  // Now delayed Sub-Gateway A reports stale CHILD_OFFLINE(child=C, parent=A) -> SUPPRESSED!
  gwHeartbeat.recordChildOfflineFromParent(poleC->poleId, poleA->poleId, gwEp,
                                           "TIMEOUT");
  CHECK(!gwHeartbeat.hasPendingAlert() &&
            gwHeartbeat.getPoleState(poleC->poleId) == POLE_STATE_ONLINE,
        "R4.5c Stale CHILD_OFFLINE from old parent A suppressed after C roamed to B");

  // Now simulate real down-pole event for Pole D -> Telegram alert with <= 6 action buttons
  gwHeartbeat.onHeartbeatReceived(poleD->poleId, gwEp);
  gwHeartbeat.checkHealth(gwEp + 130); // Pole D times out (>120s)
  gwTelegram.resetNotificationQueue();
  gwTelegram.clearLastSent();
  gwTelegram.service();
  std::set<std::string> alertCallbacks;
  int alertBtnCnt = countKeyboardButtons(gwTelegram.getLastSentKeyboardJson(),
                                         alertCallbacks);
  CHECK(alertBtnCnt >= 4 && alertBtnCnt <= 6 &&
            alertCallbacks.size() == (size_t)alertBtnCnt &&
            strstr(gwTelegram.getLastSentKeyboardJson(), "PING_POLE:") !=
                nullptr &&
            strstr(gwTelegram.getLastSentKeyboardJson(), "MENU:FDR:0") !=
                nullptr,
        "R4.5d Down-pole alert includes <=6-button direct Ping & All-Pole Control keyboard");

  // Simulate manual Telegram Ping button press & PONG reception
  uint32_t txBeforePing = gwRadio.getPacketsTx();
  gwTelegram.handleCallback(chatId, "PING_POLE:4");
  CHECK(gwRadio.getPacketsTx() == txBeforePing + 1,
        "R4.5e PING_POLE button dispatches PKT_DIAG_PING over LoRa mesh");

  uint8_t pongPay[3] = {(uint8_t)(-63 & 0xFF), (uint8_t)((-63 >> 8) & 0xFF),
                        (uint8_t)9};
  MeshWireFrame pongFrame =
      makeFrame(PKT_DIAG_PONG, poleC->poleId, MSCB_GATEWAY_NODE_ID,
                MSCB_GATEWAY_NODE_ID, poleB->poleId, pongPay, sizeof(pongPay), 1);
  gwMesh.processIncomingWireFrame(pongFrame, -61, 10);
  gwTelegram.clearLastSent();
  gwTelegram.service();
  CHECK(strstr(gwTelegram.getLastSentMessageText(), "PONG RECEIVED") != nullptr,
        "R4.5f PONG triggers RTT/RSSI/SNR Telegram confirmation card");

  // Electrical fault packet (PKT_ALERT_OVERCURRENT) -> Telegram alert
  PktElectricalAlertPayload elec;
  memset(&elec, 0, sizeof(elec));
  elec.poleId = poleE->poleId;
  elec.alertCode = ELEC_ALERT_OVERCURRENT;
  elec.feederMask = 0x04;
  elec.busVoltageV = 232.5f;
  elec.peakCurrentA = 18.4f;
  elec.timestampSec = gwEp;
  MeshWireFrame elecFrame =
      makeFrame(PKT_ALERT_OVERCURRENT, poleE->poleId, MSCB_GATEWAY_NODE_ID,
                MSCB_GATEWAY_NODE_ID, poleB->poleId, &elec, sizeof(elec), 1);
  gwMesh.processIncomingWireFrame(elecFrame, -64, 8);
  gwTelegram.resetNotificationQueue();
  gwTelegram.clearLastSent();
  gwTelegram.service();
  CHECK(strstr(gwTelegram.getLastSentMessageText(), "OVERCURRENT") != nullptr &&
            strstr(gwTelegram.getLastSentKeyboardJson(), "P_ALL_OFF_CONFIRM:") !=
                nullptr,
        "R4.5g Electrical fault packet triggers Telegram alert with feeder cutoff controls");

  // Verify showPoleDetail surfaces parent & Sub-Gateway children topology
  gwTelegram.clearLastSent();
  gwTelegram.handleCallback(chatId, "P_SEL:2");
  CHECK(strstr(gwTelegram.getLastSentMessageText(), "Sub-Gateway") != nullptr &&
            strstr(gwTelegram.getLastSentMessageText(), "GATEWAY (0x0001)") !=
                nullptr,
        "R4.5h showPoleDetail surfaces Gateway parent and Sub-Gateway children");

  // ------------------------------------------------------------------
  // 6. P0 End-to-End Registration, Parent Selection, Timeout & Reboot Survival
  // ------------------------------------------------------------------
  std::cout << "\n[6. P0 COMPLETE REGISTRATION FLOW, PARENT SELECTION & REBOOT SURVIVAL]\n";
  const uint8_t macG[6] = {0x10, 0x22, 0x33, 0x44, 0x00, 0x10};
  const uint16_t ephG = mscbMakeEphemeralJoinAddr(macG);

  poleStorage.begin();
  poleStorage.clearRegistration(false);
  poleRadio.begin();
  poleRadio.setRadioDetected(true);
  poleMesh.begin();
  poleRegClient.begin();
  poleRegClient.setMacAddress(macG);
  poleHeartbeat.begin();

  // Discover Pole G via Gateway and ensure discovery alert carries Register Pole button
  CHECK(poleRegClient.triggerRegistrationRequest(),
        "R4.6a Pole G transmits initial JOIN_REQ #1");
  const uint32_t nonceG1 = poleRegClient.getLastRequestNonce();
  const uint32_t sessG = poleRegClient.getSessionToken();

  // Simulate lost PENDING_APPROVAL ACK so Pole G retries JOIN_REQ #2 while WAITING_FOR_GATEWAY
  poleRegClient.service(); // REQUEST_TRANSMITTED -> WAITING_FOR_GATEWAY
  g_simulatedMillis += 13000;
  poleRegClient.service(); // retries JOIN_REQ #2 with nonceG2
  const uint32_t nonceG2 = poleRegClient.getLastRequestNonce();
  CHECK(nonceG2 != nonceG1 &&
            poleRegClient.getState() == REG_CLIENT_REQUEST_TRANSMITTED,
        "R4.6b Lost ACK triggers JOIN_REQ #2 with incremented nonce");

  // Deliver delayed REG_RESP_PENDING_APPROVAL matching earlier nonceG1
  PktRegisterResponsePayload delayedPendAck;
  memset(&delayedPendAck, 0, sizeof(delayedPendAck));
  memcpy(delayedPendAck.macAddress, macG, 6);
  delayedPendAck.status = REG_RESP_PENDING_APPROVAL;
  delayedPendAck.assignedParent = poleA->poleId;
  delayedPendAck.heartbeatIntervalSec = 30;
  delayedPendAck.networkKeyEpoch = cmdSecurity.getActiveKeyEpoch();
  delayedPendAck.sessionToken = sessG;
  delayedPendAck.nonce = nonceG1;
  cmdSecurity.computeRegisterResponseAuth(delayedPendAck, delayedPendAck.authTag);
  CHECK(poleRegClient.handleRegisterResponse(delayedPendAck) &&
            poleRegClient.getState() == REG_CLIENT_PENDING_APPROVAL,
        "R4.6c Field Pole accepts delayed response matching earlier session nonce in ring");

  // Bogus unrelated nonce still rejected even in pending session
  PktRegisterResponsePayload bogusNonceResp = delayedPendAck;
  bogusNonceResp.nonce = nonceG2 + 77U;
  cmdSecurity.computeRegisterResponseAuth(bogusNonceResp, bogusNonceResp.authTag);
  CHECK(!poleRegClient.handleRegisterResponse(bogusNonceResp) &&
            poleRegClient.getLastError() == REG_ERR_NONCE_MISMATCH,
        "R4.6d Unrelated nonce still fails closed with REG_ERR_NONCE_MISMATCH");

  // Gateway ingests JOIN_REQ #1/#2 and notifies Telegram with Register Pole button
  PktRegisterRequestPayload reqG = makeJoinPayload(macG, poleA->poleId, sessG, nonceG2);
  MeshWireFrame jfG = makeFrame(PKT_REGISTER_REQUEST, ephG, MSCB_GATEWAY_NODE_ID,
                                MSCB_GATEWAY_NODE_ID, poleA->poleId, &reqG, sizeof(reqG), 1);
  CHECK(gwMesh.processIncomingWireFrame(jfG, -68, 8) &&
            gwRegistry.hasPendingRegistrationAlert(),
        "R4.6e Gateway queues Pole G and raises pending notification");

  gwTelegram.resetNotificationQueue();
  gwTelegram.clearLastSent();
  g_simulatedMillis += 7000;
  gwTelegram.service();
  CHECK(strstr(gwTelegram.getLastSentMessageText(), "NEW POLE REGISTRATION REQUEST") != nullptr &&
            strstr(gwTelegram.getLastSentKeyboardJson(), "Register Pole") != nullptr &&
            strstr(gwTelegram.getLastSentKeyboardJson(), "REG:WIZ:102233440010") != nullptr,
        "R4.6f Discovery Telegram notification includes clickable Register Pole button");

  // Run full wizard: Register button -> Name -> Location -> Parent Selection -> Confirm
  gwTelegram.handleCallback(chatId, "REG:WIZ:102233440010");
  gwTelegram.handleCommand(chatId, "/reg_name Junction Pole G");
  gwTelegram.handleCommand(chatId, "/reg_loc West Sector 9");
  PendingRegistration *pendG = gwRegistry.getPendingByMac(macG);
  CHECK(pendG != nullptr && pendG->wizardStep == 3 &&
            strstr(gwTelegram.getLastSentKeyboardJson(), "REG:PAR:102233440010:1") != nullptr &&
            strstr(gwTelegram.getLastSentKeyboardJson(), "REG:PAR:102233440010:2") != nullptr,
        "R4.6g Wizard Step 3 offers Gateway & active Sub-Gateway parent selection buttons");

  // Invalid parent rejected safely
  gwTelegram.handleCommand(chatId, "/reg_parent 9999");
  CHECK(pendG->draftSelectedParent == 0 &&
            strstr(gwTelegram.getLastSentMessageText(), "Invalid/ineligible parent") != nullptr,
        "R4.6h Ineligible parent ID cleanly rejected");

  // Choose Sub-Gateway A via inline button -> advances to Step 4 Review Card
  char parCb[40];
  snprintf(parCb, sizeof(parCb), "REG:PAR:102233440010:%u", (unsigned)poleA->poleId);
  gwTelegram.handleCallback(chatId, parCb);
  CHECK(pendG->draftSelectedParent == poleA->poleId && pendG->wizardStep == 4 &&
            strstr(gwTelegram.getLastSentMessageText(), "REVIEW CARD") != nullptr,
        "R4.6i Selecting Sub-Gateway A saves parent and advances to Review Card");

  // Approve via REG:CONFIRM -> must NOT falsely claim REGISTERED before handshake
  const uint8_t activeBeforeG = gwRegistry.getActiveCount();
  gwTelegram.clearLastSent();
  gwTelegram.handleCallback(chatId, "REG:CONFIRM:102233440010");
  RegisteredPole *poleG = gwRegistry.findPoleByMac(macG);
  CHECK(poleG != nullptr && gwRegistry.getActiveCount() == activeBeforeG + 1 &&
            poleG->status == POLE_STATUS_PENDING_ACK &&
            poleG->primaryParent == poleA->poleId &&
            strstr(gwTelegram.getLastSentMessageText(), "AWAITING HANDSHAKE") != nullptr &&
            strstr(gwTelegram.getLastSentMessageText(), "APPROVED & REGISTERED") == nullptr,
        "R4.6j Approval dispatches LoRa response & reports AWAITING HANDSHAKE (no false success)");

  // Duplicate button presses (CONFIRM / APP / WIZ / /approve_) must be idempotent
  const uint8_t countAfterG = gwRegistry.getActiveCount();
  gwTelegram.clearLastSent();
  gwTelegram.handleCallback(chatId, "REG:CONFIRM:102233440010");
  gwTelegram.handleCallback(chatId, "REG:APP:102233440010");
  gwTelegram.handleCommand(chatId, "/approve_102233440010");
  gwTelegram.handleCallback(chatId, "REG:WIZ:102233440010");
  CHECK(gwRegistry.getActiveCount() == countAfterG &&
            !gwTelegram.getActiveWizard().active &&
            strstr(gwTelegram.getLastSentMessageText(), "APPROVAL ALREADY DISPATCHED") != nullptr,
        "R4.6k Repeated approval/wizard clicks remain idempotent without duplicates");

  // Unconfirmed PENDING_ACK pole must NOT trigger false OFFLINE alerts in GwHeartbeatMonitor
  gwTelegram.resetNotificationQueue();
  while (gwHeartbeat.hasPendingAlert()) {
    gwHeartbeat.clearPendingAlert();
  }
  uint32_t hbCheckStart = gwEp + 300;
  for (uint8_t idx = 0; idx < gwRegistry.getActiveCount(); idx++) {
    const RegisteredPole *ap = gwRegistry.getPoleByIndex(idx);
    if (ap && ap->status == POLE_STATUS_ACTIVE && ap->poleId != poleG->poleId) {
      gwHeartbeat.onHeartbeatReceived(ap->poleId, hbCheckStart);
    }
  }
  gwHeartbeat.checkHealth(hbCheckStart);
  uint32_t offBeforeG = gwHeartbeat.getAlertsQueuedCount();
  gwHeartbeat.checkHealth(hbCheckStart + 180);
  bool falseOfflineForG = false;
  for (uint8_t qi = 0; qi < gwHeartbeat.getAlertQueueCount(); qi++) {
    GwAlertEvent aev;
    if (gwHeartbeat.peekAlertAt(qi, aev) && aev.poleId == poleG->poleId &&
        aev.newState == POLE_STATE_OFFLINE) {
      falseOfflineForG = true;
    }
  }
  // Keep active peers alive after check so queued alerts do not clutter later Telegram steps
  for (uint8_t idx = 0; idx < gwRegistry.getActiveCount(); idx++) {
    const RegisteredPole *ap = gwRegistry.getPoleByIndex(idx);
    if (ap && ap->status == POLE_STATUS_ACTIVE && ap->poleId != poleG->poleId) {
      gwHeartbeat.onHeartbeatReceived(ap->poleId, hbCheckStart + 180);
    }
  }
  while (gwHeartbeat.hasPendingAlert()) {
    gwHeartbeat.clearPendingAlert();
  }
  CHECK(!falseOfflineForG,
        "R4.6l Unconfirmed POLE_STATUS_PENDING_ACK never emits false OFFLINE alert");

  // Retry exhaustion triggers honest Handshake Timeout Telegram alert with Retry button
  for (int r = 0; r < 6; r++) {
    g_simulatedMillis += GW_REG_RESP_RETRY_INTERVAL_MS + 50;
    gwMesh.serviceRegistrationRetries();
  }
  CHECK(poleG->regDeliveryState == 4 && gwRegistry.hasHandshakeTimeoutAlert(),
        "R4.6m Retry exhaustion flags honest Handshake Timeout alert");
  gwTelegram.clearLastSent();
  g_simulatedMillis += 7000;
  gwTelegram.service();
  CHECK(strstr(gwTelegram.getLastSentMessageText(), "UNCONFIRMED (TIMEOUT)") != nullptr &&
            strstr(gwTelegram.getLastSentKeyboardJson(), "REG:RETRY:102233440010") != nullptr &&
            poleG->regDeliveryState == 5,
        "R4.6n Timeout alert dispatched with Re-send Approval button");

  // Re-send Approval resets retries cleanly and builds valid authenticated PKT_REGISTER_RESPONSE
  gwTelegram.handleCallback(chatId, "REG:RETRY:102233440010");
  CHECK(poleG->regResponseAttempts == 1 && poleG->regDeliveryState == 1,
        "R4.6o REG:RETRY resets delivery attempts and dispatches fresh approval");

  // Simulate Field Pole accepting approval, then REBOOTING BEFORE handshake heartbeat completes!
  PktRegisterResponsePayload appG;
  memset(&appG, 0, sizeof(appG));
  memcpy(appG.macAddress, macG, 6);
  appG.status = REG_RESP_APPROVED;
  appG.assignedPoleId = poleG->poleId;
  appG.assignedParent = poleA->poleId;
  appG.heartbeatIntervalSec = 30;
  appG.networkKeyEpoch = cmdSecurity.getActiveKeyEpoch();
  appG.sessionToken = sessG;
  appG.nonce = nonceG2;
  cmdSecurity.computeRegisterResponseAuth(appG, appG.authTag);
  CHECK(poleRegClient.handleRegisterResponse(appG) &&
            poleRegClient.getState() == REG_CLIENT_WAITING_FOR_HANDSHAKE &&
            poleStorage.getNetworkRank() == 2,
        "R4.6p Field Pole accepts approval and persists non-default networkRank=2");

  // Simulated Field Pole reboot while WAITING_FOR_HANDSHAKE (verifies rank/parent preservation!)
  poleStorage.begin();
  poleRegClient.begin();
  poleRegClient.setMacAddress(macG);
  poleMesh.begin();
  CHECK(poleRegClient.getState() == REG_CLIENT_WAITING_FOR_HANDSHAKE &&
            poleMesh.getMyNodeId() == poleG->poleId &&
            poleMesh.getPrimaryParent() == poleA->poleId &&
            poleMesh.getMyRank() == 2 &&
            poleMesh.isGatewayReachable(),
        "R4.6q Field Pole reboot in WAITING_FOR_HANDSHAKE preserves parent, rank & gateway reachability");

  // Simulated Gateway reboot before confirmation preserves PENDING_ACK pole
  const uint16_t poleGId = poleG->poleId;
  gwRegistry.begin();
  poleG = gwRegistry.findPoleByMac(macG);
  CHECK(poleG != nullptr && poleG->poleId == poleGId &&
            poleG->status == POLE_STATUS_PENDING_ACK &&
            poleG->primaryParent == poleA->poleId,
        "R4.6r Gateway reboot preserves PENDING_ACK pole, parent & assigned ID");

  // Authenticated first heartbeat over LoRa -> Gateway commits ACTIVE -> HB_ACK_OK -> Pole REGISTERED -> Telegram Confirmed
  PktHeartbeatPingPayload hbG;
  memset(&hbG, 0, sizeof(hbG));
  hbG.poleId = poleGId;
  hbG.primaryParent = poleA->poleId;
  hbG.rank = poleMesh.getMyRank();
  hbG.healthState = NODE_HEALTH_OK;
  hbG.uptimeSec = 12;
  memcpy(hbG.macAddress, macG, 6);
  hbG.sessionToken = sessG;
  hbG.seqNonce = 1;
  cmdSecurity.computeHeartbeatAuth(hbG, hbG.authTag);
  MeshWireFrame hbFrameG = makeFrame(PKT_HEARTBEAT_PING, poleGId, MSCB_GATEWAY_NODE_ID,
                                     MSCB_GATEWAY_NODE_ID, poleA->poleId, &hbG, sizeof(hbG), 1);
  CHECK(gwMesh.processIncomingWireFrame(hbFrameG, -67, 8) &&
            poleG->status == POLE_STATUS_ACTIVE &&
            poleG->regDeliveryState == 3,
        "R4.6s Authenticated first heartbeat commits Pole G as POLE_STATUS_ACTIVE");

  // Gateway reboot AFTER confirmation keeps Pole G ACTIVE persistently
  gwRegistry.begin();
  RegisteredPole *poleGPostReboot = gwRegistry.findPoleByMac(macG);
  CHECK(poleGPostReboot != nullptr &&
            poleGPostReboot->status == POLE_STATUS_ACTIVE &&
            strcmp(poleGPostReboot->displayName, "Junction Pole G") == 0,
        "R4.6t Gateway reboot preserves confirmed ACTIVE Pole G persistently");

  // Field Pole receives HB_ACK_OK -> enters permanent REG_CLIENT_REGISTERED
  PktHeartbeatAckPayload hbAckG;
  memset(&hbAckG, 0, sizeof(hbAckG));
  hbAckG.poleId = poleGId;
  hbAckG.ackStatus = HB_ACK_OK;
  poleHeartbeat.handleHeartbeatAck(hbAckG);
  CHECK(poleRegClient.getState() == REG_CLIENT_REGISTERED &&
            poleStorage.isRegistered(),
        "R4.6u Field Pole transitions to persistent REG_CLIENT_REGISTERED on HB_ACK_OK");

  // Final confirmation Telegram notification emitted ONCE
  gwTelegram.clearLastSent();
  g_simulatedMillis += 7000;
  gwTelegram.service();
  CHECK(strstr(gwTelegram.getLastSentMessageText(), "POLE REGISTRATION CONFIRMED ACTIVE") != nullptr,
        "R4.6v Telegram emits final CONFIRMED ACTIVE notice ONLY after handshake commit");

  gwTelegram.clearLastSent();
  g_simulatedMillis += 7000;
  gwTelegram.service();
  CHECK(strstr(gwTelegram.getLastSentMessageText(), "POLE REGISTRATION CONFIRMED ACTIVE") == nullptr &&
            !gwRegistry.hasHandshakeConfirmAlert(),
        "R4.6w Confirmed notification does not repeat on subsequent ticks");

  // Post-confirmation callback click refuses duplicate action cleanly
  gwTelegram.handleCallback(chatId, "REG:CONFIRM:102233440010");
  CHECK(gwRegistry.getActiveCount() == countAfterG &&
            strstr(gwTelegram.getLastSentMessageText(), "POLE ALREADY REGISTERED & ACTIVE") != nullptr,
        "R4.6x Late callback after activation returns ALREADY REGISTERED & ACTIVE without duplicating");

  // Telegram update_id offset persists across Gateway reboot and rejects stale updates
  gwTelegram.recordUpdateProcessed(987654LL);
  CHECK(!gwTelegram.recordUpdateProcessed(987654LL) &&
            !gwTelegram.recordUpdateProcessed(987600LL),
        "R4.6y Duplicate or older Telegram update_id rejected idempotently");
  gwTelegram.loadNotificationOutbox();
  CHECK(gwTelegram.getLastUpdateId() == 987654LL,
        "R4.6z Persisted Telegram lastUpdateId survives Gateway reboot");

  // ------------------------------------------------------------------
  // 7. P1 — Node Identity, Duplicate Protection & Parent Authorization
  // ------------------------------------------------------------------
  std::cout << "\n[7. P1 NODE IDENTITY, DUPLICATE PROTECTION & PARENT REASSIGNMENT]\n";

  // R4.7a: Unconfirmed POLE_STATUS_PENDING_ACK node cannot relay child JOINs
  const uint8_t macPendPar[6] = {0x10, 0x22, 0x33, 0x44, 0x00, 0x20};
  const uint8_t macChildTry[6] = {0x10, 0x22, 0x33, 0x44, 0x00, 0x21};
  PktRegisterRequestPayload rqPP =
      makeJoinPayload(macPendPar, MSCB_GATEWAY_NODE_ID, 0x7101, 1);
  MeshWireFrame jfPP = makeFrame(PKT_REGISTER_REQUEST,
                                 mscbMakeEphemeralJoinAddr(macPendPar),
                                 MSCB_GATEWAY_NODE_ID, MSCB_GATEWAY_NODE_ID,
                                 MSCB_EPHEMERAL_JOIN_MIN + 20, &rqPP, sizeof(rqPP), 0);
  gwMesh.processIncomingWireFrame(jfPP, -65, 8);
  uint16_t pendParId = 0;
  CHECK(gwRegistry.approvePending(macPendPar, pendParId, "Unconf Parent", "Bay P", "ADMIN_1"),
        "R4.7a-pre Unconfirmed parent placed into POLE_STATUS_PENDING_ACK");
  uint8_t pendBeforeChildTry = gwRegistry.getPendingCount();
  PktRegisterRequestPayload rqChildViaUnconf =
      makeJoinPayload(macChildTry, pendParId, 0x7102, 1);
  MeshWireFrame jfChildViaUnconf =
      makeFrame(PKT_REGISTER_REQUEST, mscbMakeEphemeralJoinAddr(macChildTry),
                MSCB_GATEWAY_NODE_ID, MSCB_GATEWAY_NODE_ID, pendParId,
                &rqChildViaUnconf, sizeof(rqChildViaUnconf), 1);
  CHECK(!gwMesh.processIncomingWireFrame(jfChildViaUnconf, -70, 7) &&
            gwRegistry.getPendingCount() == pendBeforeChildTry &&
            gwRegistry.getPendingByMac(macChildTry) == nullptr,
        "R4.7a Gateway rejects child JOIN relayed by unconfirmed PENDING_ACK hop");

  // Confirm Unconf Parent -> becomes ACTIVE and can relay child JOIN once
  gwRegistry.confirmPoleHandshake(pendParId);
  PktRegisterRequestPayload rqChildViaActive =
      makeJoinPayload(macChildTry, pendParId, 0x7102, 2);
  MeshWireFrame jfChildViaActive =
      makeFrame(PKT_REGISTER_REQUEST, mscbMakeEphemeralJoinAddr(macChildTry),
                MSCB_GATEWAY_NODE_ID, MSCB_GATEWAY_NODE_ID, pendParId,
                &rqChildViaActive, sizeof(rqChildViaActive), 1);
  CHECK(gwMesh.processIncomingWireFrame(jfChildViaActive, -69, 8) &&
            gwRegistry.getPendingByMac(macChildTry) != nullptr &&
            gwRegistry.getPendingCount() == pendBeforeChildTry + 1,
        "R4.7b Confirmed ACTIVE Sub-Gateway relays child JOIN into pending queue without local ID");

  // R4.7c: Repeated discovery / concurrent multi-hop JOIN never duplicates pending record
  PktRegisterRequestPayload rqChildDup1 =
      makeJoinPayload(macChildTry, poleB->poleId, 0x7102, 3);
  MeshWireFrame jfChildDup1 =
      makeFrame(PKT_REGISTER_REQUEST, mscbMakeEphemeralJoinAddr(macChildTry),
                MSCB_GATEWAY_NODE_ID, MSCB_GATEWAY_NODE_ID, poleB->poleId,
                &rqChildDup1, sizeof(rqChildDup1), 1);
  PktRegisterRequestPayload rqChildDup2 =
      makeJoinPayload(macChildTry, MSCB_GATEWAY_NODE_ID, 0x7102, 4);
  MeshWireFrame jfChildDup2 =
      makeFrame(PKT_REGISTER_REQUEST, mscbMakeEphemeralJoinAddr(macChildTry),
                MSCB_GATEWAY_NODE_ID, MSCB_GATEWAY_NODE_ID,
                mscbMakeEphemeralJoinAddr(macChildTry), &rqChildDup2, sizeof(rqChildDup2), 0);
  gwMesh.processIncomingWireFrame(jfChildDup1, -78, 5);
  gwMesh.processIncomingWireFrame(jfChildDup2, -74, 6);
  CHECK(gwRegistry.getPendingCount() == pendBeforeChildTry + 1 &&
            gwRegistry.getPendingByMac(macChildTry)->requestCount == 3 &&
            gwRegistry.getPendingByMac(macChildTry)->requestedParent == pendParId,
        "R4.7c Repeated multi-hop/direct JOIN does not duplicate pending node or downgrade better parent");

  // R4.7d & R4.7e: Duplicate display name rejected; duplicate approval callback idempotent
  CHECK(gwRegistry.isDisplayNameDuplicate("  pole c ", macChildTry) &&
            !gwRegistry.approvePending(macChildTry, pendParId, "Pole C", "Loc X", "ADMIN_1"),
        "R4.7d Duplicate displayName rejected during pending approval");
  uint16_t childHId = 0;
  CHECK(gwRegistry.approvePending(macChildTry, childHId, "Child H", "South Wing", "ADMIN_1"),
        "R4.7e Unique-named Child H approved once");
  gwRegistry.confirmPoleHandshake(childHId);
  uint8_t activeAfterH = gwRegistry.getActiveCount();
  gwTelegram.clearLastSent();
  gwTelegram.handleCallback(chatId, "REG:CONFIRM:102233440021");
  CHECK(gwRegistry.getActiveCount() == activeAfterH &&
            strstr(gwTelegram.getLastSentMessageText(), "POLE ALREADY REGISTERED & ACTIVE") != nullptr,
        "R4.7e-2 Duplicate Telegram approval callback refused without duplicating node");

  // R4.7f: Active pole receiving repeated JOIN/discovery retains original ID, name, location & parent
  RegisteredPole *childHPtr = gwRegistry.findPoleById(childHId);
  uint16_t origParentH = childHPtr ? childHPtr->primaryParent : 0;
  PktRegisterRequestPayload rqRepeatH =
      makeJoinPayload(macChildTry, poleA->poleId, 0x99990001UL, 5);
  MeshWireFrame jfRepeatH =
      makeFrame(PKT_REGISTER_REQUEST, mscbMakeEphemeralJoinAddr(macChildTry),
                MSCB_GATEWAY_NODE_ID, MSCB_GATEWAY_NODE_ID, poleA->poleId,
                &rqRepeatH, sizeof(rqRepeatH), 1);
  PktRegisterResponsePayload repeatResp;
  uint8_t repSt = gwRegistry.handleJoinRequest(rqRepeatH, -55, 11, repeatResp);
  CHECK(gwMesh.processIncomingWireFrame(jfRepeatH, -55, 11) &&
            repSt == REG_RESP_APPROVED &&
            repeatResp.assignedPoleId == childHId &&
            repeatResp.assignedParent == origParentH &&
            gwRegistry.getActiveCount() == activeAfterH &&
            strcmp(childHPtr->displayName, "Child H") == 0 &&
            strcmp(childHPtr->location, "South Wing") == 0 &&
            childHPtr->primaryParent == origParentH,
        "R4.7f Active node ignores repeat discovery parent/name changes and returns same ID");

  // R4.7g: Global identity & single-active-parent uniqueness invariants
  bool uniqueInvariantsOk = true;
  for (uint8_t i = 0; i < gwRegistry.getActiveCount(); i++) {
    const RegisteredPole *pi = gwRegistry.getPoleByIndex(i);
    if (!pi || !mscbIsValidAssignedPoleId(pi->poleId)) {
      uniqueInvariantsOk = false;
      break;
    }
    if (pi->backupParent == pi->primaryParent || pi->backupParent == pi->poleId) {
      uniqueInvariantsOk = false;
      break;
    }
    for (uint8_t j = i + 1; j < gwRegistry.getActiveCount(); j++) {
      const RegisteredPole *pj = gwRegistry.getPoleByIndex(j);
      if (!pj || pi->poleId == pj->poleId ||
          memcmp(pi->mac, pj->mac, 6) == 0) {
        uniqueInvariantsOk = false;
        break;
      }
    }
    if (!uniqueInvariantsOk) break;
  }
  CHECK(uniqueInvariantsOk,
        "R4.7g Unique MAC, unique poleId, and backupParent != primaryParent/self across all nodes");

  // R4.7h: updateNodeTelemetry rejects self, ephemeral, unregistered, and cyclic parent overwrites
  RegisteredPole *poleCRef = gwRegistry.findPoleById(poleC->poleId);
  RegisteredPole *poleFRef = gwRegistry.findPoleById(poleF->poleId);
  uint16_t savedParC = poleCRef ? poleCRef->primaryParent : 0; // poleB (from R4.5)
  uint8_t savedRankC = poleCRef ? poleCRef->rank : 0;
  uint16_t savedBkpC = poleCRef ? poleCRef->backupParent : 0;
  gwRegistry.updateNodeTelemetry(poleC->poleId, poleC->poleId, poleC->poleId, 1,
                                 0, 0, 0, 230.0f, 1.0f, -60, 9, 0, 0);
  gwRegistry.updateNodeTelemetry(poleC->poleId, MSCB_EPHEMERAL_JOIN_MIN + 5, 0x004F, 1,
                                 0, 0, 0, 230.0f, 1.0f, -60, 9, 0, 0);
  gwRegistry.updateNodeTelemetry(poleC->poleId, poleFRef->poleId, poleC->poleId, 4,
                                 0, 0, 0, 230.0f, 1.0f, -60, 9, 0, 0);
  CHECK(poleCRef->primaryParent == savedParC && poleCRef->rank == savedRankC &&
            poleCRef->backupParent == savedBkpC,
        "R4.7h Telemetry rejects self, ephemeral, unregistered, and cyclic parent updates");

  // R4.7i: Authorized reassignPoleParent blocks cycles, preserves ID/metadata, updates subtree ranks,
  // and ignores stale heartbeat trying to revert old parent until new parent confirmed
  RegisteredPole *poleBRef = gwRegistry.findPoleById(poleB->poleId);
  uint16_t savedParB = poleBRef ? poleBRef->primaryParent : 0;
  CHECK(!gwRegistry.reassignPoleParent(poleB->poleId, poleC->poleId, "ADMIN_1") &&
            !gwRegistry.reassignPoleParent(poleC->poleId, poleFRef->poleId, "ADMIN_1") &&
            poleBRef->primaryParent == savedParB,
        "R4.7i-1 Cycle prevention rejects moving Pole B under C or Pole C under descendant F");
  CHECK(gwRegistry.reassignPoleParent(poleC->poleId, poleA->poleId, "ADMIN_1") &&
            poleCRef->primaryParent == poleA->poleId &&
            poleCRef->rank == 2 &&
            poleFRef->rank == 3,
        "R4.7i-2 Gateway reassignPoleParent authorizes Pole C -> Pole A and updates descendant Pole F rank");
  // Stale telemetry claiming previous parent poleB must not revert Admin's reassignment
  gwRegistry.updateNodeTelemetry(poleC->poleId, savedParC, 0, 2,
                                 0, 0, 0, 230.0f, 1.2f, -65, 8, 0, 0);
  CHECK(poleCRef->primaryParent == poleA->poleId,
        "R4.7i-3 Stale heartbeat claiming old parent cannot override Gateway-authorized parent");
  // Confirm new parent via telemetry -> unlocks future failover cleanly
  gwRegistry.updateNodeTelemetry(poleC->poleId, poleA->poleId, poleB->poleId, 2,
                                 0, 0, 0, 230.0f, 1.2f, -65, 8, 0, 0);
  CHECK(poleCRef->primaryParent == poleA->poleId && poleCRef->backupParent == poleB->poleId,
        "R4.7i-4 Confirmed authorized parent telemetry updates distinct backupParent");

  // R4.7j & R4.7k: Delete Pole UI/callbacks removed + non-destructive Parent Reassign UI works
  uint8_t activeBeforeUi = gwRegistry.getActiveCount();
  uint8_t revBeforeUi = gwRegistry.getRevokedCount();
  gwTelegram.clearLastSent();
  gwTelegram.showMainMenu(chatId);
  CHECK(strstr(gwTelegram.getLastSentMessageText(), "MSCB SMART POLE") != nullptr,
        "R4.7j-pre Main menu renders cleanly");
  gwTelegram.showPoleDetail(chatId, poleC->poleId);
  CHECK(strstr(gwTelegram.getLastSentKeyboardJson(), "DEL_PROMPT:") == nullptr &&
            strstr(gwTelegram.getLastSentKeyboardJson(), "PAR_SEL:") != nullptr,
        "R4.7j-1 Pole Detail hides Delete Pole button and shows Change Parent button");

  const char* unconfirmedConfirmCbs[] = { "REM_CONFIRM:3", "DEL_CONFIRM:3" };
  bool allDeletesGuarded = true;
  for (size_t di = 0; di < sizeof(unconfirmedConfirmCbs) / sizeof(unconfirmedConfirmCbs[0]); di++) {
    gwTelegram.handleCallback(chatId, unconfirmedConfirmCbs[di]);
    if (strstr(gwTelegram.getLastSentMessageText(), "Confirmation") == nullptr ||
        gwRegistry.getActiveCount() != activeBeforeUi ||
        gwRegistry.getRevokedCount() != revBeforeUi) {
      allDeletesGuarded = false;
    }
  }
  const char* nonDestructiveMenus[] = { "MENU:DEL", "MENU:DEL:0", "DEL_PROMPT:3" };
  for (size_t mi = 0; mi < sizeof(nonDestructiveMenus) / sizeof(nonDestructiveMenus[0]); mi++) {
    gwTelegram.handleCallback(chatId, nonDestructiveMenus[mi]);
    if (gwRegistry.getActiveCount() != activeBeforeUi ||
        gwRegistry.getRevokedCount() != revBeforeUi) {
      allDeletesGuarded = false;
    }
  }
  gwTelegram.handleCommand(chatId, "/confirm_delete_3");
  allDeletesGuarded = allDeletesGuarded &&
                      (strstr(gwTelegram.getLastSentMessageText(), "Confirmation") != nullptr);
  gwTelegram.handleCommand(chatId, "/delete_3");
  allDeletesGuarded = allDeletesGuarded &&
                      (strstr(gwTelegram.getLastSentMessageText(), "CONFIRM PERMANENT") != nullptr ||
                       strstr(gwTelegram.getLastSentMessageText(), "REMOVE") != nullptr) &&
                      gwRegistry.getActiveCount() == activeBeforeUi &&
                      gwRegistry.getRevokedCount() == revBeforeUi;
  // Cancel armed /delete_3 confirmation via second unconfirmed or harmless menu
  gwTelegram.showMainMenu(chatId);
  gwTelegram.handleCommand(chatId, "🗑️ Delete Pole");
  allDeletesGuarded = allDeletesGuarded &&
                      (gwRegistry.getActiveCount() == activeBeforeUi &&
                       gwRegistry.getRevokedCount() == revBeforeUi);
  CHECK(allDeletesGuarded &&
            gwRegistry.getActiveCount() == activeBeforeUi &&
            gwRegistry.getRevokedCount() == revBeforeUi,
        "R4.7j-2 Guarded two-step Delete/Detach callbacks & commands never delete unconfirmed");

  gwTelegram.handleCallback(chatId, "MENU:PAR:0");
  std::set<std::string> parPoleCbs;
  int parPoleBtns = countKeyboardButtons(gwTelegram.getLastSentKeyboardJson(), parPoleCbs);
  const char *parPoleKb = gwTelegram.getLastSentKeyboardJson();
  size_t parPoleKbLen = strlen(parPoleKb);
  CHECK(parPoleBtns >= 2 && parPoleBtns <= 6 && parPoleCbs.size() == (size_t)parPoleBtns &&
            parPoleKbLen >= 4 && parPoleKb[0] == '[' &&
            strcmp(parPoleKb + parPoleKbLen - 2, "]]") == 0,
        "R4.7k-1 Telegram MENU:PAR renders valid <=6 button pole selector");

  char parSelCb[32], parSetCb[32];
  snprintf(parSelCb, sizeof(parSelCb), "PAR_SEL:%u:0", (unsigned)childHId);
  gwTelegram.handleCallback(chatId, parSelCb);
  std::set<std::string> parCandCbs;
  int parCandBtns = countKeyboardButtons(gwTelegram.getLastSentKeyboardJson(), parCandCbs);
  const char *parCandKb = gwTelegram.getLastSentKeyboardJson();
  size_t parCandKbLen = strlen(parCandKb);
  CHECK(parCandBtns >= 2 && parCandBtns <= 6 &&
            strstr(parCandKb, "PAR_SET:") != nullptr &&
            parCandKbLen >= 4 && parCandKb[0] == '[' &&
            strcmp(parCandKb + parCandKbLen - 2, "]]") == 0,
        "R4.7k-2 Telegram PAR_SEL renders valid <=6 button parent selector");

  snprintf(parSetCb, sizeof(parSetCb), "PAR_SET:%u:%u", (unsigned)childHId, (unsigned)poleB->poleId);
  gwTelegram.handleCallback(chatId, parSetCb);
  CHECK(childHPtr->primaryParent == poleB->poleId &&
            childHPtr->poleId == childHId &&
            strstr(gwTelegram.getLastSentMessageText(), "UPLINK PARENT REASSIGNED") != nullptr,
        "R4.7k-3 Telegram PAR_SET reassigns parent while preserving Pole ID and identity");

  // Also test /reassign slash command and cycle/self rejection
  char reassignCmd[40];
  snprintf(reassignCmd, sizeof(reassignCmd), "/reassign %u gw", (unsigned)childHId);
  gwTelegram.handleCommand(chatId, reassignCmd);
  bool movedToGw = (childHPtr->primaryParent == MSCB_GATEWAY_NODE_ID);
  snprintf(reassignCmd, sizeof(reassignCmd), "/reassign %u %u", (unsigned)childHId, (unsigned)poleB->poleId);
  gwTelegram.handleCommand(chatId, reassignCmd);
  CHECK(movedToGw && childHPtr->primaryParent == poleB->poleId,
        "R4.7k-4 Telegram /reassign command authorizes non-destructive parent changes");

  // R4.7l & R4.7m: Temporary offline status & Gateway/Pole reboot preserve identity and topology
  gwHeartbeat.checkHealth(gwEp + 5000);
  PoleMeshRouter offlineRouter;
  offlineRouter.begin();
  offlineRouter.setNodeIdentity(childHId, poleB->poleId, 2);
  poleStorage.saveRegistration(childHId, "Child H", poleB->poleId, childHPtr->sessionToken, false, 2);
  offlineRouter.declareOrphan(); // Simulates temporary RF link loss on Field Pole
  gwRegistry.begin();            // Simulates Gateway reboot
  poleStorage.begin();           // Simulates Field Pole NVS reload after temporary offline
  RegisteredPole *childHReboot = gwRegistry.findPoleByMac(macChildTry);
  CHECK(childHReboot != nullptr &&
            childHReboot->poleId == childHId &&
            childHReboot->primaryParent == poleB->poleId &&
            strcmp(childHReboot->displayName, "Child H") == 0 &&
            poleStorage.isRegistered() &&
            poleStorage.getAssignedPoleId() == childHId,
        "R4.7l Temporary offline + Gateway/Pole reboot preserve unique Node ID, metadata & topology");

  // ------------------------------------------------------------------
  // 8. P2 — Multi-Hop Routing, Parent Selection, Failover & Sub-Gateway
  // ------------------------------------------------------------------
  std::cout << "\n[8. P2 ROUTING, FAILOVER & SUB-GATEWAY MULTI-HOP VERIFICATION]\n";

  // R4.8a: Direct child roaming deeper becomes knownDescendant (not stale direct child)
  // and Sub-Gateway reboot preserves descendant forwarding path (GW -> A -> C -> F)
  poleStorage.begin();
  poleStorage.saveRegistration(poleA->poleId, "POLE_A", MSCB_GATEWAY_NODE_ID, 0xA1B2C3D4UL, false, 1);
  poleRegClient.setMacAddress(macA);
  poleRegClient.begin();
  poleMesh.begin();
  poleMesh.setNodeIdentity(poleA->poleId, MSCB_GATEWAY_NODE_ID, 1);
  poleMesh.updateNeighborsFromBeacon(MSCB_GATEWAY_NODE_ID, 0, 0, -55, 10);
  poleMesh.selectBestParents();

  // First F speaks directly to A
  uint8_t dummyPayload[4] = {1, 2, 3, 4};
  MeshWireFrame fDirectToA =
      makeFrame(PKT_TELEMETRY_POLE_SUMMARY, poleF->poleId, MSCB_GATEWAY_NODE_ID,
                poleA->poleId, poleF->poleId, dummyPayload, sizeof(dummyPayload), 0);
  MeshWireFrame outAct;
  bool sendAct = false;
  CHECK(poleMesh.handleReceivedWireFrame(fDirectToA, -70, 8, outAct, sendAct) &&
            sendAct &&
            poleMesh.findTrackedChild(poleF->poleId) != nullptr,
        "R4.8a-1 Direct packet registers Pole F as direct child initially");

  // Now F roams deeper behind C -> sends relayed packet through C -> A
  MeshWireFrame fRelayedViaC =
      makeFrame(PKT_TELEMETRY_POLE_SUMMARY, poleF->poleId, MSCB_GATEWAY_NODE_ID,
                poleA->poleId, poleC->poleId, dummyPayload, sizeof(dummyPayload), 1);
  CHECK(poleMesh.handleReceivedWireFrame(fRelayedViaC, -68, 9, outAct, sendAct) &&
            sendAct &&
            outAct.header.nextHop == MSCB_GATEWAY_NODE_ID &&
            outAct.header.previousHopAddress == poleA->poleId &&
            outAct.header.hopCount == 2 &&
            poleMesh.findTrackedChild(poleF->poleId) == nullptr &&
            poleMesh.isKnownDescendant(poleF->poleId),
        "R4.8a-2 Relayed packet evicts stale direct entry and records descendant F via C");

  // Reboot Sub-Gateway A (reload NVS/storage + reinit router) and verify downlink reaches F via C!
  poleStorage.begin();
  poleMesh.begin();
  uint32_t dlSeq = 0;
  CHECK(gwMesh.sendFeederCommand(poleF->poleId, 1, 0, 0, dlSeq, chatId),
        "R4.8a-3 Gateway sends downlink command targeting 3-hop Pole F");
  AuthenticatedCommandEnvelope dlEnv;
  cmdSecurity.createCommand(MSCB_GATEWAY_NODE_ID, poleF->poleId, 1,
                            PKT_CMD_FEEDER_SWITCH, 0, 0, dlEnv);
  PktFeederCmdPayload dlCmd;
  dlCmd.targetPoleId = poleF->poleId;
  dlCmd.feederId = 1;
  dlCmd.commandAction = 0;
  dlCmd.groupMask = 0;
  dlCmd.sequenceNumber = dlEnv.sequenceNumber;
  dlCmd.expiryEpochSec = 0;
  memcpy(dlCmd.hmacTag, dlEnv.hmacTag, sizeof(dlCmd.hmacTag));
  MeshWireFrame dlToA =
      makeFrame(PKT_CMD_FEEDER_SWITCH, MSCB_GATEWAY_NODE_ID, poleF->poleId,
                poleA->poleId, MSCB_GATEWAY_NODE_ID, &dlCmd, sizeof(dlCmd), 0);
  // Note: makeFrame overwrote seqNumber = g_seq++, which is wire frame seq; payload retains dlCmd
  bool fwdAfterReboot = poleMesh.handleReceivedWireFrame(dlToA, -60, 10, outAct, sendAct);
  CHECK(fwdAfterReboot && sendAct &&
            outAct.header.dstAddress == poleF->poleId &&
            outAct.header.nextHop == poleC->poleId &&
            outAct.header.previousHopAddress == poleA->poleId &&
            outAct.header.hopCount == 1,
        "R4.8a-4 Rebooted Sub-Gateway A forwards downlink for F via persisted child C");

  // R4.8b: Sub-Gateway executes its OWN feeder command while retaining routing & child table
  PktFeederCmdPayload selfCmdPayload;
  AuthenticatedCommandEnvelope selfEnv;
  cmdSecurity.createCommand(MSCB_GATEWAY_NODE_ID, poleA->poleId, 2,
                            PKT_CMD_FEEDER_SWITCH, 0, 0, selfEnv);
  selfCmdPayload.targetPoleId = poleA->poleId;
  selfCmdPayload.feederId = 2;
  selfCmdPayload.commandAction = 0;
  selfCmdPayload.groupMask = 0;
  selfCmdPayload.sequenceNumber = selfEnv.sequenceNumber;
  selfCmdPayload.expiryEpochSec = 0;
  memcpy(selfCmdPayload.hmacTag, selfEnv.hmacTag, sizeof(selfCmdPayload.hmacTag));
  MeshWireFrame cmdToSelfA =
      makeFrame(PKT_CMD_FEEDER_SWITCH, MSCB_GATEWAY_NODE_ID, poleA->poleId,
                poleA->poleId, MSCB_GATEWAY_NODE_ID, &selfCmdPayload, sizeof(selfCmdPayload), 0);
  bool selfForMe = poleMesh.handleReceivedWireFrame(cmdToSelfA, -58, 10, outAct, sendAct);
  bool selfSendAct = sendAct;
  bool localExecOk = poleFeederMgr.processCommandPayload(selfCmdPayload);
  MeshWireFrame fNextViaC =
      makeFrame(PKT_HEARTBEAT_PING, poleF->poleId, MSCB_GATEWAY_NODE_ID,
                poleA->poleId, poleC->poleId, dummyPayload, sizeof(dummyPayload), 1);
  bool childStillFwd = poleMesh.handleReceivedWireFrame(fNextViaC, -69, 8, outAct, sendAct);
  CHECK(selfForMe && !selfSendAct && localExecOk &&
            childStillFwd && sendAct && outAct.header.nextHop == MSCB_GATEWAY_NODE_ID &&
            poleMesh.isKnownDescendant(poleF->poleId),
        "R4.8b Sub-Gateway retains its own feeder relay execution while forwarding child traffic");

  // R4.8c: Parent rank increase (A moving 1 -> 2) adjusts child C rank cleanly without drop
  PoleMeshRouter rChildC;
  rChildC.begin();
  rChildC.setNodeIdentity(poleC->poleId, poleA->poleId, 2);
  rChildC.updateNeighborsFromBeacon(poleA->poleId, 1, MSCB_GATEWAY_NODE_ID, -60, 9);
  rChildC.consumeHeartbeatTrigger();
  rChildC.updateNeighborsFromBeacon(poleA->poleId, 2, poleB->poleId, -62, 8);
  CHECK(rChildC.getState() == ROUTING_CONNECTED &&
            rChildC.getPrimaryParent() == poleA->poleId &&
            rChildC.getMyRank() == 3 &&
            rChildC.consumeHeartbeatTrigger(),
        "R4.8c Parent rank step-down keeps parent link active, updates rank & flags heartbeat");

  // R4.8d & R4.8e: Backup hysteresis + ROUTING_FAILOVER continues Sub-Gateway beacons
  PoleMeshRouter rSubGwBkp;
  rSubGwBkp.begin();
  rSubGwBkp.setNodeIdentity(poleC->poleId, poleA->poleId, 2);
  rSubGwBkp.updateNeighborsFromBeacon(poleA->poleId, 1, MSCB_GATEWAY_NODE_ID, -60, 9);
  // Weak first backup (rank 1 < myRank 2) -> upgraded when much stronger distinct neighbor beacons
  rSubGwBkp.updateNeighborsFromBeacon(poleD->poleId, 0, 0, -90, 2); // rejected (pole rank 0 invalid)
  rSubGwBkp.updateNeighborsFromBeacon(0x0011, 1, MSCB_GATEWAY_NODE_ID, -92, 2);
  uint16_t bkp1 = rSubGwBkp.getBackupParent();
  rSubGwBkp.updateNeighborsFromBeacon(0x0012, 1, MSCB_GATEWAY_NODE_ID, -55, 11);
  bool bkpUpgraded = (bkp1 == 0x0011 && rSubGwBkp.getBackupParent() == 0x0012);
  rSubGwBkp.triggerFailover(); // switches to 0x0012 -> ROUTING_FAILOVER
  delay(2000);
  uint32_t txBeforeFailBcn = poleRadio.getPacketsTx();
  rSubGwBkp.service();
  CHECK(bkpUpgraded && rSubGwBkp.getState() == ROUTING_FAILOVER &&
            rSubGwBkp.getPrimaryParent() == 0x0012 &&
            poleRadio.getPacketsTx() > txBeforeFailBcn,
        "R4.8d Dynamic backup upgrade works and Sub-Gateway emits beacons during ROUTING_FAILOVER");

  // R4.8e: Failover router caches non-cyclic equal-rank alternate & recovers when primary times out
  delay(50000);
  rSubGwBkp.updateNeighborsFromBeacon(0x0013, 2, MSCB_GATEWAY_NODE_ID, -54, 11); // fresh at +50s while 0x0012 still <90s
  delay(45000); // now 0x0012 is >90s (timed out), while 0x0013 is 45s (fresh)
  rSubGwBkp.triggerFailover();
  CHECK(rSubGwBkp.getPrimaryParent() == 0x0013 && rSubGwBkp.getMyRank() == 3 &&
            rSubGwBkp.getState() == ROUTING_FAILOVER,
        "R4.8e Router in ROUTING_FAILOVER fails over cleanly onto cached valid rank-2 alternate");

  // R4.8f: 4-hop forwarding & strict max-hop (=6) enforcement
  MeshWireFrame hop4Frame =
      makeFrame(PKT_TELEMETRY_POLE_SUMMARY, 0x0025, MSCB_GATEWAY_NODE_ID,
                poleA->poleId, poleC->poleId, dummyPayload, sizeof(dummyPayload), 4);
  MeshWireFrame hop6Frame =
      makeFrame(PKT_TELEMETRY_POLE_SUMMARY, 0x0026, MSCB_GATEWAY_NODE_ID,
                poleA->poleId, poleC->poleId, dummyPayload, sizeof(dummyPayload), MESH_MAX_HOPS);
  uint32_t dropBeforeHop6 = poleMesh.getPacketsDroppedHopLimit();
  bool okHop4 = poleMesh.handleReceivedWireFrame(hop4Frame, -72, 7, outAct, sendAct);
  bool sendHop4 = sendAct;
  uint8_t outHopCount = outAct.header.hopCount;
  bool okHop6 = poleMesh.handleReceivedWireFrame(hop6Frame, -72, 7, outAct, sendAct);
  CHECK(okHop4 && sendHop4 && outHopCount == 5 &&
            !okHop6 && !sendAct && poleMesh.getPacketsDroppedHopLimit() == dropBeforeHop6 + 1,
        "R4.8f 4-hop -> 5-hop forwarding succeeds and hopCount == maxHops (6) is strictly dropped");

  // -------------------------------------------------------------------------
  // SECTION 9: P3 END-TO-END FEEDER ACTIONS, PERSISTENT RX REPLAY & QUEUE ACKS
  // -------------------------------------------------------------------------
  std::cout << "\n--- SECTION 9: P3 FEEDER ACTIONS, PERSISTENT REPLAY & QUEUE ACKS ---\n";

  // R4.9a: Persistent RX replay survives Field Pole reboot without NTP clock sync
  const int64_t p3ChatId = 5505296197LL;
  {
    GwTrackedCommand drainCmd;
    while (gwMesh.pollCompletedCommand(drainCmd)) {}
  }
  poleStorage.begin();
  poleStorage.reprovisionRxReplayStorage();
  poleStorage.saveRegistration(poleD->poleId, "Pole D P3", poleC->poleId, 0xD0001234UL, false, 3);
  poleMesh.begin();
  poleMesh.setNodeIdentity(poleD->poleId, poleC->poleId, 3);
  poleActuators.init(true);
  poleActuators.validateStartupState();
  poleActuators.resetEmergencyState();
  poleFeederMgr.begin();

  uint32_t txBeforeDeact = gwRadio.getPacketsTx();
  uint32_t dummyGwSeq = 0;
  CHECK(gwMesh.sendFeederCommand(poleD->poleId, 1, MSCB_FEEDER_ACT_DEACTIVATE, 0, dummyGwSeq, p3ChatId) &&
            gwRadio.getPacketsTx() == txBeforeDeact + 1,
        "R4.9a Gateway transmits multi-hop DEACTIVATE command via first-hop Sub-Gateway");

  AuthenticatedCommandEnvelope deactEnvD;
  cmdSecurity.createCommand(MSCB_GATEWAY_NODE_ID, poleD->poleId, 1,
                            PKT_CMD_FEEDER_SWITCH, MSCB_FEEDER_ACT_DEACTIVATE, 0, deactEnvD);
  PktFeederCmdPayload cmdPayloadD;
  memset(&cmdPayloadD, 0, sizeof(cmdPayloadD));
  cmdPayloadD.targetPoleId = poleD->poleId;
  cmdPayloadD.feederId = 1;
  cmdPayloadD.commandAction = MSCB_FEEDER_ACT_DEACTIVATE;
  cmdPayloadD.groupMask = 0;
  cmdPayloadD.sequenceNumber = deactEnvD.sequenceNumber;
  cmdPayloadD.expiryEpochSec = 0;
  memcpy(cmdPayloadD.hmacTag, deactEnvD.hmacTag, sizeof(cmdPayloadD.hmacTag));

  MeshWireFrame cmdFrameToD =
      makeFrame(PKT_CMD_FEEDER_SWITCH, MSCB_GATEWAY_NODE_ID, poleD->poleId,
                poleD->poleId, poleC->poleId, &cmdPayloadD, sizeof(cmdPayloadD), 2);
  bool dForMe = poleMesh.handleReceivedWireFrame(cmdFrameToD, -63, 9, outAct, sendAct);
  bool execDeactD = dForMe && !sendAct && poleFeederMgr.processCommandPayload(cmdPayloadD);
  CHECK(execDeactD && poleStorage.isFeederDeactivated(1) &&
            poleFeederMgr.executeFeederSwitch(1, MSCB_FEEDER_ACT_ON) == FEEDER_ACK_REJECTED_LOCKED,
        "R4.9b Pole D executes multi-hop DEACTIVATE and rejects subsequent ON");

  // Simulate Field Pole D power loss / reboot with unsynced clock: replay of cmdPayloadD must FAIL!
  replayProtector.simulateRxPowerLoss();
  poleStorage.begin();
  CHECK(!poleFeederMgr.processCommandPayload(cmdPayloadD) &&
            poleStorage.isFeederDeactivated(1),
        "R4.9c Rebooted Pole D rejects replayed pre-reboot unsynchronized command and retains feeder lock");

  // Gateway ACTIVATE restores Feeder 1 cleanly in SAFE OFF and multi-hop ACK updates registry & tracker
  uint32_t actSeqD = 0;
  bool sentActD = gwMesh.sendFeederCommand(poleD->poleId, 1, MSCB_FEEDER_ACT_ACTIVATE, 0, actSeqD, p3ChatId);
  FeederCommandAckState actAckState = poleFeederMgr.executeFeederSwitch(1, MSCB_FEEDER_ACT_ACTIVATE);
  PktFeederAckPayload ackUpD;
  memset(&ackUpD, 0, sizeof(ackUpD));
  ackUpD.poleId = poleD->poleId;
  ackUpD.feederId = 1;
  ackUpD.sequenceNumber = actSeqD;
  ackUpD.ackState = actAckState;
  ackUpD.currentRelayMask = poleActuators.getActiveRelayMask();
  ackUpD.currentAuxMask = 0;
  ackUpD.currentMcbMask = 0;
  ackUpD.auxFeedbackValid = 0;
  ackUpD.mcbStatusValid = 0;
  MeshWireFrame ackFrameD =
      makeFrame(PKT_CMD_FEEDER_ACK, poleD->poleId, MSCB_GATEWAY_NODE_ID,
                MSCB_GATEWAY_NODE_ID, poleA->poleId, &ackUpD, sizeof(ackUpD), 2);
  bool gwGotAck = gwMesh.processIncomingWireFrame(ackFrameD, -64, 9);
  GwTrackedCommand actStatusD;
  bool polledActD = false;
  while (gwMesh.pollCompletedCommand(actStatusD)) {
    if (actStatusD.seqNumber == actSeqD) {
      polledActD = true;
      break;
    }
  }
  CHECK(sentActD && actAckState == FEEDER_ACK_FEEDBACK_NOT_CONNECTED &&
            !poleStorage.isFeederDeactivated(1) && !poleActuators.isRelayCommandedOn(0) &&
            gwGotAck && polledActD && actStatusD.completed && !actStatusD.partialFailure,
        "R4.9d Multi-hop ACTIVATE clears lock, stays safely OFF, and Gateway confirms terminal ACK");

  // R4.9e: GwNetworkQueue properly treats FEEDER_ACK_CONTACTOR_CLOSED & RELAY_OUTPUT_ENERGIZED as non-rejected
  gwNetworkQueue.begin();
  bool batchStarted = gwNetworkQueue.startNetworkBatch(MSCB_FEEDER_ACT_ON, p3ChatId);
  const NetworkPoleTask *task0 = gwNetworkQueue.getTask(0);
  bool batchOk = false;
  if (batchStarted && task0 != nullptr) {
    for (uint8_t f = 1; f <= 6; f++) {
      PktFeederAckPayload ack;
      memset(&ack, 0, sizeof(ack));
      ack.poleId = task0->poleId;
      ack.feederId = f;
      ack.sequenceNumber = task0->seqNumber;
      ack.ackState = (f % 2 == 0) ? FEEDER_ACK_RELAY_OUTPUT_ENERGIZED : FEEDER_ACK_CONTACTOR_CLOSED;
      ack.currentRelayMask = 0x3F;
      ack.currentAuxMask = 0x3F;
      gwNetworkQueue.onFeederAck(ack);
    }
    batchOk = (task0->state == NET_TASK_CONFIRMED && task0->rejectedMask == 0 &&
               task0->outputConfirmedMask == 0x3F && task0->terminalAckMask == 0x3F);
  }
  gwNetworkQueue.cancelBatch();
  CHECK(batchOk, "R4.9e GwNetworkQueue batch ON marks CONTACTOR_CLOSED & RELAY_OUTPUT_ENERGIZED as NET_TASK_CONFIRMED");

  // -------------------------------------------------------------------------
  // SECTION 10: P4 HEARTBEAT, HEALTH STATE MACHINE & REBOOT STABILITY REPAIR
  // -------------------------------------------------------------------------
  std::cout << "\n--- SECTION 10: P4 HEARTBEAT & ONLINE/OFFLINE STABILITY ---\n";

  // Normalize test registry & fresh heartbeat monitor baseline for deterministic P4 state checks
  gwHeartbeat.resetForTest();
  gwHeartbeat.begin();
  while (gwHeartbeat.popNextAlert(dummyEv)) {}
  gwHeartbeat.setAlertCooldownSec(60);

  uint32_t p4BaseEp = 1720000000UL;
  // Seed initial ONLINE baseline for existing active poles in registry
  for (uint8_t idx = 0; idx < gwRegistry.getActiveCount(); idx++) {
    RegisteredPole *ap = const_cast<RegisteredPole*>(gwRegistry.getPoleByIndex(idx));
    if (ap && ap->status == POLE_STATUS_ACTIVE) {
      ap->lastSeenTimestamp = (uint32_t)(millis() / 1000UL);
      gwHeartbeat.onHeartbeatReceived(ap->poleId, p4BaseEp);
    }
  }
  // Ensure clean topology relationships: A (parent=GW), B (parent=GW, ONLINE backup), C (parent=A, bkp=0), D (parent=C->make B backup!), E (parent=A, bkp=0)
  poleA->primaryParent = MSCB_GATEWAY_NODE_ID;
  poleB->primaryParent = MSCB_GATEWAY_NODE_ID;
  poleC->primaryParent = poleA->poleId;
  poleC->backupParent = 0;
  poleD->primaryParent = poleA->poleId;
  poleD->backupParent = poleB->poleId;
  poleD->firstHopAddress = poleB->poleId;

  while (gwHeartbeat.popNextAlert(dummyEv)) {}

  // R4.10a (Issue A): Parent reporting child offline enters SUSPECTED + reassessment, NEVER immediate OFFLINE
  uint32_t alertsBeforeChildReport = gwHeartbeat.getAlertsQueuedCount();
  gwHeartbeat.recordChildOfflineFromParent(poleC->poleId, poleA->poleId, p4BaseEp + 10, "PARENT_MISS");
  CHECK(gwHeartbeat.getPoleState(poleC->poleId) == POLE_STATE_SUSPECTED &&
            !gwHeartbeat.isPoleConfirmedOffline(poleC->poleId) &&
            gwHeartbeat.isReassessmentNeeded(poleC->poleId) &&
            gwHeartbeat.getAlertsQueuedCount() == alertsBeforeChildReport,
        "R4.10a Parent CHILD_OFFLINE transitions child to SUSPECTED + reassessment without false OFFLINE alert");

  // Direct heartbeat from child clears SUSPECTED back to ONLINE
  gwHeartbeat.onHeartbeatReceived(poleC->poleId, p4BaseEp + 15);
  CHECK(gwHeartbeat.isPoleOnline(poleC->poleId) &&
            !gwHeartbeat.isReassessmentNeeded(poleC->poleId),
        "R4.10a-2 Fresh child heartbeat clears SUSPECTED back to ONLINE");

  // R4.10b (Issue B): Parent A failure while child C has recent heartbeat & child D has ONLINE backup B
  // Keep B and other non-A/C/D poles alive at p4BaseEp + 130; A goes silent for 130s; C & D last heard at +90s (elapsed=40s < 120s)
  for (uint8_t idx = 0; idx < gwRegistry.getActiveCount(); idx++) {
    const RegisteredPole *ap = gwRegistry.getPoleByIndex(idx);
    if (!ap || ap->status != POLE_STATUS_ACTIVE) continue;
    if (ap->poleId != poleA->poleId && ap->poleId != poleC->poleId && ap->poleId != poleD->poleId) {
      gwHeartbeat.onHeartbeatReceived(ap->poleId, p4BaseEp + 130);
    }
  }
  gwHeartbeat.onHeartbeatReceived(poleC->poleId, p4BaseEp + 90);
  gwHeartbeat.onHeartbeatReceived(poleD->poleId, p4BaseEp + 90);
  while (gwHeartbeat.popNextAlert(dummyEv)) {}

  gwHeartbeat.checkHealth(p4BaseEp + 130); // Pole A crosses 130s (>=120s) -> OFFLINE; C/D are only 40s silent
  CHECK(gwHeartbeat.isPoleConfirmedOffline(poleA->poleId) &&
            gwHeartbeat.getPoleState(poleC->poleId) == POLE_STATE_SUSPECTED &&
            gwHeartbeat.isReassessmentNeeded(poleC->poleId) &&
            !gwHeartbeat.isPoleUnreachableViaParent(poleC->poleId) &&
            gwHeartbeat.hasAlternateRouteAvailable(poleD->poleId) &&
            !gwHeartbeat.isPoleConfirmedOffline(poleD->poleId) &&
            !gwHeartbeat.isPoleUnreachableViaParent(poleD->poleId),
        "R4.10b Parent failure triggers child reassessment/SUSPECTED & backup-route check without premature offline");

  // Auto-ping reassessment runs on suspected/reassessment child without blocking
  g_simulatedMillis += 6000;
  uint32_t txBeforeAutoReassess = gwRadio.getPacketsTx();
  gwMesh.serviceDownPoleAutoPing();
  CHECK(gwRadio.getPacketsTx() > txBeforeAutoReassess,
        "R4.10b-2 Gateway auto-ping probes child flagged for communication reassessment");

  // Keep active peers alive; now let C (backup=0, no alt route) cross its own 120s timeout while A is offline -> UNREACHABLE_VIA_PARENT (separate from physical OFFLINE!)
  for (uint8_t idx = 0; idx < gwRegistry.getActiveCount(); idx++) {
    const RegisteredPole *ap = gwRegistry.getPoleByIndex(idx);
    if (ap && ap->status == POLE_STATUS_ACTIVE &&
        ap->poleId != poleA->poleId && ap->poleId != poleC->poleId) {
      gwHeartbeat.onHeartbeatReceived(ap->poleId, p4BaseEp + 225);
    }
  }
  gwHeartbeat.checkHealth(p4BaseEp + 225); // C elapsed = 225-90 = 135 >= 120, parent A down, backup=0
  CHECK(gwHeartbeat.getPoleState(poleC->poleId) == POLE_STATE_UNREACHABLE_VIA_PARENT &&
            gwHeartbeat.isPoleUnreachableViaParent(poleC->poleId) &&
            !gwHeartbeat.isPoleConfirmedOffline(poleC->poleId),
        "R4.10b-3 Child without alternate route enters separate UNREACHABLE_VIA_PARENT only after own timeout");

  // R4.10c (Issue D): PENDING_ACK poles excluded from Online/Offline monitoring & alerts
  uint8_t macPendP4[6] = {0xAA, 0xBB, 0xCC, 0xDD, 0x04, 0x99};
  PktRegisterRequestPayload reqPendP4 = makeJoinPayload(macPendP4, poleB->poleId, 0x99001122UL, 88);
  PktRegisterResponsePayload respPendP4;
  gwRegistry.handleJoinRequest(reqPendP4, -68, 9, respPendP4);
  uint16_t pendP4Id = 0;
  gwRegistry.approvePending(macPendP4, pendP4Id, "Pending P4 Pole", "Gate P4", "ADMIN");
  while (gwHeartbeat.popNextAlert(dummyEv)) {}
  uint32_t queuedBeforePend = gwHeartbeat.getAlertsQueuedCount();
  for (uint8_t idx = 0; idx < gwRegistry.getActiveCount(); idx++) {
    const RegisteredPole *ap = gwRegistry.getPoleByIndex(idx);
    if (ap && ap->status == POLE_STATUS_ACTIVE &&
        ap->poleId != poleA->poleId && ap->poleId != poleC->poleId) {
      gwHeartbeat.onHeartbeatReceived(ap->poleId, p4BaseEp + 420);
    }
  }
  gwHeartbeat.checkHealth(p4BaseEp + 420);
  CHECK(gwHeartbeat.getPoleState(pendP4Id) == POLE_STATE_UNKNOWN &&
            gwHeartbeat.getAlertsQueuedCount() == queuedBeforePend,
        "R4.10c POLE_STATUS_PENDING_ACK excluded from health monitoring and alerts");

  // R4.10d (Issue E & Lifecycle): ONLINE -> SUSPECTED -> OFFLINE -> RECOVERING -> ONLINE
  // Restore A cleanly, check B going through complete lifecycle
  gwHeartbeat.onHeartbeatReceived(poleA->poleId, p4BaseEp + 420);
  gwHeartbeat.onHeartbeatReceived(poleA->poleId, p4BaseEp + 421); // confirm RECOVERING -> ONLINE
  gwHeartbeat.onHeartbeatReceived(poleC->poleId, p4BaseEp + 420);
  gwHeartbeat.onHeartbeatReceived(poleC->poleId, p4BaseEp + 421);
  while (gwHeartbeat.popNextAlert(dummyEv)) {}

  // Step B (direct parent = GW) through ONLINE -> SUSPECTED -> OFFLINE -> RECOVERING -> ONLINE
  gwHeartbeat.onHeartbeatReceived(poleB->poleId, p4BaseEp + 500);
  CHECK(gwHeartbeat.isPoleOnline(poleB->poleId), "R4.10d-1 Pole B starts ONLINE");

  // At +20s (within jitter): STILL ONLINE (no flapping)
  gwHeartbeat.checkHealth(p4BaseEp + 520);
  bool stillOnlineWithinInterval = gwHeartbeat.isPoleOnline(poleB->poleId);
  // At +45s (> 35s threshold, < 120s timeout): SUSPECTED (not OFFLINE)
  gwHeartbeat.checkHealth(p4BaseEp + 545);
  bool enteredSuspected = gwHeartbeat.isPoleSuspected(poleB->poleId) &&
                          !gwHeartbeat.isPoleConfirmedOffline(poleB->poleId);
  // At +130s (>= 120s): OFFLINE
  gwHeartbeat.checkHealth(p4BaseEp + 630);
  bool enteredOffline = gwHeartbeat.isPoleConfirmedOffline(poleB->poleId);
  // First heartbeat -> RECOVERING (must NOT be treated internally as confirmed Offline!)
  gwHeartbeat.onHeartbeatReceived(poleB->poleId, p4BaseEp + 650);
  bool enteredRecovering = gwHeartbeat.isPoleRecovering(poleB->poleId) &&
                           !gwHeartbeat.isPoleConfirmedOffline(poleB->poleId);
  // Second heartbeat -> ONLINE
  gwHeartbeat.onHeartbeatReceived(poleB->poleId, p4BaseEp + 680);
  bool completedOnline = gwHeartbeat.isPoleOnline(poleB->poleId);
  CHECK(stillOnlineWithinInterval && enteredSuspected && enteredOffline &&
            enteredRecovering && completedOnline,
        "R4.10d-2 Complete lifecycle ONLINE -> SUSPECTED -> OFFLINE -> RECOVERING -> ONLINE verified");

  // R4.10e (Issue C): Zero flash writes on routine heartbeats + Gateway reboot preserves health states without alert storm
  // Ensure all 4 tracked poles (A, B, C, D) are stably ONLINE before measuring steady-state flash writes
  for (uint8_t round = 0; round < 3; round++) {
    gwHeartbeat.onHeartbeatReceived(poleA->poleId, p4BaseEp + 700 + round * 30);
    gwHeartbeat.onHeartbeatReceived(poleB->poleId, p4BaseEp + 700 + round * 30);
    gwHeartbeat.onHeartbeatReceived(poleC->poleId, p4BaseEp + 700 + round * 30);
    gwHeartbeat.onHeartbeatReceived(poleD->poleId, p4BaseEp + 700 + round * 30);
  }
  uint32_t flashBeforeSteady = gwHeartbeat.getFlashWriteCount();
  for (uint32_t beat = 1; beat <= 10; beat++) {
    gwHeartbeat.onHeartbeatReceived(poleB->poleId, p4BaseEp + 800 + beat * 30);
    gwHeartbeat.onHeartbeatReceived(poleA->poleId, p4BaseEp + 800 + beat * 30);
    gwHeartbeat.onHeartbeatReceived(poleC->poleId, p4BaseEp + 800 + beat * 30);
    gwHeartbeat.onHeartbeatReceived(poleD->poleId, p4BaseEp + 800 + beat * 30);
  }
  bool zeroRoutineFlashWrites = (gwHeartbeat.getFlashWriteCount() == flashBeforeSteady);

  // Move poleC back to confirmed OFFLINE and poleD to RECOVERING before simulated Gateway reboot
  uint32_t rebootTestEp = p4BaseEp + 1200;
  poleC->primaryParent = MSCB_GATEWAY_NODE_ID; // isolate C directly so C transitions to confirmed OFFLINE
  poleD->primaryParent = MSCB_GATEWAY_NODE_ID; // isolate D directly for deterministic RECOVERING check
  for (uint8_t idx = 0; idx < gwRegistry.getActiveCount(); idx++) {
    const RegisteredPole *ap = gwRegistry.getPoleByIndex(idx);
    if (ap && ap->status == POLE_STATUS_ACTIVE && ap->poleId != poleC->poleId) {
      gwHeartbeat.onHeartbeatReceived(ap->poleId, rebootTestEp);
      gwHeartbeat.onHeartbeatReceived(ap->poleId, rebootTestEp + 1);
    }
  }
  gwHeartbeat.checkHealth(rebootTestEp + 130); // C crosses 120s -> OFFLINE (snapshot saved); other peers keep fresh
  for (uint8_t idx = 0; idx < gwRegistry.getActiveCount(); idx++) {
    const RegisteredPole *ap = gwRegistry.getPoleByIndex(idx);
    if (ap && ap->status == POLE_STATUS_ACTIVE &&
        ap->poleId != poleC->poleId && ap->poleId != poleD->poleId) {
      gwHeartbeat.onHeartbeatReceived(ap->poleId, rebootTestEp + 140);
    }
  }
  // Now let D time out cleanly and take 1 heartbeat into RECOVERING
  for (uint8_t idx = 0; idx < gwRegistry.getActiveCount(); idx++) {
    const RegisteredPole *ap = gwRegistry.getPoleByIndex(idx);
    if (ap && ap->status == POLE_STATUS_ACTIVE &&
        ap->poleId != poleC->poleId && ap->poleId != poleD->poleId) {
      gwHeartbeat.onHeartbeatReceived(ap->poleId, rebootTestEp + 280);
    }
  }
  gwHeartbeat.checkHealth(rebootTestEp + 280); // D crosses 120s -> OFFLINE
  gwHeartbeat.onHeartbeatReceived(poleD->poleId, rebootTestEp + 290); // D enters RECOVERING (and saves snapshot)
  for (uint8_t idx = 0; idx < gwRegistry.getActiveCount(); idx++) {
    const RegisteredPole *ap = gwRegistry.getPoleByIndex(idx);
    if (ap && ap->status == POLE_STATUS_ACTIVE &&
        ap->poleId != poleC->poleId && ap->poleId != poleD->poleId) {
      gwHeartbeat.onHeartbeatReceived(ap->poleId, rebootTestEp + 295);
    }
  }
  while (gwHeartbeat.popNextAlert(dummyEv)) {}

  // Simulate Gateway reboot (wipe RAM, keep persisted NVS snapshot, call begin())
  gwHeartbeat.simulateRebootForTest();
  gwHeartbeat.begin();
  gwHeartbeat.checkHealth(rebootTestEp + 305); // 10s post-reboot check
  CHECK(zeroRoutineFlashWrites &&
            gwHeartbeat.isPoleOnline(poleA->poleId) &&
            gwHeartbeat.isPoleConfirmedOffline(poleC->poleId) &&
            gwHeartbeat.isPoleRecovering(poleD->poleId) &&
            !gwHeartbeat.hasPendingAlert() &&
            gwHeartbeat.getPoleState(pendP4Id) == POLE_STATE_UNKNOWN,
        "R4.10e Gateway reboot restores ONLINE/OFFLINE/RECOVERING cleanly without alert bursts or routine flash wear");

  // ------------------------------------------------------------------
  // 11. P5: Fault Detection, 3-Phase Metrology, Aux Supervision & Telegram
  // ------------------------------------------------------------------
  std::cout << "\n[11. P5 FAULT DETECTION, 3-PHASE METROLOGY & FEEDBACK]\n";
  // Flush any leftover Section 7..10 notifications before isolated P5 verification
  for (int flushPass = 0; flushPass < 8; flushPass++) {
    g_simulatedMillis += 2000UL;
    gwTelegram.service();
  }
  while (gwHeartbeat.popNextAlert(dummyEv)) {}
  {
    GwElectricalFaultAlert dumpEv;
    while (gwMesh.pollElectricalFaultAlert(dumpEv)) {}
  }
  gwTelegram.resetNotificationQueue();
  gwTelegram.clearLastSent();

  // Configure Field Pole runtime identity as Pole B (registered, gateway reachable)
  poleStorage.begin();
  poleStorage.saveRegistration(poleB->poleId, "Pole B P5", MSCB_GATEWAY_NODE_ID,
                               poleB->sessionToken ? poleB->sessionToken : 0xB5001234UL, false, 1);
  poleRadio.setRadioDetected(true);
  poleRadio.clearCapturedTx();
  poleMesh.begin();
  poleMesh.setNodeIdentity(poleB->poleId, MSCB_GATEWAY_NODE_ID, 1);
  poleActuators.init(true);
  poleActuators.validateStartupState();
  poleActuators.resetEmergencyState();
  poleFeederMgr.begin();
  poleMetrology.begin();
  g_simulatedMillis = 200000UL;

  // R4.11a: Missing ADCs + Missing MCP23S17 -> strictly NAN / UNAVAILABLE and zero fake alerts
  poleFeederMgr.service();
  CHECK(std::isnan(poleMetrology.getBusVoltageR()) &&
            std::isnan(poleMetrology.getBusVoltageY()) &&
            std::isnan(poleMetrology.getBusVoltageB()) &&
            std::isnan(poleMetrology.getFeederCurrent(0, 0)) &&
            std::isnan(poleMetrology.getGridFrequency()) &&
            std::isnan(poleMetrology.getFeederPowerFactor(0)) &&
            poleMetrology.getMeasurementValidity(1) == MEAS_SENSOR_UNAVAILABLE &&
            poleFeederMgr.getContactorState(1) == CONTACTOR_UNAVAILABLE &&
            poleFeederMgr.getMcbState(1) == MCB_UNAVAILABLE &&
            poleRadio.getCapturedTxCount() == 0,
        "R4.11a Absent ADC/MCP hardware returns NAN/UNAVAILABLE with zero fake fault TX");

  // Helper lambda to inject balanced/custom 80-sample 50Hz waveforms (4 kSPS)
  auto inject3PhaseWave = [&](float vRrms, float vYrms, float vBrms,
                              float f1PhRrms, float f1LagRad,
                              float f2PhYrms, uint32_t startMs) {
    const double vPerCount = 1.20 / 8388607.0;
    const double vRPk = (vRrms * sqrt(2.0)) / 400.0;
    const double vYPk = (vYrms * sqrt(2.0)) / 400.0;
    const double vBPk = (vBrms * sqrt(2.0)) / 400.0;
    const double i1Pk = (f1PhRrms * sqrt(2.0)) / 83.333;
    const double i2Pk = (f2PhYrms * sqrt(2.0)) / 83.333;
    int32_t samp[METROLOGY_TOTAL_RAW_CH];
    for (int n = 0; n < METROLOGY_WINDOW_SIZE; n++) {
      memset(samp, 0, sizeof(samp));
      double th = 2.0 * M_PI * ((double)n / (double)METROLOGY_WINDOW_SIZE);
      samp[19] = (int32_t)((vRPk * sin(th)) / vPerCount);
      samp[20] = (int32_t)((vYPk * sin(th - 2.0 * M_PI / 3.0)) / vPerCount);
      samp[21] = (int32_t)((vBPk * sin(th + 2.0 * M_PI / 3.0)) / vPerCount);
      samp[0]  = (int32_t)((i1Pk * sin(th - f1LagRad)) / vPerCount);   // F1 Ph R
      samp[4]  = (int32_t)((i2Pk * sin(th - 2.0 * M_PI / 3.0)) / vPerCount); // F2 Ph Y
      samp[23] = 250; // Spare AGND noise prevents all-zero rejection when all mains = 0V
      g_simulatedMillis = startMs + (uint32_t)n;
      poleMetrology.processRawAdcFrame(samp, g_simulatedMillis);
    }
  };

  auto pumpPoleAlertToGateway = [&](uint8_t &outAlertCode, float &outV, float &outI) -> bool {
    MeshWireFrame txF;
    bool handled = false;
    while (poleRadio.popCapturedTx(txF)) {
      if (txF.header.type == PKT_ALERT_VOLTAGE_FAULT ||
          txF.header.type == PKT_ALERT_OVERCURRENT) {
        if (txF.header.payloadLen >= sizeof(PktElectricalAlertPayload)) {
          PktElectricalAlertPayload ap;
          memcpy(&ap, txF.payload, sizeof(ap));
          outAlertCode = ap.alertCode;
          outV = ap.busVoltageV;
          outI = ap.peakCurrentA;
        }
        MeshWireFrame gwIn = txF;
        gwIn.header.nextHop = MSCB_GATEWAY_NODE_ID;
        gwIn.header.previousHopAddress = poleB->poleId;
        gwIn.header.hopAuthToken = cmdSecurity.computeFrameHopAuthToken(gwIn);
        handled = gwMesh.processIncomingWireFrame(gwIn, -62, 10);
      } else if (txF.header.type == PKT_TELEMETRY_POLE_SUMMARY) {
        MeshWireFrame gwIn = txF;
        gwIn.header.nextHop = MSCB_GATEWAY_NODE_ID;
        gwIn.header.previousHopAddress = poleB->poleId;
        gwIn.header.hopAuthToken = cmdSecurity.computeFrameHopAuthToken(gwIn);
        handled = gwMesh.processIncomingWireFrame(gwIn, -62, 10);
      }
    }
    return handled;
  };

  // Enable ADCs and calibrate Bus R/Y/B + Feeder 1 (R,Y,B for PF) + Feeder 2 Ph Y
  poleMetrology.setAdcChipDetected(0, true);
  poleMetrology.setAdcChipDetected(1, true);
  poleMetrology.setAdcChipDetected(2, true);
  for (uint8_t c = 1; c <= 3; c++) {
    poleMetrology.setChannelCalibration(c, 0.0f, 1.0f, 400.0f, 0.0f);
  }
  for (uint8_t c = 4; c <= 6; c++) {
    poleMetrology.setChannelCalibration(c, 0.0f, 1.0f, 83.333f, 0.0f);
  }
  poleMetrology.setChannelCalibration(8, 0.0f, 1.0f, 83.333f, 0.0f); // F2 Ph Y (logical ch 8 = 4 + 3*1 + 1)

  // R4.11b: Single zero-crossing sample #1 must NOT produce fake 0.0V RMS or false alert!
  {
    int32_t singleSample[METROLOGY_TOTAL_RAW_CH] = {0};
    singleSample[23] = 250; // non-zero spare; ch19 (sin 0) is 0
    g_simulatedMillis += 10UL;
    poleMetrology.processRawAdcFrame(singleSample, g_simulatedMillis);
    poleFeederMgr.service();
  }
  bool sample1NoFalseZero = std::isnan(poleMetrology.getBusVoltageR()) &&
                            (poleMetrology.getMeasurementValidity(1) != MEAS_VALID) &&
                            (poleRadio.getCapturedTxCount() == 0);
  // Reset window cleanly before full 80-sample waveform
  poleMetrology.begin();
  poleMetrology.setAdcChipDetected(0, true);
  poleMetrology.setAdcChipDetected(1, true);
  poleMetrology.setAdcChipDetected(2, true);
  for (uint8_t c = 1; c <= 3; c++) poleMetrology.setChannelCalibration(c, 0.0f, 1.0f, 400.0f, 0.0f);
  for (uint8_t c = 4; c <= 6; c++) poleMetrology.setChannelCalibration(c, 0.0f, 1.0f, 83.333f, 0.0f);
  poleMetrology.setChannelCalibration(8, 0.0f, 1.0f, 83.333f, 0.0f);

  // Full 80-sample nominal 230V 3-phase, 10A F1 @ 60-deg lag (PF = 0.50), 8A F2
  inject3PhaseWave(230.0f, 230.0f, 230.0f, 10.0f, M_PI / 3.0, 8.0f, g_simulatedMillis + 20UL);
  poleFeederMgr.service();
  bool nominalOk = (fabs(poleMetrology.getBusVoltageR() - 230.0f) < 1.5f) &&
                   (fabs(poleMetrology.getBusVoltageY() - 230.0f) < 1.5f) &&
                   (fabs(poleMetrology.getBusVoltageB() - 230.0f) < 1.5f) &&
                   (fabs(poleMetrology.getFeederCurrent(0, 0) - 10.0f) < 0.25f) &&
                   (fabs(poleMetrology.getFeederPowerFactor(0) - 0.50f) < 0.04f) &&
                   (poleRadio.getCapturedTxCount() == 0);

  // Dead-bus zero-frame and stale watchdog (>1500ms) -> NAN and ZERO false faults
  int32_t deadBus[METROLOGY_TOTAL_RAW_CH] = {0};
  bool deadRej = !poleMetrology.processRawAdcFrame(deadBus, g_simulatedMillis + 5UL);
  poleFeederMgr.service();
  inject3PhaseWave(230.0f, 230.0f, 230.0f, 10.0f, 0.0f, 8.0f, g_simulatedMillis + 20UL);
  g_simulatedMillis += 2000UL; // >1500ms stale timeout
  poleMetrology.service();
  poleFeederMgr.service();
  CHECK(sample1NoFalseZero && nominalOk && deadRej &&
            poleMetrology.getMeasurementValidity(1) == MEAS_STALE &&
            std::isnan(poleMetrology.getBusVoltageR()) &&
            poleRadio.getCapturedTxCount() == 0,
        "R4.11b Sample-1 spike suppressed, 80-sample True-RMS/PF accurate, dead-bus/stale stay NAN with 0 false faults");

  // R4.11c: 3-phase fault detection: Phase Y loss -> Bus Loss -> Overvoltage -> Undervoltage
  poleRadio.clearCapturedTx();
  poleFeederMgr.resetSupervisionState();
  // 1) Phase Y loss (0V) while R=230V, B=230V
  inject3PhaseWave(230.0f, 0.0f, 230.0f, 10.0f, 0.0f, 0.0f, g_simulatedMillis + 20UL);
  poleFeederMgr.service();
  uint8_t c1 = 0; float v1 = NAN, i1 = NAN;
  bool gotPhLoss = pumpPoleAlertToGateway(c1, v1, i1);
  gwTelegram.resetNotificationQueue();
  gwTelegram.clearLastSent();
  gwTelegram.service();
  bool tgPhLoss = (strstr(gwTelegram.getLastSentMessageText(), "PHASE LOSS") != nullptr);

  // 2) Total 3-phase bus voltage loss (0V across R, Y, B) escalates immediately
  inject3PhaseWave(0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, g_simulatedMillis + 20UL);
  poleFeederMgr.service();
  uint8_t c2 = 0; float v2 = NAN, i2 = NAN;
  bool gotBusLoss = pumpPoleAlertToGateway(c2, v2, i2);
  gwTelegram.resetNotificationQueue();
  gwTelegram.clearLastSent();
  gwTelegram.service();
  bool tgBusLoss = (strstr(gwTelegram.getLastSentMessageText(), "BUS VOLTAGE LOSS") != nullptr);
  gwTelegram.clearLastSent();
  gwTelegram.showPoleDetail(chatId, poleB->poleId);
  bool detailShowsZeroLoss = (poleB->voltageValid == MEAS_VALID) &&
                             (strstr(gwTelegram.getLastSentMessageText(), "Bus Voltage: *0.0 VAC*") != nullptr) &&
                             (strstr(gwTelegram.getLastSentMessageText(), "Bus Voltage: *SENSOR UNAVAILABLE*") == nullptr);

  // 3) Phase B Overvoltage (310V > 290V)
  inject3PhaseWave(230.0f, 230.0f, 310.0f, 5.0f, 0.0f, 5.0f, g_simulatedMillis + 20UL);
  poleFeederMgr.service();
  uint8_t c3 = 0; float v3 = NAN, i3 = NAN;
  bool gotOverV = pumpPoleAlertToGateway(c3, v3, i3);
  gwTelegram.resetNotificationQueue();
  gwTelegram.clearLastSent();
  gwTelegram.service();
  bool tgOverV = (strstr(gwTelegram.getLastSentMessageText(), "OVERVOLTAGE") != nullptr);

  // 4) Phase R Undervoltage (62V < 80V)
  inject3PhaseWave(62.0f, 230.0f, 230.0f, 5.0f, 0.0f, 5.0f, g_simulatedMillis + 20UL);
  poleFeederMgr.service();
  uint8_t c4 = 0; float v4 = NAN, i4 = NAN;
  bool gotUnderV = pumpPoleAlertToGateway(c4, v4, i4);
  gwTelegram.resetNotificationQueue();
  gwTelegram.clearLastSent();
  gwTelegram.service();
  bool tgUnderV = (strstr(gwTelegram.getLastSentMessageText(), "UNDERVOLTAGE") != nullptr);

  CHECK(gotPhLoss && c1 == ELEC_ALERT_PHASE_LOSS && v1 < 5.0f && tgPhLoss &&
            gotBusLoss && c2 == ELEC_ALERT_BUS_VOLTAGE_LOSS && v2 < 5.0f && tgBusLoss && detailShowsZeroLoss &&
            gotOverV && c3 == ELEC_ALERT_OVERVOLTAGE && v3 > 290.0f && tgOverV &&
            gotUnderV && c4 == ELEC_ALERT_UNDERVOLTAGE && v4 < 80.0f && v4 >= 20.0f && tgUnderV,
        "R4.11c 3-phase R/Y/B loss, total bus loss (visible 0.0 VAC), overvoltage & undervoltage detected and alerted");

  // R4.11d: Overcurrent (>32A) on F2 Ph Y + Heartbeat valid sum + Extended Telemetry Dashboard + Malformed Alert Guard
  poleRadio.clearCapturedTx();
  inject3PhaseWave(230.0f, 230.0f, 230.0f, 10.0f, 0.0f, 36.5f, g_simulatedMillis + 20UL);
  poleFeederMgr.service();
  uint8_t cOc = 0; float vOc = NAN, iOc = NAN;
  bool gotOc = pumpPoleAlertToGateway(cOc, vOc, iOc);
  gwTelegram.resetNotificationQueue();
  gwTelegram.clearLastSent();
  gwTelegram.service();
  bool tgOc = (strstr(gwTelegram.getLastSentMessageText(), "OVERCURRENT") != nullptr);
  CHECK(gotOc && cOc == ELEC_ALERT_OVERCURRENT && iOc > POLE_OVERCURRENT_TRIP_A && vOc > 220.0f && tgOc,
        "R4.11d Overcurrent (>32A) on multi-phase CT triggers ELEC_ALERT_OVERCURRENT with real V & I");

  // Partial CT sum in Heartbeat + Full 3-phase summary uplink -> Live Dashboard
  poleRadio.clearCapturedTx();
  poleHeartbeat.sendHeartbeat();
  MeshWireFrame hbF;
  float hbBusV = NAN, hbCurrA = NAN;
  while (poleRadio.popCapturedTx(hbF)) {
    if (hbF.header.type == PKT_HEARTBEAT_PING && hbF.header.payloadLen >= sizeof(PktHeartbeatPingPayload)) {
      PktHeartbeatPingPayload hbp;
      memcpy(&hbp, hbF.payload, sizeof(hbp));
      hbBusV = hbp.busVoltageV;
      hbCurrA = hbp.totalCurrentA;
    }
  }
  bool telSent = poleHeartbeat.sendTelemetrySummary();
  uint8_t dummyC = 0; float dummyV = NAN, dummyI = NAN;
  bool telGw = pumpPoleAlertToGateway(dummyC, dummyV, dummyI);
  gwTelegram.clearLastSent();
  gwTelegram.showVoltageDashboard(chatId, poleB->poleId);
  const char *dashTxt = gwTelegram.getLastSentMessageText();
  CHECK(!std::isnan(hbBusV) && fabs(hbBusV - 230.0f) < 2.0f &&
            !std::isnan(hbCurrA) && fabs(hbCurrA - 46.5f) < 1.0f &&
            telSent && telGw &&
            strstr(dashTxt, "Phase R (L1-N):* 230.") != nullptr &&
            strstr(dashTxt, "Phase Y (L2-N):* 230.") != nullptr &&
            strstr(dashTxt, "Phase B (L3-N):* 230.") != nullptr &&
            strstr(dashTxt, "398.") != nullptr &&
            strstr(dashTxt, "36.50 A [LIVE]") != nullptr &&
            strstr(dashTxt, "UNAVAILABLE (No CT Hardware)") != nullptr,
        "R4.11d-2 Heartbeat sums partial valid CTs and Voltage Dashboard displays live R/Y/B & calibrated feeders");

  // Short/malformed PKT_ALERT_VOLTAGE_FAULT with unavailable voltage uses NAN, never 0.0f or fake OVERVOLTAGE
  gwRegistry.updateNodeTelemetry(poleB->poleId, MSCB_GATEWAY_NODE_ID, 0, 1,
                                 0, 0, 0, NAN, NAN, -64, 9, 0, 0);
  uint8_t tinyPay[2] = {0xAA, 0xBB};
  MeshWireFrame badVoltAlert = makeFrame(PKT_ALERT_VOLTAGE_FAULT, poleB->poleId, MSCB_GATEWAY_NODE_ID,
                                         MSCB_GATEWAY_NODE_ID, poleB->poleId, tinyPay, sizeof(tinyPay), 1);
  gwMesh.processIncomingWireFrame(badVoltAlert, -65, 8);
  gwTelegram.resetNotificationQueue();
  gwTelegram.clearLastSent();
  gwTelegram.service();
  CHECK(strstr(gwTelegram.getLastSentMessageText(), "VOLTAGE FAULT") != nullptr &&
            strstr(gwTelegram.getLastSentMessageText(), "OVERVOLTAGE") == nullptr &&
            strstr(gwTelegram.getLastSentMessageText(), "SENSOR UNAVAILABLE") != nullptr,
        "R4.11d-3 Malformed PKT_ALERT_VOLTAGE_FAULT without cached telemetry reports NAN and generic VOLTAGE FAULT");

  // R4.11e: Closed-loop MCP23S17 MCB Trip & Welded Contactor Supervision under Production Lock
  poleMetrology.begin();
  poleRadio.clearCapturedTx();
  poleFeederMgr.resetSupervisionState();
  GwElectricalFaultAlert drainEv;
  while (gwMesh.pollElectricalFaultAlert(drainEv)) {}
  // First simulate healthy MCP23S17 with Feeder 1 commanded OFF & aux OPEN, MCB healthy
  poleFeederMgr.setSimulatedAuxHardware(true, 0x00, 0x00);
  g_simulatedMillis += 200UL;
  poleFeederMgr.service();
  bool cleanAux = (poleRadio.getCapturedTxCount() == 0);

  // Inject MCB Trip on Feeder 1 (mcbMask = 0x01)
  poleFeederMgr.setSimulatedAuxHardware(true, 0x00, 0x01);
  g_simulatedMillis += 50UL;
  poleFeederMgr.service();
  uint8_t cMcb = 0; float vMcb = NAN, iMcb = NAN;
  bool gotMcb = pumpPoleAlertToGateway(cMcb, vMcb, iMcb);
  gwTelegram.resetNotificationQueue();
  gwTelegram.clearLastSent();
  gwTelegram.service();
  bool tgMcb = (strstr(gwTelegram.getLastSentMessageText(), "MCB TRIP / FAULT") != nullptr);

  // Clear MCB, inject Welded Contactor on Feeder 3 (commanded OFF, yet auxMask = 0x04 CLOSED!)
  poleFeederMgr.setSimulatedAuxHardware(true, 0x04, 0x00);
  g_simulatedMillis += 200UL;
  poleFeederMgr.service();
  uint8_t cWeld = 0; float vWeld = NAN, iWeld = NAN;
  bool gotWeld = pumpPoleAlertToGateway(cWeld, vWeld, iWeld);
  gwTelegram.resetNotificationQueue();
  gwTelegram.clearLastSent();
  gwTelegram.service();
  bool tgWeld = (strstr(gwTelegram.getLastSentMessageText(), "WELDED CONTACTOR FAULT") != nullptr);

  CHECK(cleanAux &&
            gotMcb && cMcb == ELEC_ALERT_MCB_TRIP && (poleB->mcbStatusMask & 0x01) != 0 && tgMcb &&
            gotWeld && cWeld == ELEC_ALERT_CONTACTOR_WELDED &&
            poleFeederMgr.getWeldedContactorMask() == 0x04 && tgWeld,
        "R4.11e Closed-loop MCP23S17 MCB trip and Welded Contactor detected, propagated, and alerted via Telegram");

  // Restore clean pole defaults
  poleFeederMgr.setSimulatedAuxHardware(false, 0x00, 0x00);
  poleMetrology.begin();

  // ------------------------------------------------------------------
  // 12. P6: Automatic Parent Selection, Hysteresis & Network Recovery
  // ------------------------------------------------------------------
  std::cout << "\n[12. P6 AUTOMATIC PARENT SELECTION & NETWORK RECOVERY]\n";
  // Ensure Gateway epoch/schedule synced or unsynced test works and A/B/C are cleanly ONLINE
  uint32_t p6BaseSec = (uint32_t)(g_simulatedMillis / 1000UL) + 500UL;
  g_simulatedMillis = p6BaseSec * 1000UL;
  for (int r = 0; r < 2; r++) {
    gwHeartbeat.onHeartbeatReceived(poleA->poleId, p6BaseSec + (uint32_t)r);
    gwHeartbeat.onHeartbeatReceived(poleB->poleId, p6BaseSec + (uint32_t)r);
    gwHeartbeat.onHeartbeatReceived(poleC->poleId, p6BaseSec + (uint32_t)r);
  }

  // R4.12a: Direct GW preference, Sub-GW A/B selection, and child-capacity awareness
  {
    PoleMeshRouter rDirectGw;
    rDirectGw.begin();
    rDirectGw.setNodeIdentity(0x0009, 0, 255);
    rDirectGw.updateNeighborsFromBeacon(MSCB_GATEWAY_NODE_ID, 0, 0, -68, 9, 48);
    rDirectGw.updateNeighborsFromBeacon(poleA->poleId, 1, MSCB_GATEWAY_NODE_ID, -60, 10, 8);
    rDirectGw.updateNeighborsFromBeacon(poleB->poleId, 1, MSCB_GATEWAY_NODE_ID, -72, 7, 8);
    rDirectGw.selectBestParents();
    bool directChosen = (rDirectGw.getPrimaryParent() == MSCB_GATEWAY_NODE_ID &&
                         rDirectGw.getMyRank() == 1 &&
                         rDirectGw.getBackupParent() == poleA->poleId);

    // Weak GW (-108), Full Sub-GW B (cap 0, -55), Healthy Sub-GW A (cap 8, -62) -> chooses Pole A!
    PoleMeshRouter rCapAware;
    rCapAware.begin();
    rCapAware.setNodeIdentity(0x0009, 0, 255);
    rCapAware.updateNeighborsFromBeacon(MSCB_GATEWAY_NODE_ID, 0, 0, -108, -8, 48);
    rCapAware.updateNeighborsFromBeacon(poleB->poleId, 1, MSCB_GATEWAY_NODE_ID, -55, 11, 0);
    rCapAware.updateNeighborsFromBeacon(poleA->poleId, 1, MSCB_GATEWAY_NODE_ID, -62, 10, 8);
    rCapAware.selectBestParents();
    bool capPickedA = (rCapAware.getPrimaryParent() == poleA->poleId && rCapAware.getMyRank() == 2);

    // Healthy Sub-GW B stronger than weak A and weak GW -> chooses Pole B!
    PoleMeshRouter rPickB;
    rPickB.begin();
    rPickB.setNodeIdentity(0x0009, 0, 255);
    rPickB.updateNeighborsFromBeacon(MSCB_GATEWAY_NODE_ID, 0, 0, -108, -8, 48);
    rPickB.updateNeighborsFromBeacon(poleA->poleId, 1, MSCB_GATEWAY_NODE_ID, -88, 1, 8);
    rPickB.updateNeighborsFromBeacon(poleB->poleId, 1, MSCB_GATEWAY_NODE_ID, -56, 11, 8);
    rPickB.selectBestParents();
    bool pickedB = (rPickB.getPrimaryParent() == poleB->poleId && rPickB.getMyRank() == 2);

    CHECK(directChosen && capPickedA && pickedB,
          "R4.12a Parent selection prefers sufficient Direct GW, respects capacity, and selects best Sub-GW A/B");
  }

  // R4.12b: Minor RSSI fluctuations + hold-down guard prevent ping-pong parent churn
  {
    PoleMeshRouter rStable;
    rStable.begin();
    rStable.setNodeIdentity(0x0009, 0, 255);
    rStable.updateNeighborsFromBeacon(poleA->poleId, 1, MSCB_GATEWAY_NODE_ID, -68, 8, 8);
    rStable.updateNeighborsFromBeacon(poleB->poleId, 1, MSCB_GATEWAY_NODE_ID, -72, 7, 8);
    rStable.selectBestParents();
    bool startedOnA = (rStable.getPrimaryParent() == poleA->poleId);

    // Fluctuate B mildly stronger by 4..7 dB (below 15-pt hysteresis margin) both inside & beyond 60s hold-down
    g_simulatedMillis += 20000UL;
    rStable.updateNeighborsFromBeacon(poleB->poleId, 1, MSCB_GATEWAY_NODE_ID, -64, 9, 8);
    bool heldInsideHoldDown = (rStable.getPrimaryParent() == poleA->poleId);

    g_simulatedMillis += 50000UL; // 70s total > 60s hold-down
    rStable.updateNeighborsFromBeacon(poleA->poleId, 1, MSCB_GATEWAY_NODE_ID, -68, 8, 8);
    rStable.updateNeighborsFromBeacon(poleB->poleId, 1, MSCB_GATEWAY_NODE_ID, -62, 8, 8);
    rStable.updateNeighborsFromBeacon(poleB->poleId, 1, MSCB_GATEWAY_NODE_ID, -64, 8, 8);
    CHECK(startedOnA && heldInsideHoldDown &&
              rStable.getPrimaryParent() == poleA->poleId,
          "R4.12b Hold-down timer and 15-pt EWMA hysteresis prevent minor RSSI flapping");
  }

  // R4.12c & R4.12d: Parent failure cooldown, Orphan loss/recovery, and Direct GW proactive recovery
  {
    PoleMeshRouter rRec;
    rRec.begin();
    rRec.setNodeIdentity(0x0009, 0, 255);
    rRec.updateNeighborsFromBeacon(poleA->poleId, 1, MSCB_GATEWAY_NODE_ID, -66, 9, 8);
    rRec.updateNeighborsFromBeacon(poleB->poleId, 1, MSCB_GATEWAY_NODE_ID, -74, 7, 8);
    rRec.selectBestParents();
    // Keep B fresh while A goes silent (> 90s)
    g_simulatedMillis += 50000UL;
    rRec.updateNeighborsFromBeacon(poleB->poleId, 1, MSCB_GATEWAY_NODE_ID, -74, 7, 8);
    g_simulatedMillis += 50000UL; // A now 100s silent > 90s; B is 50s (<90s)
    rRec.service();
    bool failedOverToB = (rRec.getState() == ROUTING_FAILOVER &&
                          rRec.getPrimaryParent() == poleB->poleId);

    // Failed A sputters 2 strong beacons immediately inside its 120s cooldown -> must NOT ping-pong back to A!
    g_simulatedMillis += 5000UL;
    rRec.updateNeighborsFromBeacon(poleA->poleId, 1, MSCB_GATEWAY_NODE_ID, -52, 12, 8);
    rRec.updateNeighborsFromBeacon(poleA->poleId, 1, MSCB_GATEWAY_NODE_ID, -52, 12, 8);
    bool cooldownHeldB = (rRec.getPrimaryParent() == poleB->poleId);

    // Now B also times out -> enters ROUTING_ORPHAN honestly (rank 255, !isGatewayReachable)
    g_simulatedMillis += 95000UL; // 100s total; B > 90s silent
    rRec.service();
    bool enteredOrphan = (rRec.getState() == ROUTING_ORPHAN &&
                          rRec.getMyRank() == 255 &&
                          !rRec.isGatewayReachable());

    // Recovered B beacons weakly (-82, SNR 3, rank 1), then Gateway recovers strongly (-52, SNR 12, rank 0) past hold-down
    g_simulatedMillis += 10000UL;
    rRec.updateNeighborsFromBeacon(poleB->poleId, 1, MSCB_GATEWAY_NODE_ID, -82, 3, 8);
    bool recoveredToB = (rRec.getState() == ROUTING_CONNECTED &&
                         rRec.getPrimaryParent() == poleB->poleId &&
                         rRec.getMyRank() == 2);

    g_simulatedMillis += 65000UL; // past 60s hold-down
    rRec.updateNeighborsFromBeacon(poleB->poleId, 1, MSCB_GATEWAY_NODE_ID, -82, 3, 8); // keep B alive
    rRec.updateNeighborsFromBeacon(MSCB_GATEWAY_NODE_ID, 0, 0, -52, 12, 48);
    bool stillNeeds2ndBeacon = (rRec.getPrimaryParent() == poleB->poleId);
    rRec.updateNeighborsFromBeacon(MSCB_GATEWAY_NODE_ID, 0, 0, -52, 12, 48); // 2nd confirming beacon
    bool upgradedDirectGw = (rRec.getPrimaryParent() == MSCB_GATEWAY_NODE_ID &&
                             rRec.getMyRank() == 1 &&
                             rRec.consumeHeartbeatTrigger());

    CHECK(failedOverToB && cooldownHeldB && enteredOrphan && recoveredToB &&
              stillNeeds2ndBeacon && upgradedDirectGw,
          "R4.12c-d Failover cooldown, Orphan state, Orphan recovery, and 2-beacon Direct GW recovery verified");
  }

  // R4.12e: Proactive 3-failure delivery reliability failover before 90s timeout
  {
    PoleMeshRouter rRel;
    rRel.begin();
    rRel.setNodeIdentity(0x0009, 0, 255);
    rRel.updateNeighborsFromBeacon(poleA->poleId, 1, MSCB_GATEWAY_NODE_ID, -64, 9, 8);
    rRel.updateNeighborsFromBeacon(poleB->poleId, 1, MSCB_GATEWAY_NODE_ID, -70, 8, 8);
    rRel.selectBestParents();
    g_simulatedMillis += 1000UL; // well under 90s timeout!
    rRel.reportParentDeliveryOutcome(poleA->poleId, false);
    rRel.reportParentDeliveryOutcome(poleA->poleId, false);
    bool keptBeforeThreshold = (rRel.getPrimaryParent() == poleA->poleId);
    rRel.reportParentDeliveryOutcome(poleA->poleId, false); // 3rd failure triggers proactive failover
    CHECK(keptBeforeThreshold &&
              rRel.getPrimaryParent() == poleB->poleId &&
              rRel.getState() == ROUTING_FAILOVER,
          "R4.12e Three consecutive parent delivery failures proactively fail over to backup before 90s timeout");
  }

  // R4.12f: Gateway-coordinated PKT_CMD_SET_PARENT -> FieldPole persistence -> signed SET_PARENT_ACK + reboot survival + offline-parent downlink routing
  {
    uint16_t oldParC = poleC->primaryParent;
    uint16_t targetPar = (oldParC == poleA->poleId) ? poleB->poleId : poleA->poleId;
    uint16_t expectedNewRank = 2;

    poleStorage.begin();
    poleStorage.reprovisionRxReplayStorage();
    poleStorage.saveRegistration(poleC->poleId, "Pole C P6", oldParC,
                                 poleC->sessionToken ? poleC->sessionToken : 0xC6001234UL, false, 2);
    poleRadio.setRadioDetected(true);
    poleRadio.clearCapturedTx();
    poleMesh.begin();
    poleMesh.setNodeIdentity(poleC->poleId, oldParC, 2);

    gwRadio.clearCapturedTx();
    char assignCmd[48];
    snprintf(assignCmd, sizeof(assignCmd), "/reassign %u %u", (unsigned)poleC->poleId, (unsigned)targetPar);
    gwTelegram.handleCommand(chatId, assignCmd);

    MeshWireFrame gwOut, capturedSetParentFrame;
    bool capturedSetParent = false;
    PktSetParentCmdPayload capturedCmd;
    memset(&capturedSetParentFrame, 0, sizeof(capturedSetParentFrame));
    while (gwRadio.popCapturedTx(gwOut)) {
      if (gwOut.header.type == PKT_CMD_SET_PARENT &&
          gwOut.header.dstAddress == poleC->poleId &&
          gwOut.header.payloadLen >= sizeof(PktSetParentCmdPayload)) {
        memcpy(&capturedCmd, gwOut.payload, sizeof(capturedCmd));
        capturedSetParentFrame = gwOut;
        capturedSetParent = true;
      }
    }

    // Tampered copy MUST fail auth & preserve old parent
    PktSetParentCmdPayload badCmd = capturedCmd;
    badCmd.newParentId = MSCB_GATEWAY_NODE_ID;
    bool rejectedTamper = !poleMesh.handleSetParentCommand(badCmd);
    bool parentUnchangedOnTamper = (poleMesh.getPrimaryParent() == oldParC);
    poleRadio.clearCapturedTx(); // clear rejected ACK

    // Valid directive routed via old hop updates Pole C, persists to storage, locks against immediate override & emits SET_PARENT_ACK
    MeshWireFrame dlViaOldPar = capturedSetParentFrame;
    dlViaOldPar.header.hopCount = 1;
    dlViaOldPar.header.nextHop = poleC->poleId;
    dlViaOldPar.header.previousHopAddress = oldParC;
    dlViaOldPar.header.hopAuthToken = cmdSecurity.computeFrameHopAuthToken(dlViaOldPar);
    bool acceptedOnPole = poleMesh.handleReceivedWireFrame(dlViaOldPar, -63, 9, outAct, sendAct) &&
                          poleMesh.handleSetParentCommand(capturedCmd);
    // Replay of same SET_PARENT packet MUST be blocked!
    bool rejectedReplay = !poleMesh.handleSetParentCommand(capturedCmd);

    // Pop signed PKT_CMD_SET_PARENT_ACK and deliver to Gateway
    MeshWireFrame poleUp;
    bool capturedAck = false;
    while (poleRadio.popCapturedTx(poleUp)) {
      if (poleUp.header.type == PKT_CMD_SET_PARENT_ACK &&
          poleUp.header.payloadLen >= sizeof(PktSetParentAckPayload)) {
        MeshWireFrame gwInAck = poleUp;
        gwInAck.header.hopCount = 1;
        gwInAck.header.nextHop = MSCB_GATEWAY_NODE_ID;
        gwInAck.header.previousHopAddress = targetPar;
        gwInAck.header.hopAuthToken = cmdSecurity.computeFrameHopAuthToken(gwInAck);
        capturedAck = gwMesh.processIncomingWireFrame(gwInAck, -62, 10);
      }
    }

    // Admin lock protects assigned parent from strong competing beacon during hold-down
    g_simulatedMillis += 2000UL;
    poleMesh.updateNeighborsFromBeacon(MSCB_GATEWAY_NODE_ID, 0, 0, -45, 13, 48);
    poleMesh.updateNeighborsFromBeacon(MSCB_GATEWAY_NODE_ID, 0, 0, -45, 13, 48);
    bool heldDuringAdminLock = (poleMesh.getPrimaryParent() == targetPar);

    // Simulated FieldPole reboot preserves reassigned parent & rank cleanly
    poleMesh.begin();
    bool persistedReboot = (poleMesh.getPrimaryParent() == targetPar &&
                            poleMesh.getMyRank() == expectedNewRank);

    // Offline primary parent failover in Gateway resolveCurrentDownlinkHop:
    // Give Pole C a backup parent (Gateway or Pole A != targetPar), mark targetPar OFFLINE -> resolves via backup!
    uint16_t bkpForC = (targetPar == poleB->poleId) ? poleA->poleId : poleB->poleId;
    poleC->backupParent = bkpForC;
    uint32_t offSec = (uint32_t)(g_simulatedMillis / 1000UL);
    gwHeartbeat.onHeartbeatReceived(targetPar, offSec);
    gwHeartbeat.onHeartbeatReceived(bkpForC, offSec + 125UL);
    gwHeartbeat.onHeartbeatReceived(poleC->poleId, offSec + 125UL);
    gwHeartbeat.checkHealth(offSec + 135UL); // ONLY targetPar crosses >120s -> OFFLINE
    uint16_t resolvedWhenPriDown = gwMesh.resolveCurrentDownlinkHop(poleC->poleId);

    CHECK(capturedSetParent && rejectedTamper && parentUnchangedOnTamper &&
              acceptedOnPole && rejectedReplay && capturedAck &&
              heldDuringAdminLock && persistedReboot &&
              poleC->primaryParent == targetPar &&
              resolvedWhenPriDown == bkpForC,
          "R4.12f Gateway SET_PARENT / SET_PARENT_ACK sync, anti-replay, admin hold, reboot NVS persistence & offline-parent downlink backup verified");

    // Leave heartbeat states clean afterwards
    gwHeartbeat.onHeartbeatReceived(targetPar, offSec + 140UL);
    gwHeartbeat.onHeartbeatReceived(targetPar, offSec + 141UL);
  }

  // ------------------------------------------------------------------
  // 13. P7: Telegram UI, Pole / Feeder / Sub-Gateway Separation & Guards
  // ------------------------------------------------------------------
  std::cout << "\n[13. P7 TELEGRAM UI, ENTITY SEPARATION & CALLBACK GUARDS]\n";

  // Helper: validate strict Telegram inline keyboard JSON syntax (escaped strings, balanced braces/brackets, <=6 btns)
  auto validateInlineKbJson = [](const char *kbJson, int &outBtns, std::set<std::string> &outCbs) -> bool {
    outCbs.clear();
    outBtns = 0;
    if (!kbJson || strlen(kbJson) < 4) return false;
    int braceDepth = 0, bracketDepth = 0;
    bool inStr = false, esc = false;
    for (const char *p = kbJson; *p; p++) {
      unsigned char ch = (unsigned char)(*p);
      if (inStr) {
        if (ch < 0x20) return false; // Raw control chars forbidden inside JSON strings
        if (esc) {
          esc = false;
        } else if (ch == '\\') {
          esc = true;
        } else if (ch == '"') {
          inStr = false;
        }
      } else {
        if (ch == '"') inStr = true;
        else if (ch == '{') braceDepth++;
        else if (ch == '}') { if (--braceDepth < 0) return false; }
        else if (ch == '[') bracketDepth++;
        else if (ch == ']') { if (--bracketDepth < 0) return false; }
      }
    }
    if (inStr || esc || braceDepth != 0 || bracketDepth != 0) return false;
    outBtns = countKeyboardButtons(kbJson, outCbs);
    if (outBtns <= 0 || outBtns > 6 || outCbs.size() != (size_t)outBtns) return false;
    for (const auto &cb : outCbs) {
      if (cb.empty() || cb.size() > 64) return false;
    }
    return true;
  };

  // R4.13a: Dashboard navigation + Network Topology (/topology & MENU:TOPO)
  {
    gwTelegram.clearLastSent();
    gwTelegram.handleCallback(chatId, "MENU:DASH");
    int dashBtns = 0;
    std::set<std::string> dashCbs;
    bool dashValid = validateInlineKbJson(gwTelegram.getLastSentKeyboardJson(), dashBtns, dashCbs);
    bool dashHasEntities = (dashCbs.count("MENU:TOPO:0") > 0 &&
                            dashCbs.count("MENU:SUBGW:0") > 0 &&
                            dashCbs.count("MENU:FDR:0") > 0 &&
                            dashCbs.count("MENU:VOLT:0") > 0);

    gwTelegram.clearLastSent();
    gwTelegram.handleCommand(chatId, "/topology");
    int topoBtns = 0;
    std::set<std::string> topoCbs;
    bool topoValid = validateInlineKbJson(gwTelegram.getLastSentKeyboardJson(), topoBtns, topoCbs);
    const char *topoTxt = gwTelegram.getLastSentMessageText();
    bool topoShowsHierarchy = (strstr(topoTxt, "MAIN GATEWAY") != nullptr &&
                               strstr(topoTxt, "0x0001") != nullptr &&
                               strstr(topoTxt, "Sub-GW") != nullptr &&
                               strstr(topoTxt, "Routing") != nullptr &&
                               topoCbs.count("MENU:SUBGW:0") > 0);
    CHECK(dashValid && dashHasEntities && topoValid && topoShowsHierarchy,
          "R4.13a Dashboard & Topology UI separate Network, Sub-Gateways, Feeders & valid <=6 button JSON");
  }

  // R4.13b: Sub-Gateway directory & independent own-pole relay control (never switches children)
  {
    gwTelegram.clearLastSent();
    gwTelegram.handleCommand(chatId, "/subgateways");
    int sgBtns = 0;
    std::set<std::string> sgCbs;
    bool sgValid = validateInlineKbJson(gwTelegram.getLastSentKeyboardJson(), sgBtns, sgCbs);
    const char *sgTxt = gwTelegram.getLastSentMessageText();
    bool sgListed = (strstr(sgTxt, "SUB-GATEWAYS") != nullptr &&
                     sgCbs.count("SUBGW_SEL:2") > 0);

    gwTelegram.clearLastSent();
    gwTelegram.handleCallback(chatId, "SUBGW_SEL:2");
    int sgDetBtns = 0;
    std::set<std::string> sgDetCbs;
    bool sgDetValid = validateInlineKbJson(gwTelegram.getLastSentKeyboardJson(), sgDetBtns, sgDetCbs);
    const char *sgDetTxt = gwTelegram.getLastSentMessageText();
    bool sgSeparated = (strstr(sgDetTxt, "1. MESH ROUTING ROLE") != nullptr &&
                        strstr(sgDetTxt, "2. LOCAL PHYSICAL RELAYS") != nullptr &&
                        sgDetCbs.count("SUBGW_CONF:2:1") > 0 &&
                        sgDetCbs.count("P_FDRS:2") > 0);

    // Leaf pole refusal on /subgw_on <leafId>
    RegisteredPole *leafNode = poleD ? poleD : poleE;
    uint16_t leafId = leafNode ? leafNode->poleId : 0;
    gwRadio.clearCapturedTx();
    gwTelegram.clearLastSent();
    char leafCmd[32];
    snprintf(leafCmd, sizeof(leafCmd), "/subgw_on %u", (unsigned)leafId);
    gwTelegram.handleCommand(chatId, leafCmd);
    MeshWireFrame unusedTx;
    bool leafRefused = (!gwRadio.popCapturedTx(unusedTx) &&
                        strstr(gwTelegram.getLastSentMessageText(), "Leaf Pole") != nullptr);

    // Sub-GW relay switch executes ONLY against Pole A (0x0002), untouched children
    gwTelegram.handleCallback(chatId, "SUBGW_CONF:2:1");
    gwRadio.clearCapturedTx();
    g_simulatedMillis += 3000UL;
    gwTelegram.handleCallback(chatId, "SUBGW_EXEC:2:1");
    MeshWireFrame txOut;
    bool subGwTargetedOnlySelf = false;
    bool anyChildTargeted = false;
    while (gwRadio.popCapturedTx(txOut)) {
      if (txOut.header.type == PKT_CMD_FEEDER_SWITCH) {
        if (txOut.header.dstAddress == poleA->poleId) subGwTargetedOnlySelf = true;
        else anyChildTargeted = true;
      }
    }
    CHECK(sgValid && sgListed && sgDetValid && sgSeparated && leafRefused &&
              subGwTargetedOnlySelf && !anyChildTargeted,
          "R4.13b Sub-Gateways view, leaf-pole entity guard & independent Sub-GW relay TX verified");
  }

  // R4.13c: Logical Feeder Circuits (F1-F6 Grid) control vs Single-Pole feeder control
  {
    // Flush any timed-out tracked commands from earlier tests so ACK tracker has full capacity
    g_simulatedMillis += 25000UL;
    gwMesh.service();
    gwTelegram.service();

    gwTelegram.clearLastSent();
    gwTelegram.handleCallback(chatId, "MENU:FDR:0");
    int fdrSelBtns = 0;
    std::set<std::string> fdrSelCbs;
    bool fdrSelValid = validateInlineKbJson(gwTelegram.getLastSentKeyboardJson(), fdrSelBtns, fdrSelCbs);
    bool hasFdrGroupsLink = (fdrSelCbs.count("MENU:FGRP:0") > 0);

    gwTelegram.handleCallback(chatId, "MENU:FGRP:0");
    int fgrpBtns = 0;
    std::set<std::string> fgrpCbs;
    bool fgrpValid = validateInlineKbJson(gwTelegram.getLastSentKeyboardJson(), fgrpBtns, fgrpCbs);

    gwTelegram.handleCallback(chatId, "FDR_GRP_VIEW:2");
    gwTelegram.handleCallback(chatId, "FDR_GRP_CONF:2:1");
    gwRadio.clearCapturedTx();
    g_simulatedMillis += 3000UL;
    gwTelegram.handleCallback(chatId, "FDR_GRP_EXEC:2:1");
    uint16_t f2CommandsSent = 0;
    bool wrongFeederSent = false;
    MeshWireFrame txFrame;
    for (int step = 0; step < 25; step++) {
      g_simulatedMillis += 900UL;
      gwMesh.service();
      gwTelegram.service();
      while (gwRadio.popCapturedTx(txFrame)) {
        if (txFrame.header.type == PKT_CMD_FEEDER_SWITCH &&
            txFrame.header.payloadLen >= sizeof(PktFeederCmdPayload)) {
          PktFeederCmdPayload cmd;
          memcpy(&cmd, txFrame.payload, sizeof(cmd));
          if (cmd.feederId == 2 && cmd.groupMask == 0x00) f2CommandsSent++;
          else wrongFeederSent = true;
        }
      }
    }
    // Expire and drain batch tracked slots so R4.13f starts with empty ACK tracker
    g_simulatedMillis += 25000UL;
    gwMesh.service();
    gwTelegram.service();
    uint8_t confirmedActiveF2 = 0;
    for (uint8_t ai = 0; ai < gwRegistry.getActiveCount(); ai++) {
      const RegisteredPole *arp = gwRegistry.getPoleByIndex(ai);
      if (arp && arp->status == POLE_STATUS_ACTIVE &&
          gwRegistry.isFeederControllable(arp->poleId, 2)) {
        confirmedActiveF2++;
      }
    }
    CHECK(fdrSelValid && hasFdrGroupsLink && fgrpValid &&
              confirmedActiveF2 >= 6 &&
              f2CommandsSent == confirmedActiveF2 && !wrongFeederSent,
          "R4.13c Logical Feeder Circuit (F2 grid-wide) targets Channel 2 across all confirmed active poles");
  }

  // R4.13d: Dynamic JSON escaping across all Telegram inline keyboards with quotes/backslashes/newlines
  {
    char origDisp[32], origF1[24];
    strncpy(origDisp, poleA->displayName, sizeof(origDisp) - 1);
    origDisp[sizeof(origDisp) - 1] = '\0';
    strncpy(origF1, gwTelegram.getFeederName(poleA->poleId, 1), sizeof(origF1) - 1);
    origF1[sizeof(origF1) - 1] = '\0';

    snprintf(poleA->displayName, sizeof(poleA->displayName), "North \"G\"\n\\A");
    gwTelegram.setFeederName(poleA->poleId, 1, "Road \"LED\"\t\\1");

    int bCnt = 0;
    std::set<std::string> cbs;
    bool allValid = true;
    gwTelegram.showPolesMenu(chatId, 0);
    allValid = allValid && validateInlineKbJson(gwTelegram.getLastSentKeyboardJson(), bCnt, cbs);
    gwTelegram.showPoleFeederList(chatId, poleA->poleId, 0);
    allValid = allValid && validateInlineKbJson(gwTelegram.getLastSentKeyboardJson(), bCnt, cbs);
    gwTelegram.showFeederPoleSelectMenu(chatId, 0);
    allValid = allValid && validateInlineKbJson(gwTelegram.getLastSentKeyboardJson(), bCnt, cbs);
    gwTelegram.showSubGatewaysMenu(chatId, 0);
    allValid = allValid && validateInlineKbJson(gwTelegram.getLastSentKeyboardJson(), bCnt, cbs);
    gwTelegram.showSchedulePoleSelect(chatId, 0);
    allValid = allValid && validateInlineKbJson(gwTelegram.getLastSentKeyboardJson(), bCnt, cbs);
    gwTelegram.showScheduleFeederSelect(chatId, poleA->poleId, 0);
    allValid = allValid && validateInlineKbJson(gwTelegram.getLastSentKeyboardJson(), bCnt, cbs);

    strncpy(poleA->displayName, origDisp, sizeof(poleA->displayName) - 1);
    poleA->displayName[sizeof(poleA->displayName) - 1] = '\0';
    gwTelegram.setFeederName(poleA->poleId, 1, origF1);

    CHECK(allValid,
          "R4.13d All Telegram inline keyboards escape quotes, backslashes & control chars safely");
  }

  // R4.13e: RECOVERING/UNREACHABLE badges + non-contiguous & wraparound VOLT_PREV / VOLT_NEXT
  {
    uint32_t hSec = (uint32_t)(g_simulatedMillis / 1000UL) + 50UL;
    gwHeartbeat.onHeartbeatReceived(poleB->poleId, hSec);
    gwHeartbeat.onHeartbeatReceived(poleE->poleId, hSec);
    gwHeartbeat.onHeartbeatReceived(poleB->poleId, hSec + 125UL); // Keep parent B online so E fails independently
    gwHeartbeat.checkHealth(hSec + 135UL); // poleE transitions cleanly to OFFLINE
    gwHeartbeat.onHeartbeatReceived(poleE->poleId, hSec + 140UL); // 1st recovery HB -> RECOVERING
    gwTelegram.showPoleDetail(chatId, poleE->poleId);
    bool showsRecoveringDetail = (strstr(gwTelegram.getLastSentMessageText(), "RECOVERING") != nullptr &&
                                  strstr(gwTelegram.getLastSentMessageText(), "OFFLINE") == nullptr);
    // Restore poleE to ONLINE cleanly
    gwHeartbeat.onHeartbeatReceived(poleE->poleId, hSec + 142UL);
    gwHeartbeat.onHeartbeatReceived(poleE->poleId, hSec + 143UL);

    // Non-contiguous wraparound: stepping VOLT_PREV from index 0 wraps to last active pole; VOLT_NEXT wraps back to index 0
    const RegisteredPole *firstP = gwRegistry.getPoleByIndex(0);
    const RegisteredPole *lastP = gwRegistry.getPoleByIndex(gwRegistry.getActiveCount() - 1);
    char voltCbPrev[32], voltCbNext[32], expectedLast[32], expectedFirst[32];
    snprintf(voltCbPrev, sizeof(voltCbPrev), "VOLT_PREV:%u", (unsigned)firstP->poleId);
    snprintf(expectedLast, sizeof(expectedLast), "0x%04X", (unsigned)lastP->poleId);
    gwTelegram.handleCallback(chatId, voltCbPrev);
    bool wrappedBack = (strstr(gwTelegram.getLastSentMessageText(), expectedLast) != nullptr);

    snprintf(voltCbNext, sizeof(voltCbNext), "VOLT_NEXT:%u", (unsigned)lastP->poleId);
    snprintf(expectedFirst, sizeof(expectedFirst), "0x%04X", (unsigned)firstP->poleId);
    gwTelegram.handleCallback(chatId, voltCbNext);
    bool wrappedFwd = (strstr(gwTelegram.getLastSentMessageText(), expectedFirst) != nullptr);

    CHECK(showsRecoveringDetail && wrappedBack && wrappedFwd,
          "R4.13e RECOVERING state badge accurate & VOLT_PREV/VOLT_NEXT wrap via active registry indices");
  }

  // R4.13f: Duplicate double-tap debounce, cancelled confirmation & 120s stale button guards
  {
    // 1. Rapid double-tap within <2000ms blocked
    gwRadio.clearCapturedTx();
    g_simulatedMillis += 5000UL;
    gwTelegram.handleCallback(chatId, "F_OFF:2:1");
    int firstTapTx = 0;
    MeshWireFrame txDup;
    while (gwRadio.popCapturedTx(txDup)) { if (txDup.header.type == PKT_CMD_FEEDER_SWITCH) firstTapTx++; }
    g_simulatedMillis += 300UL;
    gwTelegram.handleCallback(chatId, "F_OFF:2:1");
    bool secondTapBlocked = (!gwRadio.popCapturedTx(txDup) &&
                             strstr(gwTelegram.getLastSentMessageText(), "Duplicate button tap ignored") != nullptr);

    // 2. Cancelled confirmation makes old EXEC button stale
    g_simulatedMillis += 5000UL;
    gwTelegram.handleCallback(chatId, "P_ALL_ON_CONFIRM:2");
    gwTelegram.handleCallback(chatId, "P_SEL:2"); // Cancel back to Pole Detail
    g_simulatedMillis += 5000UL;
    gwTelegram.handleCallback(chatId, "P_ALL_ON:2");
    bool cancelledStaleBlocked = (!gwRadio.popCapturedTx(txDup) &&
                                  strstr(gwTelegram.getLastSentMessageText(), "Stale Confirmation Ignored") != nullptr);

    // 3. Re-pressing already-executed confirm button is blocked as stale
    g_simulatedMillis += 5000UL;
    gwTelegram.handleCallback(chatId, "P_ALL_OFF_CONFIRM:2");
    gwTelegram.handleCallback(chatId, "P_ALL_OFF:2");
    while (gwRadio.popCapturedTx(txDup)) {}
    g_simulatedMillis += 5000UL; // past 2s tap debounce
    gwTelegram.handleCallback(chatId, "P_ALL_OFF:2");
    bool reuseBlocked = (!gwRadio.popCapturedTx(txDup) &&
                         strstr(gwTelegram.getLastSentMessageText(), "Stale Confirmation Ignored") != nullptr);

    // 4. Expired confirmation (>120s) rejected cleanly
    g_simulatedMillis += 5000UL;
    gwTelegram.handleCallback(chatId, "F_CONF_ON:2:1");
    g_simulatedMillis += 125000UL; // > 120s
    gwTelegram.handleCallback(chatId, "F_ON:2:1");
    bool expiredBlocked = (!gwRadio.popCapturedTx(txDup) &&
                           strstr(gwTelegram.getLastSentMessageText(), "Confirmation Expired") != nullptr);

    CHECK(firstTapTx == 1 && secondTapBlocked && cancelledStaleBlocked &&
              reuseBlocked && expiredBlocked,
          "R4.13f Rapid double-tap, cancelled confirmation, single-use replay & 120s expiry guards verified");
  }

  // ------------------------------------------------------------------
  // 14. P8: Complete System Integration, Sustained Operation & Memory Audit
  // ------------------------------------------------------------------
  std::cout << "\n[14. P8 SYSTEM INTEGRATION, SUSTAINED OPERATION & MEMORY BOUNDS]\n";

  // Refresh all active poles back to clean ONLINE baseline after R4.13f time advance
  uint32_t s14BaseSec = (uint32_t)(g_simulatedMillis / 1000UL) + 100UL;
  g_simulatedMillis = s14BaseSec * 1000UL;
  for (uint8_t r = 0; r < 2; r++) {
    for (uint8_t idx = 0; idx < gwRegistry.getActiveCount(); idx++) {
      const RegisteredPole *ap = gwRegistry.getPoleByIndex(idx);
      if (ap && ap->status == POLE_STATUS_ACTIVE) {
        gwHeartbeat.onHeartbeatReceived(ap->poleId, s14BaseSec + (uint32_t)r);
      }
    }
  }
  gwHeartbeat.checkHealth(s14BaseSec + 3UL);
  gwTelegram.resetNotificationQueue();
  while (gwHeartbeat.hasPendingAlert()) {
    gwHeartbeat.confirmAlertsDelivered(1);
  }

  // R4.14a: TEST 1-6 Integrated Multi-Hop Isolation, Duplicate Registration Guard & Physical vs Unverified ACK
  {
    uint8_t activeBefore = gwRegistry.getActiveCount();
    PktRegisterRequestPayload dupJoin = makeJoinPayload(poleA->mac, MSCB_GATEWAY_NODE_ID, 0xCAFE0001UL, 0x44556677UL);
    PktRegisterResponsePayload dupResp;
    memset(&dupResp, 0, sizeof(dupResp));
    uint8_t dupSt = gwRegistry.handleJoinRequest(dupJoin, -58, 11, dupResp);
    bool dupGuarded = (gwRegistry.getActiveCount() == activeBefore &&
                       dupResp.assignedPoleId == poleA->poleId &&
                       dupSt == REG_RESP_APPROVED);

    // Multi-hop downlink forwarding test on Sub-Gateway A towards child D without affecting A's local dispatch:
    PoleMeshRouter subGwA;
    subGwA.begin();
    subGwA.setNodeIdentity(poleA->poleId, MSCB_GATEWAY_NODE_ID, 1);
    subGwA.updateNeighborsFromBeacon(MSCB_GATEWAY_NODE_ID, 0, 0, -58, 10, 48);
    uint8_t dummyUp[8] = {0};
    MeshWireFrame fwdOut;
    bool needFwd = false;
    MeshWireFrame upFromD = makeFrame(PKT_HEARTBEAT_PING, poleD->poleId, MSCB_GATEWAY_NODE_ID,
                                      poleA->poleId, poleD->poleId, dummyUp, sizeof(dummyUp), 0);
    subGwA.handleReceivedWireFrame(upFromD, -66, 8, fwdOut, needFwd);

    PktFeederCmdPayload cmdForD;
    memset(&cmdForD, 0, sizeof(cmdForD));
    cmdForD.targetPoleId = poleD->poleId;
    cmdForD.feederId = 1;
    cmdForD.commandAction = MSCB_FEEDER_ACT_OFF;
    MeshWireFrame dlForD = makeFrame(PKT_CMD_FEEDER_SWITCH, MSCB_GATEWAY_NODE_ID,
                                     poleD->poleId, poleA->poleId, MSCB_GATEWAY_NODE_ID,
                                     &cmdForD, sizeof(cmdForD), 0);
    needFwd = false;
    uint32_t fwdBeforeA = subGwA.getPacketsForwarded();
    bool fwdHandled = subGwA.handleReceivedWireFrame(dlForD, -60, 9, fwdOut, needFwd);
    bool subGwForwardsToDWithoutSelfExec = (fwdHandled && needFwd &&
                                            subGwA.getPacketsForwarded() == fwdBeforeA + 1 &&
                                            fwdOut.header.dstAddress == poleD->poleId &&
                                            fwdOut.header.nextHop == poleD->poleId &&
                                            fwdOut.header.hopCount == 1);

    // Command directly targeting Sub-Gateway A IS delivered locally without corrupting routing
    PktFeederCmdPayload cmdForA;
    memset(&cmdForA, 0, sizeof(cmdForA));
    cmdForA.targetPoleId = poleA->poleId;
    cmdForA.feederId = 1;
    cmdForA.commandAction = MSCB_FEEDER_ACT_ON;
    MeshWireFrame dlForA = makeFrame(PKT_CMD_FEEDER_SWITCH, MSCB_GATEWAY_NODE_ID,
                                     poleA->poleId, poleA->poleId, MSCB_GATEWAY_NODE_ID,
                                     &cmdForA, sizeof(cmdForA), 0);
    needFwd = false;
    bool forA = subGwA.handleReceivedWireFrame(dlForA, -60, 9, fwdOut, needFwd);
    bool subGwAcceptsOwnCmd = (forA && !needFwd && subGwA.isKnownDescendant(poleD->poleId));

    // Multi-stage ACK distinction over Gateway: AUX verified vs FEEDBACK_NOT_CONNECTED
    uint32_t seqAux = 0, seqNoAux = 0;
    bool tx1 = gwMesh.sendFeederCommand(poleD->poleId, 1, 1, 0, seqAux, chatId);
    bool tx2 = gwMesh.sendFeederCommand(poleE->poleId, 1, 1, 0, seqNoAux, chatId);

    PktFeederAckPayload ackClosed;
    memset(&ackClosed, 0, sizeof(ackClosed));
    ackClosed.poleId = poleD->poleId;
    ackClosed.feederId = 1;
    ackClosed.sequenceNumber = seqAux;
    ackClosed.ackState = FEEDER_ACK_CONTACTOR_CLOSED;
    ackClosed.currentRelayMask = 0x01;
    ackClosed.currentAuxMask = 0x01;
    ackClosed.auxFeedbackValid = 1;
    gwMesh.processIncomingWireFrame(makeFrame(PKT_CMD_FEEDER_ACK, poleD->poleId, MSCB_GATEWAY_NODE_ID,
                                              MSCB_GATEWAY_NODE_ID, poleA->poleId,
                                              &ackClosed, sizeof(ackClosed), 1), -64, 8);

    PktFeederAckPayload ackNoAux;
    memset(&ackNoAux, 0, sizeof(ackNoAux));
    ackNoAux.poleId = poleE->poleId;
    ackNoAux.feederId = 1;
    ackNoAux.sequenceNumber = seqNoAux;
    ackNoAux.ackState = FEEDER_ACK_FEEDBACK_NOT_CONNECTED;
    ackNoAux.currentRelayMask = 0x01;
    ackNoAux.auxFeedbackValid = 0;
    gwMesh.processIncomingWireFrame(makeFrame(PKT_CMD_FEEDER_ACK, poleE->poleId, MSCB_GATEWAY_NODE_ID,
                                              MSCB_GATEWAY_NODE_ID, poleB->poleId,
                                              &ackNoAux, sizeof(ackNoAux), 1), -66, 8);

    gwTelegram.service();
    bool auxDistinguished = (tx1 && tx2 &&
                             (gwRegistry.findPoleById(poleD->poleId)->auxFeedbackValid == 1) &&
                             (gwRegistry.findPoleById(poleE->poleId)->auxFeedbackValid == 0));

    if (!(dupGuarded && subGwForwardsToDWithoutSelfExec && subGwAcceptsOwnCmd && auxDistinguished)) {
      std::cout << "  [DBG R4.14a] dupGuarded=" << dupGuarded << "(st=" << (int)dupSt
                << ",id=" << dupResp.assignedPoleId << " vs " << poleA->poleId << ")"
                << " subGwFwd=" << subGwForwardsToDWithoutSelfExec << "(ret=" << fwdHandled << ",needFwd=" << needFwd << ")"
                << " subGwOwn=" << subGwAcceptsOwnCmd << "(forA=" << forA << ")"
                << " auxDist=" << auxDistinguished << "(tx1=" << tx1 << ",tx2=" << tx2 << ")\n";
    }
    CHECK(dupGuarded && subGwForwardsToDWithoutSelfExec && subGwAcceptsOwnCmd && auxDistinguished,
          "R4.14a TEST 1-6: Duplicate ID protection, Sub-GW isolation/routing & physical vs no-aux ACK verified");
  }

  // R4.14b: Sustained 600s Mesh Operation, Packet-Loss Stability, Exact-Once Notifications & Reboot Persistence (TEST 7-10)
  {
    gwHeartbeat.checkHealth(s14BaseSec + 5UL);
    while (gwHeartbeat.hasPendingAlert()) { gwHeartbeat.confirmAlertsDelivered(1); }
    gwTelegram.resetNotificationQueue();
    g_mockHookCalls = 0;

    uint32_t simSec = s14BaseSec + 10UL;
    bool cStayedNonOfflineOnOneDrop = true;
    int offlineNotifications = 0;
    int recoveryNotifications = 0;

    // 120 x 5s ticks = 600 seconds continuous network run
    for (int tick = 0; tick < 120; tick++) {
      simSec += 5;
      g_simulatedMillis = simSec * 1000UL;
      if (tick % 6 == 0) { // every 30s heartbeat interval
        for (uint8_t idx = 0; idx < gwRegistry.getActiveCount(); idx++) {
          const RegisteredPole *ap = gwRegistry.getPoleByIndex(idx);
          if (!ap || ap->status != POLE_STATUS_ACTIVE) continue;
          // Drop single heartbeat for poleC at tick 18 (90s); drop poleD completely during ticks 24..60 (180s)
          if (ap->poleId == poleC->poleId && tick == 18) continue;
          if (ap->poleId == poleD->poleId && tick >= 24 && tick <= 60) continue;
          gwHeartbeat.onHeartbeatReceived(ap->poleId, simSec);
        }
      }
      gwHeartbeat.checkHealth(simSec);
      if (poleC->poleId && gwHeartbeat.getPoleState(poleC->poleId) == POLE_STATE_OFFLINE) {
        cStayedNonOfflineOnOneDrop = false;
      }
      while (gwHeartbeat.hasPendingAlert()) {
        GwAlertEvent ev;
        if (gwHeartbeat.peekNextAlert(ev) && ev.poleId == poleD->poleId) {
          if (ev.newState == POLE_STATE_OFFLINE || ev.newState == POLE_STATE_UNREACHABLE_VIA_PARENT) {
            offlineNotifications++;
          } else if (ev.newState == POLE_STATE_RECOVERING || ev.newState == POLE_STATE_ONLINE) {
            recoveryNotifications++;
          }
        }
        gwHeartbeat.confirmAlertsDelivered(1);
      }
    }

    bool dRecoveredOnline = (gwHeartbeat.getPoleState(poleD->poleId) == POLE_STATE_ONLINE);
    uint8_t countBeforeReboot = gwRegistry.getActiveCount();
    uint16_t savedParentD = poleD->primaryParent;
    gwRegistry.saveRegistry();
    gwRegistry.loadRegistry();
    gwHeartbeat.begin();
    const RegisteredPole *reloadedD = gwRegistry.findPoleById(poleD->poleId);
    bool persistedClean = (gwRegistry.getActiveCount() == countBeforeReboot &&
                           reloadedD != nullptr &&
                           reloadedD->primaryParent == savedParentD);

    if (!(cStayedNonOfflineOnOneDrop && offlineNotifications == 1 && recoveryNotifications == 1 &&
          dRecoveredOnline && persistedClean)) {
      std::cout << "  [DBG R4.14b] cOk=" << cStayedNonOfflineOnOneDrop
                << " offNotif=" << offlineNotifications << " recNotif=" << recoveryNotifications
                << " dOnline=" << dRecoveredOnline << "(st=" << (int)gwHeartbeat.getPoleState(poleD->poleId) << ")"
                << " persOk=" << persistedClean << " parD=" << savedParentD << "\n";
    }
    CHECK(cStayedNonOfflineOnOneDrop && offlineNotifications == 1 && recoveryNotifications == 1 &&
              dRecoveredOnline && persistedClean,
          "R4.14b TEST 7-10: 600s sustained run, 1-drop hysteresis, exact-once alerts & Gateway reboot persistence");
  }

  // R4.14c: Static RAM Footprint, SX1278 255B Frame Bound & Duplicate Packet Flood Immunity
  {
    bool frameFitsSx1278 = (sizeof(MeshPacketHeader) == 23 && sizeof(MeshWireFrame) <= 255);
    bool controllersBounded = (sizeof(GwNodeRegistry) < 65536 &&
                               sizeof(GwMeshCoordinator) < 16384 &&
                               sizeof(GwHeartbeatMonitor) < 16384 &&
                               sizeof(GwTelegramBot) < 65536 &&
                               sizeof(PoleMeshRouter) < 8192);
    std::cout << "  [FOOTPRINT] Header=" << sizeof(MeshPacketHeader) << "B WireFrame=" << sizeof(MeshWireFrame)
              << "B | GwReg=" << sizeof(GwNodeRegistry) << "B GwMesh=" << sizeof(GwMeshCoordinator)
              << "B GwHb=" << sizeof(GwHeartbeatMonitor) << "B GwTg=" << sizeof(GwTelegramBot)
              << "B PoleMesh=" << sizeof(PoleMeshRouter) << "B\n";

    uint32_t dupBefore = gwMesh.getDuplicatesSuppressed();
    uint32_t floodTs = (uint32_t)(g_simulatedMillis / 1000UL);
    PktHeartbeatPingPayload floodHb;
    memset(&floodHb, 0, sizeof(floodHb));
    floodHb.poleId = poleA->poleId;
    memcpy(floodHb.macAddress, poleA->mac, 6);
    floodHb.sessionToken = poleA->sessionToken;
    floodHb.seqNonce = 0x99887766UL;
    floodHb.primaryParent = MSCB_GATEWAY_NODE_ID;
    floodHb.rank = 1;
    floodHb.healthState = POLE_STATE_ONLINE;
    floodHb.busVoltageV = NAN;
    floodHb.totalCurrentA = NAN;
    cmdSecurity.computeHeartbeatAuth(floodHb, floodHb.authTag);
    MeshWireFrame dupFrame = makeFrame(PKT_HEARTBEAT_PING, poleA->poleId, MSCB_GATEWAY_NODE_ID,
                                       MSCB_GATEWAY_NODE_ID, poleA->poleId, &floodHb, sizeof(floodHb), 0);
    gwMesh.processIncomingWireFrame(dupFrame, -60, 9);
    for (int f = 0; f < 64; f++) {
      gwMesh.processIncomingWireFrame(dupFrame, -60, 9);
    }
    (void)floodTs;
    uint32_t dupAfter = gwMesh.getDuplicatesSuppressed();
    CHECK(frameFitsSx1278 && controllersBounded && (dupAfter >= dupBefore + 64),
          "R4.14c SX1278 FIFO bound, controller RAM budgets & 64-frame duplicate flood suppression verified");
  }

  // R4.14d: LoRa Driver Recovery & Fault Isolation Self-Check
  {
    gwRadio.setRadioDetected(false);
    bool gwDownTruthful = (!gwRadio.isDetected() && !gwRadio.isRxReady() && !gwRadio.isTxReady());
    gwRadio.setRadioDetected(true);
    gwRadio.setMockVersionReg(0x12);
    bool gwRecovered = gwRadio.reinitIfUnavailable(0) && gwRadio.isRxReady() && gwRadio.isTxReady();

    poleRadio.setRadioDetected(false);
    bool poleDownTruthful = (!poleRadio.isDetected() && !poleRadio.isRxReady() && !poleRadio.isTxReady());
    poleRadio.setRadioDetected(true);
    poleRadio.setMockVersionReg(0x12);
    bool poleRecovered = poleRadio.reinitIfUnavailable(0) && poleRadio.isRxReady() && poleRadio.isTxReady();

    CHECK(gwDownTruthful && gwRecovered && poleDownTruthful && poleRecovered,
          "R4.14d Gateway & FieldPole LoRa radio fault detection and reinitIfUnavailable recovery verified");
  }

  std::cout << "\n============================================================"
               "==========\n";
  std::cout << " R4 SUMMARY: " << g_pass << " PASSED, " << g_fail << " FAILED\n";
  std::cout << "============================================================"
               "==========\n";
  return (g_fail == 0) ? 0 : 1;
}
