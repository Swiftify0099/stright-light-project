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

  std::cout << "\n============================================================"
               "==========\n";
  std::cout << " R4 SUMMARY: " << g_pass << " PASSED, " << g_fail << " FAILED\n";
  std::cout << "============================================================"
               "==========\n";
  return (g_fail == 0) ? 0 : 1;
}
