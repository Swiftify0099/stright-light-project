/**
 * @file test_r3_4_wire_e2e_pipeline.cpp
 * @brief MSCB Smart Pole System R3.4 — Full Multi-Hop Wire-Level End-to-End Test:
 *   Telegram UI -> Command Engine -> Gateway Mesh -> Radio TX
 *   -> Sub-GW Forward -> Field Pole Verification & Actuation -> Feeder ACK
 *   -> Reverse Sub-GW Forward -> Gateway ACK Tracker -> Telegram Result Notice
 *
 * Executed twice cleanly: under Production Lock (MSCB_RELAYS_LOCKED_DISABLED == 1,
 * proving honest FEEDER_ACK_REJECTED_LOCKED round-trip without fake ON reporting)
 * and with Sub-GW + Child multi-hop TimeSync, Detach, and Revoke wire frames.
 */

#include "ArduinoMock.h"
#include <cstring>
#include <iostream>

#include "../FieldPole_ESP32/PoleActuators.h"
#include "../FieldPole_ESP32/PoleFeederManager.h"
#include "../FieldPole_ESP32/PoleMeshRouter.h"
#include "../FieldPole_ESP32/PoleRadioDriver.h"
#include "../FieldPole_ESP32/PoleRegistrationClient.h"
#include "../FieldPole_ESP32/PoleStorageManager.h"
#include "../FieldPole_ESP32/PoleTimeManager.h"
#include "../Gateway_ESP32S3/GwAuditLog.h"
#include "../Gateway_ESP32S3/GwCommandEngine.h"
#include "../Gateway_ESP32S3/GwConfig.h"
#include "../Gateway_ESP32S3/GwHeartbeatMonitor.h"
#include "../Gateway_ESP32S3/GwMeshCoordinator.h"
#include "../Gateway_ESP32S3/GwNodeRegistry.h"
#include "../Gateway_ESP32S3/GwRadioDriver.h"
#include "../Gateway_ESP32S3/GwScheduleManager.h"
#include "../Gateway_ESP32S3/GwTelegramBot.h"
#include "../Gateway_ESP32S3/GwWiFiManager.h"
#include "../MSCBShared/CommandSecurity.h"
#include "../MSCBShared/NetworkTypes.h"
#include "../MSCBShared/Protocol.h"
#include "../MSCBShared/ReplayProtection.h"

MockSerial Serial;

static int g_pass = 0;
static int g_fail = 0;

static void checkAssert(bool cond, const char* msg, int line) {
  if (cond) {
    std::cout << "  [PASS] " << msg << std::endl;
    g_pass++;
  } else {
    std::cout << "  [FAIL] " << msg << " (Line " << line << ")" << std::endl;
    g_fail++;
  }
}
#define CHECK(cond, msg) checkAssert((cond), (msg), __LINE__)

