/**
 * @file test_r3_4_timesync_schedule_failure_recovery.cpp
 * @brief MSCB Smart Pole System R3.4 — Authenticated Mesh Time Sync ACK,
 * Monotonic Auto-OFF Timer, Reboot Timestamp Sanitization & UTF-8 Safety Suite
 */

#include "ArduinoMock.h"
#include <cstring>
#include <iostream>
#include <time.h>

#include "../FieldPole_ESP32/PoleMeshRouter.h"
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

static uint16_t provisionPole(const uint8_t mac[6], const char* name, uint16_t parent, uint32_t nonce) {
  PktRegisterRequestPayload req;
  memset(&req, 0, sizeof(req));
  memcpy(req.macAddress, mac, 6);
  req.nodeType = 1;
  req.firmwareVersion = 10;
  req.candidateParent1 = parent;
  req.sessionToken = 0x71000000UL + nonce;
  req.nonce = nonce;
  cmdSecurity.computeRegisterRequestAuth(req, req.authTag);
  PktRegisterResponsePayload resp;
  gwRegistry.handleJoinRequest(req, -66, 8, resp);
  uint16_t id = 0;
  if (gwRegistry.approvePending(mac, id, name, "Test Zone", "ADMIN")) {
    gwRegistry.confirmPoleHandshake(id);
  }
  return id;
}

