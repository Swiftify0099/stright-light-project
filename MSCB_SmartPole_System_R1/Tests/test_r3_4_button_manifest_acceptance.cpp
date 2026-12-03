/**
 * @file test_r3_4_button_manifest_acceptance.cpp
 * @brief MSCB Smart Pole System R3.4 — Exhaustive Button Manifest, Inline & Reply
 * Keyboard Pipeline, Guarded Confirmation, Authorization & Rejection Matrix
 */

#include "ArduinoMock.h"
#include <cstring>
#include <iostream>
#include <set>
#include <string>
#include <vector>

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

static int countAndValidateInlineKb(const char* kbJson, std::set<std::string>& outCbs) {
  outCbs.clear();
  if (!kbJson || kbJson[0] == '\0') return 0;
  String clean, err;
  if (!GwTelegramBot::validateKeyboardJson(kbJson, true, clean, err)) {
    return -1;
  }
  int cnt = 0;
  const char* p = kbJson;
  while ((p = strstr(p, "\"callback_data\"")) != nullptr) {
    const char* q1 = strchr(p + 15, '"');
    if (!q1) break;
    const char* q2 = strchr(q1 + 1, '"');
    if (!q2) break;
    size_t len = (size_t)(q2 - (q1 + 1));
    if (len < 1 || len > 64) return -2;
    outCbs.insert(std::string(q1 + 1, len));
    cnt++;
    p = q2 + 1;
  }
  return cnt;
}

static uint16_t registerConfirmedPole(const uint8_t mac[6], const char* name,
                                      const char* loc, uint16_t parent,
                                      uint32_t nonce) {
  PktRegisterRequestPayload req;
  memset(&req, 0, sizeof(req));
  memcpy(req.macAddress, mac, 6);
  req.nodeType = 1;
  req.firmwareVersion = 10;
  req.candidateParent1 = parent;
  req.sessionToken = 0x81000000UL + nonce;
  req.nonce = nonce;
  cmdSecurity.computeRegisterRequestAuth(req, req.authTag);
  PktRegisterResponsePayload resp;
  if (gwRegistry.handleJoinRequest(req, -65, 9, resp) != REG_RESP_PENDING_APPROVAL) return 0;
  uint16_t id = 0;
  if (!gwRegistry.approvePending(mac, id, name, loc, "ADMIN")) return 0;
  gwRegistry.confirmPoleHandshake(id);
  return id;
}

static bool g_apiForce429 = false;
static int g_ansCount = 0;
static int g_sendMsgCount = 0;
static std::string g_lastApiMethod;
static std::string g_lastApiBody;

static bool mockApiHandler(const char* method, const char* jsonBody,
                           int& outHttp, String& outResp, uint32_t& outRa) {
  g_lastApiMethod = method ? method : "";
  g_lastApiBody = jsonBody ? jsonBody : "";
  outRa = 0;
  if (g_lastApiMethod == "getMe") {
    outHttp = 200;
    outResp = "{\"ok\":true,\"result\":{\"username\":\"mscb_test_bot\",\"first_name\":\"MSCB\"}}";
    return true;
  }
  if (strncmp(g_lastApiMethod.c_str(), "deleteWebhook", 13) == 0) {
    outHttp = 200;
    outResp = "{\"ok\":true,\"result\":true}";
    return true;
  }
  if (g_lastApiMethod == "answerCallbackQuery") {
    g_ansCount++;
    outHttp = 200;
    outResp = "{\"ok\":true,\"result\":true}";
    return true;
  }
  g_sendMsgCount++;
  if (g_apiForce429) {
    outHttp = 429;
    outRa = 3;
    outResp = "{\"ok\":false,\"error_code\":429,\"parameters\":{\"retry_after\":3}}";
    return true;
  }
  outHttp = 200;
  outResp = "{\"ok\":true,\"result\":{\"message_id\":77}}";
  return true;
}