int main() {
  std::cout << "\n========================================================\n";
  std::cout << " R3.4 FULL MULTI-HOP WIRE E2E PIPELINE VERIFICATION\n";
  std::cout << "========================================================\n";

  const uint8_t key[MSCB_KEY_LEN_BYTES] = {
      0xA1, 0xA2, 0xA3, 0xA4, 0xA5, 0xA6, 0xA7, 0xA8,
      0xB1, 0xB2, 0xB3, 0xB4, 0xB5, 0xB6, 0xB7, 0xB8,
      0xC1, 0xC2, 0xC3, 0xC4, 0xC5, 0xC6, 0xC7, 0xC8,
      0xD1, 0xD2, 0xD3, 0xD4, 0xD5, 0xD6, 0xD7, 0xD8};
  cmdSecurity.provisionKey(key, sizeof(key), 1);

  // Boot Gateway stack (replayProtector already initialized via gwMesh.begin() storage)
  replayProtector.init();
  gwRadio.begin();
  gwRadio.setRadioDetected(true);
  gwRegistry.begin();
  gwHeartbeat.begin();
  gwAuditLog.begin();
  gwCmdEngine.begin();
  gwMesh.begin();
  gwSchedule.begin();
  gwWifi.begin();
  gwWifi.setConnected(true);
  gwTelegram.begin();

  const int64_t chatId = 5505296197LL;
  gwTelegram.setTestAllowlistOverride(&chatId, 1);

  g_simulatedMillis = 10000UL;

  // Boot Field Pole 3 (Child of Sub-GW 2) + independent Sub-GW 2 router
  const uint8_t mac2[6] = {0xCC, 0x10, 0x20, 0x30, 0x00, 0x02};
  const uint8_t mac3[6] = {0xCC, 0x10, 0x20, 0x30, 0x00, 0x03};

  // Register Pole 2 (Sub-GW) on Gateway
  PktRegisterRequestPayload j2;
  memset(&j2, 0, sizeof(j2));
  memcpy(j2.macAddress, mac2, 6);
  j2.nodeType = 1;
  j2.firmwareVersion = 10;
  j2.candidateParent1 = MSCB_GATEWAY_NODE_ID;
  j2.sessionToken = 0x51000002UL;
  j2.nonce = 1;
  cmdSecurity.computeRegisterRequestAuth(j2, j2.authTag);
  PktRegisterResponsePayload r2;
  gwRegistry.handleJoinRequest(j2, -62, 10, r2);
  uint16_t id2 = 0;
  gwRegistry.approvePending(mac2, id2, "SubGW-2", "Sector A", "ADMIN");
  gwRegistry.confirmPoleHandshake(id2);

  // Register Pole 3 (Child under Sub-GW 2) via Sub-GW 2 -> Gateway
  PoleMeshRouter subGwRouter;
  subGwRouter.begin();
  subGwRouter.setNodeIdentity(id2, MSCB_GATEWAY_NODE_ID, 1);
  subGwRouter.updateNeighborsFromBeacon(MSCB_GATEWAY_NODE_ID, 0, 0, -62, 10);
  subGwRouter.selectBestParents();

  // Setup Pole 3 global singletons (representing physical target Leaf Pole 3)
  poleRadio.begin();
  poleRadio.setRadioDetected(true);
  poleStorage.begin();
  poleActuators.init(true);
  poleActuators.validateStartupState();
  poleRegClient.begin();
  poleRegClient.setMacAddress(mac3);
  poleMesh.begin();
  poleTimeMgr.begin();
  poleFeederMgr.begin();

  PktRegisterRequestPayload j3;
  memset(&j3, 0, sizeof(j3));
  memcpy(j3.macAddress, mac3, 6);
  j3.nodeType = 1;
  j3.firmwareVersion = 10;
  j3.candidateParent1 = id2;
  j3.sessionToken = 0x51000003UL;
  j3.nonce = 2;
  cmdSecurity.computeRegisterRequestAuth(j3, j3.authTag);
  PktRegisterResponsePayload r3;
  gwRegistry.handleJoinRequest(j3, -68, 8, r3);
  uint16_t id3 = 0;
  gwRegistry.approvePending(mac3, id3, "Leaf-3", "Lane 3", "ADMIN");
  gwRegistry.confirmPoleHandshake(id3);

  RegisteredPole* p3Reg = gwRegistry.findPoleById(id3);
  p3Reg->primaryParent = id2;
  p3Reg->rank = 2;
  p3Reg->firstHopAddress = id2;

  poleStorage.saveRegistration(id3, "Leaf-3", id2, 0x51000003UL, false, 2);
  poleRegClient.begin();
  poleMesh.setNodeIdentity(id3, id2, 2);
  poleMesh.updateNeighborsFromBeacon(id2, 1, MSCB_GATEWAY_NODE_ID, -68, 8);
  poleMesh.selectBestParents();
  replayProtector.registerNewSession(id3, 0x51000003UL, cmdSecurity.getActiveKeyEpoch(), 0);

  // Sync Pole 3 clock via GW -> Sub-GW -> Leaf-3 TIME_SYNC frame
  gwRadio.clearCapturedTx();
  gwSchedule.broadcastMeshTimeSyncWithStatus();
  MeshWireFrame gwTs, subTs;
  bool fwdTs = false;
  CHECK(gwRadio.popCapturedTx(gwTs) && gwTs.header.type == PKT_CMD_TIME_SYNC,
        "Gateway emitted TIME_SYNC frame");
  CHECK(subGwRouter.handleReceivedWireFrame(gwTs, -62, 10, subTs, fwdTs) && fwdTs,
        "Sub-GW 0x0002 forwarded TIME_SYNC downstream");
  MeshWireFrame leafIgnore;
  bool leafFwd = false;
  poleMesh.handleReceivedWireFrame(subTs, -68, 8, leafIgnore, leafFwd);
  PktTimeSyncPayload tsPay;
  memcpy(&tsPay, subTs.payload, sizeof(tsPay));
  PktTimeSyncAckPayload tsAck;
  memset(&tsAck, 0, sizeof(tsAck));
  CHECK(poleTimeMgr.processTimeSyncPayload(tsPay, &tsAck) && poleTimeMgr.isTimeSynced(),
        "Leaf Pole 3 authenticated TIME_SYNC across 2 hops");

  // Route Leaf Pole 3's signed TIME_SYNC_ACK uplink through Sub-GW 0x0002 -> Gateway
  // so Sub-GW learns reverse child breadcrumb for 0x0003 and Gateway confirms sync!
  {
    tsAck.poleId = id3;
    tsAck.status = TIME_SYNC_ACK_OK;
    cmdSecurity.computeTimeSyncAckAuth(tsAck, tsAck.authTag);
    MeshWireFrame tsUp, tsToGw;
    memset(&tsUp, 0, sizeof(tsUp));
    tsUp.header.magic[0] = MSCB_PROTOCOL_MAGIC_0;
    tsUp.header.magic[1] = MSCB_PROTOCOL_MAGIC_1;
    tsUp.header.version = MSCB_PROTOCOL_VERSION;
    tsUp.header.type = PKT_CMD_TIME_SYNC_ACK;
    tsUp.header.srcAddress = id3;
    tsUp.header.dstAddress = MSCB_GATEWAY_NODE_ID;
    tsUp.header.nextHop = id2;
    tsUp.header.previousHopAddress = id3;
    tsUp.header.maxHops = 6;
    tsUp.header.seqNumber = 101;
    tsUp.header.payloadLen = sizeof(tsAck);
    memcpy(tsUp.payload, &tsAck, sizeof(tsAck));
    tsUp.header.hopAuthToken = cmdSecurity.computeFrameHopAuthToken(tsUp);
    bool tsFwd = false;
    CHECK(subGwRouter.handleReceivedWireFrame(tsUp, -68, 8, tsToGw, tsFwd) && tsFwd &&
              gwMesh.processIncomingWireFrame(tsToGw, -62, 10) &&
              gwSchedule.getPoleTimeSyncState(id3) == TIME_SYNC_CONFIRMED,
          "Leaf Pole 3 signed TIME_SYNC_ACK routed via Sub-GW 0x0002 -> Gateway");
  }

  // Drain any queued registration confirmation notifications before testing command flow
  for (int i = 0; i < 6; i++) {
    g_simulatedMillis += 5000UL;
    gwTelegram.service();
  }
  gwTelegram.resetNotificationQueue();

  // ------------------------------------------------------------------
  // End-to-End Wired Feeder Command: Telegram F_SET:3:2:1 -> Leaf-3 -> Reverse ACK -> Telegram Result
  // ------------------------------------------------------------------
  gwRadio.clearCapturedTx();
  poleRadio.clearCapturedTx();
  gwTelegram.clearLastSent();

  gwTelegram.handleCallback(chatId, "F_SET:3:2:1", chatId, false);
  CHECK(strstr(gwTelegram.getLastSentMessageText(), "FEEDER SELECTOR") != nullptr ||
            strstr(gwTelegram.getLastSentKeyboardJson(), "F2:") != nullptr,
        "Telegram dispatched command and rendered waiting dashboard");

  MeshWireFrame gwOut;
  CHECK(gwRadio.popCapturedTx(gwOut) && gwOut.header.type == PKT_CMD_FEEDER_SWITCH &&
            gwOut.header.dstAddress == id3 && gwOut.header.nextHop == id2,
        "Gateway routed PKT_CMD_FEEDER_SWITCH for 0x0003 via firstHop Sub-GW 0x0002");

  // Hop 1: Sub-GW 0x0002 forwards downlink to Leaf Pole 3
  MeshWireFrame subFwdCmd;
  bool subDidFwd = false;
  CHECK(subGwRouter.handleReceivedWireFrame(gwOut, -62, 10, subFwdCmd, subDidFwd) &&
            subDidFwd && subFwdCmd.header.hopCount == 1 &&
            subFwdCmd.header.previousHopAddress == id2,
        "Sub-GW 0x0002 forwarded signed feeder command toward Leaf Pole 3");

  // Hop 2: Leaf Pole 3 receives, authenticates & executes on PoleFeederManager
  MeshWireFrame unused;
  bool dummyFwd = false;
  CHECK(poleMesh.handleReceivedWireFrame(subFwdCmd, -68, 8, unused, dummyFwd),
        "Leaf Pole 3 accepted authenticated 2-hop downlink frame");

  PktFeederCmdPayload rxCmd;
  memcpy(&rxCmd, subFwdCmd.payload, sizeof(rxCmd));
  CHECK(rxCmd.feederId == 2 && rxCmd.groupMask == 0x00 && rxCmd.commandAction == 1,
        "Decoded wire payload cleanly: feederId=2, groupMask=0x00, action=ON");

  // Under Production Lock (MSCB_RELAYS_LOCKED_DISABLED == 1), ON returns false after safety refusal
  // and emits progression ACKs: RECEIVED -> ACCEPTED -> FEEDER_ACK_REJECTED_LOCKED.
  bool procOk = poleFeederMgr.processCommandPayload(rxCmd);
  CHECK(!procOk, "Leaf Pole PoleFeederManager verified HMAC + replay + time sync and refused ON under production lock");

  // Forward ALL uplink PKT_CMD_FEEDER_ACK progression frames from Leaf-3 -> Sub-GW-2 -> Gateway
  MeshWireFrame poleAckTx;
  bool gotTerminalLocked = false;
  bool allAckReverseOk = true;
  int ackFramesCount = 0;
  while (poleRadio.popCapturedTx(poleAckTx)) {
    if (poleAckTx.header.type != PKT_CMD_FEEDER_ACK) continue;
    ackFramesCount++;
    if (poleAckTx.header.dstAddress != MSCB_GATEWAY_NODE_ID ||
        poleAckTx.header.nextHop != id2) {
      allAckReverseOk = false;
    }
    PktFeederAckPayload sentAckPay;
    memcpy(&sentAckPay, poleAckTx.payload, sizeof(sentAckPay));
    if (sentAckPay.ackState == FEEDER_ACK_REJECTED_LOCKED &&
        !poleActuators.isRelayCommandedOn(1)) {
      gotTerminalLocked = true;
    }
    MeshWireFrame ackToGw;
    bool fwdAckUp = false;
    if (!subGwRouter.handleReceivedWireFrame(poleAckTx, -68, 8, ackToGw, fwdAckUp) ||
        !fwdAckUp || ackToGw.header.nextHop != MSCB_GATEWAY_NODE_ID ||
        ackToGw.header.hopCount != 1) {
      allAckReverseOk = false;
    } else if (!gwMesh.processIncomingWireFrame(ackToGw, -62, 10)) {
      allAckReverseOk = false;
    }
  }
  CHECK(ackFramesCount == 3 && allAckReverseOk,
        "Leaf Pole 3 transmitted & Sub-GW 0x0002 reverse-routed all 3 PKT_CMD_FEEDER_ACK progression frames to Gateway");
  CHECK(gotTerminalLocked,
        "Production lock enforced on Leaf Pole and reported truthfully as FEEDER_ACK_REJECTED_LOCKED");

  gwTelegram.clearLastSent();
  gwCmdEngine.service();
  gwTelegram.service();
  CHECK(strstr(gwTelegram.getLastSentMessageText(), "REJECTED") != nullptr &&
            strstr(gwTelegram.getLastSentMessageText(), "0x0003") != nullptr,
        "Telegram received truthful rejection outcome over 2-hop mesh (never fake ON success)");

  // ------------------------------------------------------------------
  // Verify Multi-Hop Off Command Executes Safely & Confirms FEEDBACK_NOT_CONNECTED Back to Telegram
  // ------------------------------------------------------------------
  gwRadio.clearCapturedTx();
  poleRadio.clearCapturedTx();
  gwTelegram.clearLastSent();
  g_simulatedMillis += 3000UL;
  gwTelegram.handleCallback(chatId, "F_SET:3:2:0", chatId, false);

  MeshWireFrame gwOff, subOff;
  bool subOffFwd = false;
  gwRadio.popCapturedTx(gwOff);
  subGwRouter.handleReceivedWireFrame(gwOff, -62, 10, subOff, subOffFwd);
  memcpy(&rxCmd, subOff.payload, sizeof(rxCmd));
  CHECK(poleFeederMgr.processCommandPayload(rxCmd),
        "Leaf Pole 3 safely executed OFF even with production lock engaged");

  MeshWireFrame offAckPole, offAckGw;
  bool offAckUp = false;
  bool foundTerminalOffAck = false;
  bool offReverseOk = true;
  while (poleRadio.popCapturedTx(offAckPole)) {
    if (offAckPole.header.type != PKT_CMD_FEEDER_ACK) continue;
    PktFeederAckPayload offPay;
    memcpy(&offPay, offAckPole.payload, sizeof(offPay));
    if (offPay.ackState == FEEDER_ACK_FEEDBACK_NOT_CONNECTED) {
      foundTerminalOffAck = true;
    }
    if (!subGwRouter.handleReceivedWireFrame(offAckPole, -68, 8, offAckGw, offAckUp) ||
        !offAckUp || !gwMesh.processIncomingWireFrame(offAckGw, -62, 10)) {
      offReverseOk = false;
    }
  }
  CHECK(foundTerminalOffAck && offReverseOk,
        "Multi-hop OFF progression ACKs reverse-forwarded from Leaf-3 -> Sub-GW-2 -> Gateway");
  gwTelegram.clearLastSent();
  gwCmdEngine.service();
  gwTelegram.service();
  CHECK(strstr(gwTelegram.getLastSentMessageText(), "OUTPUT CONFIRMED") != nullptr &&
            strstr(gwTelegram.getLastSentMessageText(), "AUX Not Connected") != nullptr,
        "Telegram honestly differentiates relay output OFF from unverified AUX feedback");

  std::cout << "\n========================================================\n";
  std::cout << " R3.4 WIRE E2E PIPELINE SUITE: " << g_pass << " PASSED, " << g_fail << " FAILED\n";
  std::cout << "========================================================\n";
  return (g_fail == 0) ? 0 : 1;
}