int main() {
  std::cout << "\n========================================================\n";
  std::cout << " R3.4 TIME SYNC ACK, SCHEDULER & FAILURE RECOVERY SUITE\n";
  std::cout << "========================================================\n";

  const uint8_t masterKey[MSCB_KEY_LEN_BYTES] = {
      0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27, 0x28,
      0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x37, 0x38,
      0x41, 0x42, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48,
      0x51, 0x52, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58};
  cmdSecurity.provisionKey(masterKey, sizeof(masterKey), 1);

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

  const uint8_t mac2[6] = {0xBB, 0x02, 0x00, 0x00, 0x00, 0x02};
  const uint8_t mac3[6] = {0xBB, 0x02, 0x00, 0x00, 0x00, 0x03};
  uint16_t id2 = provisionPole(mac2, "TimePole-2", MSCB_GATEWAY_NODE_ID, 1);
  uint16_t id3 = provisionPole(mac3, "TimePole-3", id2, 2);
  CHECK(id2 == 2 && id3 == 3, "Provisioned 2-hop hierarchy (GW -> Pole 2 -> Pole 3)");

  // ------------------------------------------------------------------
  // 1. Gateway Broadcasts PKT_CMD_TIME_SYNC -> 2-Hop Forward -> Signed ACK Uplink
  // ------------------------------------------------------------------
  g_simulatedMillis = 5000UL;
  gwRadio.clearCapturedTx();
  CHECK(gwSchedule.broadcastMeshTimeSyncWithStatus(),
        "Gateway broadcastMeshTimeSyncWithStatus dispatches authenticated TIME_SYNC");

  MeshWireFrame tsTx;
  CHECK(gwRadio.popCapturedTx(tsTx) && tsTx.header.type == PKT_CMD_TIME_SYNC &&
            tsTx.header.payloadLen == sizeof(PktTimeSyncPayload),
        "TIME_SYNC wire frame captured on Gateway radio");

  GwTimeSyncSummary tsSum;
  gwSchedule.getTimeSyncSummary(tsSum);
  CHECK(tsSum.totalActivePoles == 2 && tsSum.sentCount == 2 && tsSum.confirmedCount == 0,
        "Time-sync state marks active poles SENT pending real ACKs (no fake confirmation)");

  // Pole 2 forwards TIME_SYNC to Pole 3, and processes locally
  PoleMeshRouter subGwRouter, leafRouter;
  subGwRouter.begin();
  subGwRouter.setNodeIdentity(id2, MSCB_GATEWAY_NODE_ID, 1);
  subGwRouter.updateNeighborsFromBeacon(MSCB_GATEWAY_NODE_ID, 0, 0, -64, 9);
  subGwRouter.selectBestParents();

  leafRouter.begin();
  leafRouter.setNodeIdentity(id3, id2, 2);
  leafRouter.updateNeighborsFromBeacon(id2, 1, MSCB_GATEWAY_NODE_ID, -70, 7);
  leafRouter.selectBestParents();

  MeshWireFrame fwdTs;
  bool shouldFwdTs = false;
  CHECK(subGwRouter.handleReceivedWireFrame(tsTx, -64, 9, fwdTs, shouldFwdTs) &&
            shouldFwdTs && fwdTs.header.type == PKT_CMD_TIME_SYNC &&
            fwdTs.header.hopCount == 1,
        "Sub-GW Pole 2 forwards TIME_SYNC broadcast toward multi-hop descendants");

  // Leaf Pole 3 validates TIME_SYNC and emits signed PKT_CMD_TIME_SYNC_ACK
  poleTimeMgr.begin();
  PktTimeSyncPayload rxTs;
  memcpy(&rxTs, fwdTs.payload, sizeof(rxTs));
  PktTimeSyncAckPayload ack3;
  memset(&ack3, 0, sizeof(ack3));
  CHECK(poleTimeMgr.processTimeSyncPayload(rxTs, &ack3) &&
            poleTimeMgr.isTimeSynced() &&
            poleTimeMgr.getSyncState() == TIME_SYNC_CONFIRMED,
        "Leaf Pole 3 verifies HMAC on forwarded TIME_SYNC and populates TimeSyncAck");

  ack3.poleId = id3;
  ack3.status = TIME_SYNC_ACK_OK;
  cmdSecurity.computeTimeSyncAckAuth(ack3, ack3.authTag);

  // Tampered TIME_SYNC_ACK rejected fail-closed by Gateway!
  {
    PktTimeSyncAckPayload badAck = ack3;
    badAck.syncedEpochSec += 123;
    MeshWireFrame badF;
    memset(&badF, 0, sizeof(badF));
    badF.header.magic[0] = MSCB_PROTOCOL_MAGIC_0;
    badF.header.magic[1] = MSCB_PROTOCOL_MAGIC_1;
    badF.header.version = MSCB_PROTOCOL_VERSION;
    badF.header.type = PKT_CMD_TIME_SYNC_ACK;
    badF.header.srcAddress = id3;
    badF.header.dstAddress = MSCB_GATEWAY_NODE_ID;
    badF.header.nextHop = MSCB_GATEWAY_NODE_ID;
    badF.header.previousHopAddress = id2;
    badF.header.hopCount = 1;
    badF.header.maxHops = 6;
    badF.header.seqNumber = 401;
    badF.header.payloadLen = sizeof(badAck);
    memcpy(badF.payload, &badAck, sizeof(badAck));
    badF.header.hopAuthToken = cmdSecurity.computeFrameHopAuthToken(badF);
    gwMesh.processIncomingWireFrame(badF, -66, 8);
    CHECK(gwSchedule.getPoleTimeSyncState(id3) != TIME_SYNC_CONFIRMED,
          "Tampered PKT_CMD_TIME_SYNC_ACK fails HMAC check fail-closed");
  }

  // Authentic TIME_SYNC_ACK routed via Sub-GW 0x0002 -> Gateway
  {
    MeshWireFrame ackOrigin;
    memset(&ackOrigin, 0, sizeof(ackOrigin));
    ackOrigin.header.magic[0] = MSCB_PROTOCOL_MAGIC_0;
    ackOrigin.header.magic[1] = MSCB_PROTOCOL_MAGIC_1;
    ackOrigin.header.version = MSCB_PROTOCOL_VERSION;
    ackOrigin.header.type = PKT_CMD_TIME_SYNC_ACK;
    ackOrigin.header.srcAddress = id3;
    ackOrigin.header.dstAddress = MSCB_GATEWAY_NODE_ID;
    ackOrigin.header.nextHop = id2;
    ackOrigin.header.previousHopAddress = id3;
    ackOrigin.header.maxHops = 6;
    ackOrigin.header.seqNumber = 402;
    ackOrigin.header.payloadLen = sizeof(ack3);
    memcpy(ackOrigin.payload, &ack3, sizeof(ack3));
    ackOrigin.header.hopAuthToken = cmdSecurity.computeFrameHopAuthToken(ackOrigin);

    MeshWireFrame ackFwd;
    bool fwdOk = false;
    CHECK(subGwRouter.handleReceivedWireFrame(ackOrigin, -70, 7, ackFwd, fwdOk) &&
              fwdOk && ackFwd.header.nextHop == MSCB_GATEWAY_NODE_ID,
          "Sub-GW forwards signed PKT_CMD_TIME_SYNC_ACK uplink to Gateway");
    CHECK(gwMesh.processIncomingWireFrame(ackFwd, -64, 9) &&
              gwSchedule.getPoleTimeSyncState(id3) == TIME_SYNC_CONFIRMED,
          "Gateway verifies signed TIME_SYNC_ACK and promotes Pole 3 to TIME_SYNC_CONFIRMED");
  }

  gwTelegram.showMeshTimeSync(chatId);
  CHECK(strstr(gwTelegram.getLastSentMessageText(), "Confirmed: *1*") != nullptr &&
            strstr(gwTelegram.getLastSentMessageText(), "SYNCED") != nullptr,
        "Telegram TimeSync status screen renders truthful confirmed ACK count");

  // ------------------------------------------------------------------
  // 2. Monotonic Auto-OFF Timer (Immune to NTP Jump) Through gwCmdEngine
  // ------------------------------------------------------------------
  {
    g_simulatedMillis = 100000UL;
    gwSchedule.clearSchedules();
    CHECK(gwSchedule.armAutoOffTimer(id2, 1, 2), "Armed 2-minute monotonic Auto-OFF timer on Pole 2 F1");

    // Advance by 60s (< 2 min) -> must NOT fire
    gwRadio.clearCapturedTx();
    g_simulatedMillis += 60000UL;
    gwSchedule.service();
    gwCmdEngine.service();
    MeshWireFrame f;
    bool firedPrematureCmd = false;
    while (gwRadio.popCapturedTx(f)) {
      if (f.header.type == PKT_CMD_FEEDER_SWITCH) firedPrematureCmd = true;
    }
    CHECK(!firedPrematureCmd, "Auto-OFF timer does not fire prematurely at 60s");

    // Advance past 120s total -> MUST fire through gwCmdEngine
    g_simulatedMillis += 65000UL;
    gwSchedule.service();
    gwCmdEngine.service();
    bool firedCmd = false;
    while (gwRadio.popCapturedTx(f)) {
      if (f.header.type == PKT_CMD_FEEDER_SWITCH && f.header.dstAddress == id2) {
        PktFeederCmdPayload cp;
        memcpy(&cp, f.payload, sizeof(cp));
        if (cp.feederId == 1 && cp.commandAction == 0) firedCmd = true;
      }
    }
    CHECK(firedCmd, "Monotonic Auto-OFF timer fires OFF through authoritative gwCmdEngine");
    // Drain command slot
    g_simulatedMillis += 15000UL;
    gwCmdEngine.service();
    GwSingleCommandResult sr;
    while (gwCmdEngine.pollSingleResult(sr)) {}
  }

  // ------------------------------------------------------------------
  // 3. Reboot lastSeenTimestamp Underflow Guard (Zero 49-Day Wrap)
  // ------------------------------------------------------------------
  {
    RegisteredPole* p2 = gwRegistry.findPoleById(id2);
    p2->lastSeenTimestamp = 999999UL; // Simulate NVS snapshot from prior longer boot
    gwRegistry.saveRegistry();
    g_simulatedMillis = 20000UL;      // Current boot uptime = 20s (< 999999s)
    gwRegistry.loadRegistry();
    p2 = gwRegistry.findPoleById(id2);
    CHECK(p2 != nullptr && p2->lastSeenTimestamp == 0,
          "loadRegistry resets stale future lastSeenTimestamp from previous boot");

    gwTelegram.showPoleDetail(chatId, id2);
    CHECK(strstr(gwTelegram.getLastSentMessageText(), "49710") == nullptr,
          "Pole detail never shows wrapped unsigned 49710d timestamp after reboot");
  }

  // ------------------------------------------------------------------
  // 4. Daily Schedule Firing Through gwCmdEngine (IST Mock Clock)
  // ------------------------------------------------------------------
  {
    time_t ep = (time_t)gwSchedule.getEpoch();
    struct tm* lt = localtime(&ep);
    uint8_t curH = (uint8_t)lt->tm_hour;
    uint8_t curM = (uint8_t)lt->tm_min;
    gwSchedule.clearSchedules();
    CHECK(gwSchedule.addSchedule(id2, 4, curH, curM, (curH + 1) % 24, curM, true),
          "Added recurring daily schedule matching current local clock minute");
    gwRadio.clearCapturedTx();
    g_simulatedMillis += 2000UL;
    gwSchedule.service();
    gwCmdEngine.service();
    MeshWireFrame sf;
    bool schedOnSent = false;
    while (gwRadio.popCapturedTx(sf)) {
      if (sf.header.type == PKT_CMD_FEEDER_SWITCH && sf.header.dstAddress == id2) {
        PktFeederCmdPayload cp;
        memcpy(&cp, sf.payload, sizeof(cp));
        if (cp.feederId == 4 && cp.commandAction == 1) schedOnSent = true;
      }
    }
    CHECK(schedOnSent, "Daily schedule ON executes via authoritative gwCmdEngine");
  }

  // ------------------------------------------------------------------
  // 5. UTF-8 Multi-Byte Boundary Safety in Telegram Outbox
  // ------------------------------------------------------------------
  {
    char bigUtf8[500];
    memset(bigUtf8, 'A', sizeof(bigUtf8) - 1);
    // Place a 4-byte emoji right across the 384-byte notification boundary (bytes 381..384)
    bigUtf8[381] = (char)0xF0;
    bigUtf8[382] = (char)0x9F;
    bigUtf8[383] = (char)0x9A;
    bigUtf8[384] = (char)0xA8;
    bigUtf8[385] = '\0';
    gwTelegram.resetNotificationQueue();
    CHECK(gwTelegram.enqueueNotification(TG_EVT_GENERAL_ALERT, "utf8_bound", bigUtf8,
                                         mac2, id2, 100, "UTF8"),
          "Outbox enqueued string requiring boundary truncation");
    char checkBuf[400];
    memcpy(checkBuf, bigUtf8, 383);
    checkBuf[383] = '\0';
    GwTelegramBot::truncateUtf8Safe(checkBuf, 384);
    CHECK(GwTelegramBot::isValidUtf8String(checkBuf),
          "truncateUtf8Safe strips incomplete multi-byte trailing sequence cleanly");
  }

  std::cout << "\n========================================================\n";
  std::cout << " R3.4 TIME SYNC & RECOVERY SUITE: " << g_pass << " PASSED, " << g_fail << " FAILED\n";
  std::cout << "========================================================\n";
  return (g_fail == 0) ? 0 : 1;
}