int main() {
  std::cout << "\n========================================================\n";
  std::cout << " R3.4 COMPLETE BUTTON MANIFEST & PIPELINE ACCEPTANCE\n";
  std::cout << "========================================================\n";

  const uint8_t masterKey[MSCB_KEY_LEN_BYTES] = {
      0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08,
      0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18,
      0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27, 0x28,
      0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x37, 0x38};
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

  const int64_t adminId = 5505296197LL;
  const int64_t rogueId = 9999999999LL;
  gwTelegram.setTestAllowlistOverride(&adminId, 1);

  // Add real hardware metrology & audit records so UI cards verify non-mock truth
  const uint8_t m2[6] = {0xAA, 0xBB, 0x01, 0x00, 0x00, 0x02};
  const uint8_t m3[6] = {0xAA, 0xBB, 0x01, 0x00, 0x00, 0x03};
  const uint8_t m4[6] = {0xAA, 0xBB, 0x01, 0x00, 0x00, 0x04};
  const uint8_t mPend[6] = {0xAA, 0xBB, 0x01, 0x00, 0x00, 0x09};
  uint16_t id2 = registerConfirmedPole(m2, "SubGW North", "Main Hwy", MSCB_GATEWAY_NODE_ID, 1);
  uint16_t id3 = registerConfirmedPole(m3, "Pole East", "Sector 1", id2, 2);
  uint16_t id4 = registerConfirmedPole(m4, "Pole \"West\"\\A", "Sector 2", MSCB_GATEWAY_NODE_ID, 3);
  gwRegistry.updateNodeTelemetry(id2, MSCB_GATEWAY_NODE_ID, 0, 1, 0x03, 0x03, 0x00, 231.5f, 4.2f, -64, 9, 1, 1);
  gwRegistry.updateNodeTelemetry(id3, id2, MSCB_GATEWAY_NODE_ID, 2, 0x01, 0x00, 0x00, 229.0f, 1.5f, -72, 7, 0, 1);

  PktRegisterRequestPayload pendReq;
  memset(&pendReq, 0, sizeof(pendReq));
  memcpy(pendReq.macAddress, mPend, 6);
  pendReq.nodeType = 1;
  pendReq.candidateParent1 = MSCB_GATEWAY_NODE_ID;
  pendReq.sessionToken = 0x81000099UL;
  pendReq.nonce = 99;
  cmdSecurity.computeRegisterRequestAuth(pendReq, pendReq.authTag);
  PktRegisterResponsePayload pendResp;
  gwRegistry.handleJoinRequest(pendReq, -75, 6, pendResp);

  gwAuditLog.record(GW_AUD_ERROR, GW_CAT_FAULT, id2, "OVERCURRENT", "Measured 34.1A");

  // ------------------------------------------------------------------
  // 1. Strict 6-Button Main Menu Check
  // ------------------------------------------------------------------
  {
    gwTelegram.clearLastSent();
    gwTelegram.showMainMenu(adminId);
    std::set<std::string> cbs;
    int cnt = countAndValidateInlineKb(gwTelegram.getLastSentKeyboardJson(), cbs);
    CHECK(cnt == 6 &&
              cbs.count("MENU:DASH") && cbs.count("MENU:POLES:0") &&
              cbs.count("MENU:SUBGW:0") && cbs.count("MENU:FDR:0") &&
              cbs.count("MENU:REG:0") && cbs.count("MENU:CONFIG"),
          "Main Menu renders exact 6 required buttons cleanly");
  }

  // ------------------------------------------------------------------
  // 2. Full Screen Navigation & <=6 Button Budget + JSON Escape Manifest
  // ------------------------------------------------------------------
  const char* screenCallbacks[] = {
      "MENU:MAIN",
      "MENU:DASH",
      "MENU:TOPO:0",
      "MENU:POLES:0",
      "P_SEL:2",
      "P_FDRS:2:0",
      "P_FDRS:2:1",
      "FDR_VIEW:2:1",
      "P_ALL_ON_CONFIRM:2",
      "P_ALL_OFF_CONFIRM:2",
      "MENU:SUBGW:0",
      "SUBGW_SEL:2",
      "SUBGW_CH:2:0",
      "SUBGW_CONF:2:1",
      "SUBTREE_CONF:2:1",
      "MENU:FDR:0",
      "MENU:ALLCTRL",
      "EMERG:CONF",
      "ALL:CONFIRM:1",
      "ALL:CONFIRM:0",
      "MENU:FGRP:0",
      "MENU:FGRP:1",
      "FDR_GRP_VIEW:1",
      "FDR_GRP_CONF:1:1",
      "MENU:VOLT:2",
      "VOLT_PREV:2",
      "VOLT_NEXT:2",
      "MENU:REG:0",
      "REG:DET:AABB01000009",
      "REG:WIZ:AABB01000009",
      "REG:REJ:AABB01000009", // skipped below to keep pending node intact for wizard test
      "MENU:PAR:0",
      "PAR_SEL:4:0",
      "MENU:SCHED:0",
      "SCHED:CHOOSE:0",
      "SCHED:P:2",
      "SCHED:FDRS:2:1",
      "SCHED:F:2:1",
      "MENU:TIMESYNC",
      "MENU:WIFI",
      "WIFI:CHANGE",
      "MENU:OTA",
      "OTA:CHECK",
      "OTA:TEST",
      "MENU:ALARMS",
      "MENU:CONFIG",
      "MENU:DEL:0",
      "DEL_PROMPT:4",
      "REM_PROMPT:4",
      "REV_PROMPT:4",
      "MENU:REVOKED",
      "P_EDIT:2"
  };

  bool allScreensOk = true;
  for (size_t i = 0; i < sizeof(screenCallbacks) / sizeof(screenCallbacks[0]); i++) {
    if (strcmp(screenCallbacks[i], "REG:REJ:AABB01000009") == 0) continue; // preserve pending node until later
    g_simulatedMillis += 2500UL;
    gwTelegram.clearLastSent();
    gwTelegram.handleCallback(adminId, screenCallbacks[i], adminId, false);
    const char* msg = gwTelegram.getLastSentMessageText();
    const char* kb = gwTelegram.getLastSentKeyboardJson();
    if (!msg || msg[0] == '\0' || strstr(msg, "Unrecognized") != nullptr) {
      std::cout << "    Screen CB failed message: " << screenCallbacks[i] << "\n";
      allScreensOk = false;
    }
    if (kb && kb[0] != '\0') {
      std::set<std::string> cbs;
      int n = countAndValidateInlineKb(kb, cbs);
      if (n < 1 || n > 6) {
        std::cout << "    Screen CB violated 1..6 btn budget (" << n << "): " << screenCallbacks[i] << "\n";
        allScreensOk = false;
      }
    }
  }
  CHECK(allScreensOk, "Every non-destructive inline screen callback renders valid text and <=6-btn JSON");
  CHECK(strstr(gwTelegram.getLastSentMessageText(), "EDIT POLE") != nullptr, "P_EDIT handler active");

  // Verify Alarms card shows real GwAuditLog entries
  gwTelegram.handleCallback(adminId, "MENU:ALARMS", adminId, false);
  CHECK(strstr(gwTelegram.getLastSentMessageText(), "OVERCURRENT") != nullptr,
        "Alarm Log renders real recorded GwAuditLog entries");

  // Verify Reply Keyboard normalization (both with FE0F variation selector & stripped variant)
  {
    const char* replyInputs[] = {
        "⚡ ALL FEEDERS ON", "🚨 ALL FEEDERS OFF",
        "💡 Poles Directory", "🌲 Sub-Gateways",
        "🔌 Feeder Control", "🌐 Feeder Circuits",
        "🗺️ Mesh Topology", "🗺 Mesh Topology",
        "⚡ 3-Phase Voltage", "📋 Registrations",
        "🌲 Change Parent", "⏰ Feeder Schedule",
        "🕒 Mesh Time Sync", "📊 Dashboard Status",
        "📶 Wi-Fi Settings", "📲 Firmware OTA",
        "🚨 Alarm Log", "⚙️ System Settings", "⚙ System Settings"
    };
    bool allReplyOk = true;
    for (size_t i = 0; i < sizeof(replyInputs) / sizeof(replyInputs[0]); i++) {
      gwTelegram.clearLastSent();
      gwTelegram.handleCommand(adminId, replyInputs[i], adminId, false);
      const char* m = gwTelegram.getLastSentMessageText();
      if (!m || m[0] == '\0' || strstr(m, "Unknown command") != nullptr) {
        std::cout << "    Reply KB failed: " << replyInputs[i] << "\n";
        allReplyOk = false;
      }
    }
    CHECK(allReplyOk, "All 17 persistent Reply Keyboard labels + emoji variants dispatch cleanly");
  }

  // ------------------------------------------------------------------
  // 3. Guarded Confirmations, Expiry, Unrecognized Callback & Debounce
  // ------------------------------------------------------------------
  {
    // Unknown callback explicitly rejected
    gwTelegram.clearLastSent();
    uint32_t unkBefore = gwTelegram.getDiagnostics().unknownCallbackCount;
    gwTelegram.handleCallback(adminId, "BOGUS:BUTTON:999", adminId, false);
    CHECK(gwTelegram.getDiagnostics().unknownCallbackCount == unkBefore + 1 &&
              strstr(gwTelegram.getLastSentMessageText(), "Unrecognized") != nullptr,
          "Unknown callback rejected explicitly with counter increment");

    // Unauthorized sender blocked
    gwTelegram.clearLastSent();
    uint32_t unauthBefore = gwTelegram.getDiagnostics().unauthorizedCallbackCount;
    gwTelegram.handleCallback(rogueId, "MENU:MAIN", rogueId, false);
    CHECK(gwTelegram.getDiagnostics().unauthorizedCallbackCount == unauthBefore + 1 &&
              strstr(gwTelegram.getLastSentMessageText(), "Access Denied") != nullptr,
          "Unauthorized user rejected on callback router");

    // Expire any confirmation cards armed during read-only screen exploration above
    g_simulatedMillis += GW_TG_CONFIRM_EXPIRY_MS + 5000UL;
    gwTelegram.handleCallback(adminId, "MENU:MAIN", adminId, false);
    // Cancel any open batch triggered prior
    g_simulatedMillis += 20000UL;
    gwCmdEngine.service();
    { GwCommandBatchSummary drB; gwCmdEngine.pollCompletedBatch(drB); }

    // Unconfirmed direct EXEC callbacks fail closed
    const char* unconfirmed[] = {
        "ALL:EXEC:1", "FDR_GRP_EXEC:2:1", "SUBGW_EXEC:2:1",
        "SUBTREE_EXEC:2:1", "EMERG:EXEC", "REM_CONFIRM:4", "DEL_CONFIRM:4"
    };
    bool allRefused = true;
    uint32_t txBefore = gwRadio.getPacketsTx();
    for (size_t i = 0; i < sizeof(unconfirmed) / sizeof(unconfirmed[0]); i++) {
      gwTelegram.clearLastSent();
      gwTelegram.handleCallback(adminId, unconfirmed[i], adminId, false);
      if (strstr(gwTelegram.getLastSentMessageText(), "Confirmation") == nullptr) {
        allRefused = false;
      }
    }
    CHECK(allRefused && gwRadio.getPacketsTx() == txBefore,
          "All 7 guarded execution callbacks fail closed when unconfirmed");

    // Confirmation token expiration (>120s GW_TG_CONFIRM_EXPIRY_MS)
    gwTelegram.handleCallback(adminId, "EMERG:CONF", adminId, false);
    g_simulatedMillis += GW_TG_CONFIRM_EXPIRY_MS + 1000UL;
    gwTelegram.clearLastSent();
    gwTelegram.handleCallback(adminId, "EMERG:EXEC", adminId, false);
    CHECK(strstr(gwTelegram.getLastSentMessageText(), "Confirmation Expired") != nullptr,
          "Expired confirmation token rejected cleanly");

    // Duplicate callback debounce within GW_TG_CB_DEBOUNCE_MS
    uint32_t txPreDup = gwRadio.getPacketsTx();
    gwTelegram.handleCallback(adminId, "F_SET:2:1:1", adminId, false);
    g_simulatedMillis += 200UL;
    gwTelegram.handleCallback(adminId, "F_SET:2:1:1", adminId, false);
    CHECK(gwRadio.getPacketsTx() == txPreDup + 1,
          "Duplicate rapid double-tap F_SET debounced inside GW_TG_CB_DEBOUNCE_MS");
  }

  // ------------------------------------------------------------------
  // 4. Async Mock HTTP Worker Pipeline + HTTP 429 Handling
  // ------------------------------------------------------------------
  {
    gwTelegram.resetNotificationQueue();
    gwTelegram.setMockApiTransport(mockApiHandler);
    gwTelegram.setMockWifiConnected(true);
    CHECK(gwTelegram.stepMockWorkerOnlineCheck() && gwTelegram.isOnline(),
          "Async worker verified online via mock getMe + deleteWebhook");

    const char* rawUpd =
        "{\"ok\":true,\"result\":[{\"update_id\":501,"
        "\"callback_query\":{\"id\":\"cq_501\",\"from\":{\"id\":5505296197},"
        "\"message\":{\"message_id\":10,\"chat\":{\"id\":5505296197,\"type\":\"private\"}},"
        "\"data\":\"MENU:DASH\"}}]}";
    g_ansCount = 0;
    g_sendMsgCount = 0;
    CHECK(gwTelegram.injectRawGetUpdatesJson(rawUpd, 200) && g_ansCount == 1,
          "Callback query answered IMMEDIATELY after RX queue insertion");
    gwTelegram.drainWorkerQueuesNow(g_simulatedMillis);
    gwTelegram.stepMockWorkerTx(8);
    CHECK(g_sendMsgCount >= 1 && strstr(g_lastApiBody.c_str(), "MSCB GATEWAY") != nullptr,
          "Full RX->Router->TX pipeline rendered Dashboard over HTTP API");

    // 429 Rate Limit sets rateLimitUntilMs
    g_apiForce429 = true;
    g_simulatedMillis += 10000UL;
    gwTelegram.enqueueNotification(TG_EVT_GENERAL_ALERT, "k429", "Test Alert", nullptr, id2, 100, "T429");
    gwTelegram.processNotificationQueue(g_simulatedMillis);
    gwTelegram.stepMockWorkerTx(8);
    gwTelegram.drainWorkerQueuesNow(g_simulatedMillis);
    CHECK(gwTelegram.getRateLimitUntilMs() > g_simulatedMillis &&
              gwTelegram.getDiagnostics().rateLimit429Count >= 1,
          "HTTP 429 backs off via rateLimitUntilMs without fake delivery");
    g_apiForce429 = false;
  }

  // ------------------------------------------------------------------
  // 5. Two-Step Detach, Restore & Permanent Revoke End-to-End via Telegram
  // ------------------------------------------------------------------
  {
    // Step A: Two-step Temporary Detach of Pole 4
    g_simulatedMillis += 5000UL;
    gwTelegram.handleCallback(adminId, "REM_PROMPT:4", adminId, false);
    gwTelegram.handleCallback(adminId, "REM_CONFIRM:4", adminId, false);
    CHECK(gwRegistry.findPoleById(id4) == nullptr &&
              !gwRegistry.isMacRevoked(m4) &&
              gwRegistry.findDetachedByMac(m4) != nullptr,
          "Two-step Telegram Detach removes active pole 4 cleanly without blacklisting");

    // Detached card confirms detach & Revocation List excludes temporary detach
    CHECK(strstr(gwTelegram.getLastSentMessageText(), "POLE TEMPORARILY DETACHED") != nullptr,
          "Detach card confirms temporary detach cleanly without blacklisting");

    PktRegisterRequestPayload rejoinDet;
    memset(&rejoinDet, 0, sizeof(rejoinDet));
    memcpy(rejoinDet.macAddress, m4, 6);
    rejoinDet.nodeType = 1;
    rejoinDet.candidateParent1 = MSCB_GATEWAY_NODE_ID;
    rejoinDet.sessionToken = 0x82000004UL;
    rejoinDet.nonce = 201;
    cmdSecurity.computeRegisterRequestAuth(rejoinDet, rejoinDet.authTag);
    PktRegisterResponsePayload rejoResp;
    CHECK(gwRegistry.handleJoinRequest(rejoinDet, -60, 10, rejoResp) == REG_RESP_PENDING_APPROVAL,
          "Detached pole can send fresh JOIN_REQ into pending approval queue");
    uint16_t reId4 = 0;
    gwRegistry.approvePending(m4, reId4, "Restored-4", "Sec 2", "ADMIN");
    gwRegistry.confirmPoleHandshake(reId4);

    // Step B: Two-step Permanent Revoke + Restore Flow
    char cbP[32], cbC[32];
    snprintf(cbP, sizeof(cbP), "REV_PROMPT:%u", (unsigned)reId4);
    snprintf(cbC, sizeof(cbC), "DEL_CONFIRM:%u", (unsigned)reId4);
    gwTelegram.handleCallback(adminId, cbP, adminId, false);
    gwTelegram.handleCallback(adminId, cbC, adminId, false);
    CHECK(gwRegistry.isMacRevoked(m4) && gwRegistry.findPoleById(reId4) == nullptr,
          "Two-step Telegram Revoke permanently blacklists MAC m4");
  }

  std::cout << "\n========================================================\n";
  std::cout << " R3.4 BUTTON MANIFEST SUITE: " << g_pass << " PASSED, " << g_fail << " FAILED\n";
  std::cout << "========================================================\n";
  return (g_fail == 0) ? 0 : 1;
}
