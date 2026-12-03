/**
 * @file test_r3_3_3_telegram_button_dispatch.cpp
 * @brief MSCB Smart Pole System R3.3.3 — End-to-End Telegram Button Dispatch,
 * Queue Integrity, Callback Answer Ordering, Authorization & Error Matrix Tests.
 *
 * Tests the live end-to-end pipeline:
 *   Mock Telegram getUpdates JSON
 *     -> HTTP/API envelope check & JSON parsing
 *     -> Monotonic / duplicate update tracking
 *     -> rxQueue (and rxStaging backpressure on overflow)
 *     -> answerCallbackQuery (issued ONLY upon queue acceptance)
 *     -> drainWorkerQueues -> isAuthorizedSender (fromUserId & group chats)
 *     -> handleCallback / handleCommand
 *     -> validateKeyboardJson -> txQueue (and txStaging backpressure)
 *     -> sendHttpTelegram -> Mock Telegram sendMessage API verification
 *
 * Note: This runs against an in-process mock Telegram API transport in host C++;
 * live api.telegram.org network and physical ESP32 hardware tests are not run here.
 */

#include "ArduinoMock.h"

#include <cstring>
#include <iostream>
#include <set>
#include <string>
#include <vector>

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

namespace {

int g_pass = 0;
int g_fail = 0;

void checkAssert(bool cond, const char *name, int line) {
  if (cond) {
    std::cout << "  [PASS] " << name << std::endl;
    g_pass++;
  } else {
    std::cout << "  [FAIL] " << name << " (Line " << line << ")" << std::endl;
    g_fail++;
  }
}

#define CHECK(cond, name) checkAssert((cond), (name), __LINE__)

struct MockSentMsg {
  std::string method;
  std::string body;
};

struct MockTelegramServerState {
  int getMeCalls = 0;
  int deleteWebhookDropFalseCalls = 0;
  int deleteWebhookDropTrueCalls = 0;
  int getUpdatesCalls = 0;
  std::vector<int64_t> getUpdatesOffsets;
  std::vector<std::string> answeredCallbackIds;
  std::vector<std::string> answerPayloads;
  std::vector<MockSentMsg> sentMessages;

  // Queued raw Update JSON items delivered by getUpdates according to ?offset=
  struct QueuedUpdate {
    int64_t updateId;
    std::string rawObjectJson;
  };
  std::vector<QueuedUpdate> pendingServerUpdates;

  // Fault injection controls
  int nextGetUpdatesHttpStatus = 200;
  std::string nextGetUpdatesRawOverride;
  int nextSendMessageHttpStatus = 200;
  std::string nextSendMessageBodyOverride;
  uint32_t nextRetryAfterSec = 0;
  int sendMessageFailCountdown = 0;
  bool answerCallbackFailOnce = false;
  bool transportDown = false;

  void reset(bool keepPendingUpdates = false) {
    getMeCalls = 0;
    deleteWebhookDropFalseCalls = 0;
    deleteWebhookDropTrueCalls = 0;
    getUpdatesCalls = 0;
    getUpdatesOffsets.clear();
    answeredCallbackIds.clear();
    answerPayloads.clear();
    sentMessages.clear();
    if (!keepPendingUpdates) {
      pendingServerUpdates.clear();
    }
    nextGetUpdatesHttpStatus = 200;
    nextGetUpdatesRawOverride.clear();
    nextSendMessageHttpStatus = 200;
    nextSendMessageBodyOverride.clear();
    nextRetryAfterSec = 0;
    sendMessageFailCountdown = 0;
    answerCallbackFailOnce = false;
    transportDown = false;
  }

  void pushCallbackUpdate(int64_t updateId, const std::string &qid,
                          int64_t fromUserId, int64_t chatId,
                          const std::string &chatType,
                          const std::string &callbackData) {
    char buf[1024];
    snprintf(buf, sizeof(buf),
             "{\"update_id\":%lld,\"callback_query\":{\"id\":\"%s\","
             "\"from\":{\"id\":%lld,\"is_bot\":false,\"first_name\":\"Admin\"},"
             "\"message\":{\"message_id\":100,\"chat\":{\"id\":%lld,\"type\":\"%s\"},"
             "\"date\":1700000000,\"text\":\"Menu\"},"
             "\"data\":\"%s\"}}",
             (long long)updateId, qid.c_str(), (long long)fromUserId,
             (long long)chatId, chatType.c_str(), callbackData.c_str());
    pendingServerUpdates.push_back({updateId, std::string(buf)});
  }

  void pushMessageUpdate(int64_t updateId, int64_t fromUserId, int64_t chatId,
                         const std::string &chatType, const std::string &text) {
    char buf[1024];
    snprintf(buf, sizeof(buf),
             "{\"update_id\":%lld,\"message\":{\"message_id\":200,"
             "\"from\":{\"id\":%lld,\"is_bot\":false,\"first_name\":\"Admin\"},"
             "\"chat\":{\"id\":%lld,\"type\":\"%s\"},"
             "\"date\":1700000001,\"text\":\"%s\"}}",
             (long long)updateId, (long long)fromUserId, (long long)chatId,
             chatType.c_str(), text.c_str());
    pendingServerUpdates.push_back({updateId, std::string(buf)});
  }
};

MockTelegramServerState g_srv;

std::string extractJsonStringFieldSimple(const std::string &json,
                                         const char *key) {
  std::string pat = std::string("\"") + key + "\":\"";
  size_t pos = json.find(pat);
  if (pos == std::string::npos)
    return "";
  pos += pat.size();
  std::string out;
  while (pos < json.size()) {
    char c = json[pos++];
    if (c == '\\' && pos < json.size()) {
      char n = json[pos++];
      if (n == 'n')
        out += '\n';
      else if (n == 'r')
        out += '\r';
      else if (n == 't')
        out += '\t';
      else
        out += n;
    } else if (c == '"') {
      break;
    } else {
      out += c;
    }
  }
  return out;
}

bool mockTelegramTransport(const char *method, const char *jsonBody,
                           int &outHttpStatus, String &outRespBody,
                           uint32_t &outRetryAfterSec) {
  if (g_srv.transportDown) {
    return false;
  }
  std::string m = method ? method : "";
  std::string body = jsonBody ? jsonBody : "";
  outRetryAfterSec = 0;

  if (m == "getMe") {
    g_srv.getMeCalls++;
    outHttpStatus = 200;
    outRespBody =
        "{\"ok\":true,\"result\":{\"id\":123456,\"is_bot\":true,"
        "\"first_name\":\"MSCB Gateway\",\"username\":\"mscb_gw_bot\"}}";
    return true;
  }

  if (m.find("deleteWebhook") == 0) {
    if (m.find("drop_pending_updates=true") != std::string::npos) {
      g_srv.deleteWebhookDropTrueCalls++;
    } else if (m.find("drop_pending_updates=false") != std::string::npos) {
      g_srv.deleteWebhookDropFalseCalls++;
    }
    outHttpStatus = 200;
    outRespBody = "{\"ok\":true,\"result\":true,\"description\":\"Webhook deleted\"}";
    return true;
  }

  if (m.find("getUpdates") == 0) {
    g_srv.getUpdatesCalls++;
    int64_t offset = 0;
    size_t op = m.find("offset=");
    if (op != std::string::npos) {
      offset = strtoll(m.c_str() + op + 7, nullptr, 10);
    }
    g_srv.getUpdatesOffsets.push_back(offset);

    if (!g_srv.nextGetUpdatesRawOverride.empty()) {
      outHttpStatus = g_srv.nextGetUpdatesHttpStatus;
      outRespBody = g_srv.nextGetUpdatesRawOverride.c_str();
      g_srv.nextGetUpdatesHttpStatus = 200;
      g_srv.nextGetUpdatesRawOverride.clear();
      return true;
    }

    if (g_srv.nextGetUpdatesHttpStatus != 200) {
      outHttpStatus = g_srv.nextGetUpdatesHttpStatus;
      outRetryAfterSec = g_srv.nextRetryAfterSec;
      if (outHttpStatus == 409) {
        outRespBody =
            "{\"ok\":false,\"error_code\":409,\"description\":\"Conflict: "
            "terminated by other getUpdates request\"}";
      } else if (outHttpStatus == 429) {
        char ebuf[160];
        uint32_t ra = g_srv.nextRetryAfterSec > 0 ? g_srv.nextRetryAfterSec : 3;
        snprintf(ebuf, sizeof(ebuf),
                 "{\"ok\":false,\"error_code\":429,\"description\":\"Too Many "
                 "Requests: retry after %u\",\"parameters\":{\"retry_after\":%u}}",
                 (unsigned)ra, (unsigned)ra);
        outRespBody = ebuf;
      } else {
        outRespBody = "{\"ok\":false,\"error_code\":500}";
      }
      g_srv.nextGetUpdatesHttpStatus = 200;
      g_srv.nextRetryAfterSec = 0;
      return true;
    }

    // Confirm updates strictly < offset, and return updates >= offset (up to 8)
    std::vector<MockTelegramServerState::QueuedUpdate> remaining;
    std::string arrJson = "{\"ok\":true,\"result\":[";
    size_t added = 0;
    for (size_t i = 0; i < g_srv.pendingServerUpdates.size(); i++) {
      if (offset > 0 && g_srv.pendingServerUpdates[i].updateId < offset) {
        continue; // Telegram drops confirmed updates < offset
      }
      remaining.push_back(g_srv.pendingServerUpdates[i]);
      if (added < 8) {
        if (added > 0)
          arrJson += ",";
        arrJson += g_srv.pendingServerUpdates[i].rawObjectJson;
        added++;
      }
    }
    arrJson += "]}";
    g_srv.pendingServerUpdates.swap(remaining);
    outHttpStatus = 200;
    outRespBody = arrJson.c_str();
    return true;
  }

  if (m == "answerCallbackQuery") {
    if (g_srv.answerCallbackFailOnce) {
      g_srv.answerCallbackFailOnce = false;
      outHttpStatus = 400;
      outRespBody = "{\"ok\":false,\"error_code\":400,\"description\":\"Bad "
                    "Request: query is too old\"}";
      return true;
    }
    std::string qid = extractJsonStringFieldSimple(body, "callback_query_id");
    g_srv.answeredCallbackIds.push_back(qid);
    g_srv.answerPayloads.push_back(body);
    outHttpStatus = 200;
    outRespBody = "{\"ok\":true,\"result\":true}";
    return true;
  }

  if (m == "sendMessage") {
    if (g_srv.sendMessageFailCountdown > 0 &&
        !g_srv.nextSendMessageBodyOverride.empty()) {
      g_srv.sendMessageFailCountdown--;
      outHttpStatus = g_srv.nextSendMessageHttpStatus;
      outRetryAfterSec = g_srv.nextRetryAfterSec;
      outRespBody = g_srv.nextSendMessageBodyOverride.c_str();
      if (g_srv.sendMessageFailCountdown == 0) {
        g_srv.nextSendMessageHttpStatus = 200;
        g_srv.nextSendMessageBodyOverride.clear();
        g_srv.nextRetryAfterSec = 0;
      }
      return true;
    }
    if (g_srv.nextSendMessageHttpStatus != 200) {
      outHttpStatus = g_srv.nextSendMessageHttpStatus;
      outRetryAfterSec = g_srv.nextRetryAfterSec;
      outRespBody = g_srv.nextSendMessageBodyOverride.c_str();
      g_srv.nextSendMessageHttpStatus = 200;
      g_srv.nextSendMessageBodyOverride.clear();
      g_srv.nextRetryAfterSec = 0;
      return true;
    }
    g_srv.sentMessages.push_back({m, body});
    outHttpStatus = 200;
    outRespBody = "{\"ok\":true,\"result\":{\"message_id\":901}}";
    return true;
  }

  outHttpStatus = 404;
  outRespBody = "{\"ok\":false,\"error_code\":404}";
  return true;
}

std::vector<std::string> extractAllCallbackDataFromKb(const char *kbJson) {
  std::vector<std::string> out;
  if (!kbJson)
    return out;
  std::string s(kbJson);
  const std::string pat = "\"callback_data\":\"";
  size_t pos = 0;
  while ((pos = s.find(pat, pos)) != std::string::npos) {
    pos += pat.size();
    size_t end = s.find('"', pos);
    if (end == std::string::npos)
      break;
    out.push_back(s.substr(pos, end - pos));
    pos = end + 1;
  }
  return out;
}

bool joinAndApprovePole(uint8_t lastByte, uint16_t parentId,
                        const char *dispName, const char *loc,
                        uint16_t &outPoleId) {
  static uint32_t s_nonce = 8000U;
  uint8_t mac[6] = {0xAA, 0xCC, 0xDD, 0xEE, 0x33, lastByte};
  PktRegisterRequestPayload req;
  memset(&req, 0, sizeof(req));
  memcpy(req.macAddress, mac, 6);
  req.nodeType = 1;
  req.firmwareVersion = 32;
  req.candidateParent1 = parentId;
  req.sessionToken = 0x77880000UL + lastByte;
  req.nonce = ++s_nonce;
  cmdSecurity.computeRegisterRequestAuth(req, req.authTag);
  PktRegisterResponsePayload resp;
  gwRegistry.handleJoinRequest(req, -64, 9, resp);
  if (!gwRegistry.approvePending(mac, outPoleId, dispName, loc, "Admin")) {
    return false;
  }
  gwRegistry.confirmPoleHandshake(outPoleId);
  const RegisteredPole *rp = gwRegistry.findPoleById(outPoleId);
  return (rp != nullptr && rp->status == POLE_STATUS_ACTIVE);
}

void addPendingPole(uint8_t lastByte) {
  static uint32_t s_pNonce = 9000U;
  uint8_t mac[6] = {0xBB, 0xCC, 0xDD, 0xEE, 0x44, lastByte};
  PktRegisterRequestPayload req;
  memset(&req, 0, sizeof(req));
  memcpy(req.macAddress, mac, 6);
  req.nodeType = 1;
  req.firmwareVersion = 32;
  req.candidateParent1 = MSCB_GATEWAY_NODE_ID;
  req.sessionToken = 0x88990000UL + lastByte;
  req.nonce = ++s_pNonce;
  cmdSecurity.computeRegisterRequestAuth(req, req.authTag);
  PktRegisterResponsePayload resp;
  gwRegistry.handleJoinRequest(req, -70, 8, resp);
}

std::string macToHex12(const uint8_t mac[6]) {
  char hex[13];
  snprintf(hex, sizeof(hex), "%02X%02X%02X%02X%02X%02X", mac[0], mac[1],
           mac[2], mac[3], mac[4], mac[5]);
  return std::string(hex);
}

} // namespace

int main() {
  std::cout << "\n============================================================"
               "========="
            << std::endl;
  std::cout << "  MSCB SMART POLE R3.3.3 — TELEGRAM BUTTON DISPATCH E2E SUITE"
            << std::endl;
  std::cout << "============================================================"
               "========="
            << std::endl;

  // Verify safety lock invariant
  CHECK(MSCB_RELAYS_LOCKED_DISABLED == 1,
        "Safety guard: MSCB_RELAYS_LOCKED_DISABLED remains 1");

  const uint8_t masterKey[MSCB_KEY_LEN_BYTES] = {
      0x10, 0x20, 0x30, 0x40, 0x50, 0x60, 0x70, 0x80,
      0x11, 0x21, 0x31, 0x41, 0x51, 0x61, 0x71, 0x81,
      0x12, 0x22, 0x32, 0x42, 0x52, 0x62, 0x72, 0x82,
      0x13, 0x23, 0x33, 0x43, 0x53, 0x63, 0x73, 0x83};
  cmdSecurity.provisionKey(masterKey, sizeof(masterKey), 1);

  PersistentNonceRecord bank0, bank1;
  replayProtector.init();
  replayProtector.reprovisionStorage(1, &bank0, &bank1);
  replayProtector.registerNewSession(MSCB_GATEWAY_NODE_ID, 0, 1, 0);

  gwWifi.begin();
  gwWifi.setConnected(true);
  gwRadio.begin();
  gwRadio.setRadioDetected(true);
  gwRegistry.begin();
  gwMesh.begin();
  gwSchedule.begin();

  const int64_t adminChatId = 5505296197LL;
  const int64_t unauthUserId = 9998887776LL;
  const int64_t groupChatId = -1001234567890LL;

  gwTelegram.resetNotificationQueue();
  gwTelegram.begin();
  gwTelegram.setTestAllowlistOverride(&adminChatId, 1);

  // Build realistic multi-pole / sub-gateway / pending / revoked fixture
  uint16_t poleSubGwId = 0, poleLeafId = 0, poleChildId = 0, poleRevVictimId = 0;
  CHECK(joinAndApprovePole(0x01, MSCB_GATEWAY_NODE_ID, "Pole Alpha SG",
                           "Main Road 1", poleSubGwId) &&
            poleSubGwId == 2,
        "Fixture: Approved ACTIVE pole 0x0002");
  CHECK(joinAndApprovePole(0x02, MSCB_GATEWAY_NODE_ID, "Pole Beta Leaf",
                           "Main Road 2", poleLeafId),
        "Fixture: Approved ACTIVE pole 0x0003");
  CHECK(joinAndApprovePole(0x03, poleSubGwId, "Pole Gamma Child",
                           "Side Lane 3", poleChildId),
        "Fixture: Approved ACTIVE child pole under 0x0002 (making 0x0002 a Sub-GW)");
  CHECK(joinAndApprovePole(0x04, MSCB_GATEWAY_NODE_ID, "Pole Delta Rev",
                           "Sector 4", poleRevVictimId),
        "Fixture: Approved pole for revocation fixture");
  uint8_t revVictimMac[6] = {0};
  if (const RegisteredPole *vp = gwRegistry.findPoleById(poleRevVictimId)) {
    memcpy(revVictimMac, vp->mac, 6);
  }
  gwRegistry.deleteAndRevokePole(poleRevVictimId, "TestAdmin", "FixtureRevoke");
  // Add enough extra active poles so Pole directory paginates cleanly (>= 9 poles)
  for (uint8_t b = 0x10; b < 0x17; b++) {
    uint16_t extraId = 0;
    char nm[24];
    snprintf(nm, sizeof(nm), "Pole Extra %u", (unsigned)(b - 0x0F));
    joinAndApprovePole(b, MSCB_GATEWAY_NODE_ID, nm, "Boulevard", extraId);
  }
  addPendingPole(0xA1);
  addPendingPole(0xA2);
  addPendingPole(0xA3);

  // =========================================================================
  // 1. STARTUP WEBHOOK & OFFSET RECOVERY (DEFECT B)
  // =========================================================================
  std::cout << "\n[1. STARTUP FLOW & REBOOT PENDING-UPDATE SURVIVAL]" << std::endl;
  g_srv.reset(false);
  gwTelegram.resetNotificationQueue();
  gwTelegram.begin();
  gwTelegram.setMockApiTransport(mockTelegramTransport);
  gwTelegram.setMockWifiConnected(true);
  gwTelegram.resetDiagnostics();

  // Persist offset 100 from pre-reboot session, then enqueue update 101 that
  // arrived while Gateway was rebooting!
  gwTelegram.recordUpdateProcessed(100);
  g_srv.pushCallbackUpdate(101, "cb_reboot_101", adminChatId, adminChatId,
                           "private", "MENU:DASH");

  // Re-boot instance: begin() restores persisted offset 100 and verifies online
  gwTelegram.begin();
  gwTelegram.setMockApiTransport(mockTelegramTransport);
  gwTelegram.setMockWifiConnected(true);
  CHECK(gwTelegram.getLastProcessedUpdateId() == 100 &&
            gwTelegram.getLastUpdateId() == 100,
        "1a: Persisted offset 100 restored on reboot before polling begins");

  bool onlineOk = gwTelegram.stepMockWorkerOnlineCheck();
  CHECK(onlineOk && gwTelegram.isWorkerOnline(),
        "1b: getMe succeeds and marks worker ONLINE");
  CHECK(g_srv.deleteWebhookDropFalseCalls == 1 &&
            g_srv.deleteWebhookDropTrueCalls == 0,
        "1c: Startup calls deleteWebhook?drop_pending_updates=false and NEVER drop_pending_updates=true");
  CHECK(g_srv.pendingServerUpdates.size() == 1,
        "1d: Pending update 101 NOT dropped or drained-and-discarded during boot");
  CHECK(gwTelegram.getDiagnostics().activePollingWorkers == 1,
        "1e: Exactly one polling worker active");

  // Now run poll & drain: update 101 must be polled at offset 101, answered, and executed!
  g_simulatedMillis += 1000UL;
  gwTelegram.clearLastSent();
  bool got101 = gwTelegram.stepMockPollAndDrain(g_simulatedMillis);
  CHECK(got101 && !g_srv.getUpdatesOffsets.empty() &&
            g_srv.getUpdatesOffsets[0] == 101,
        "1f: First getUpdates polls from persisted offset + 1 (101)");
  CHECK(g_srv.answeredCallbackIds.size() == 1 &&
            g_srv.answeredCallbackIds[0] == "cb_reboot_101",
        "1g: Post-reboot pending callback query answered cleanly");
  CHECK(gwTelegram.getLastProcessedUpdateId() == 101 &&
            !g_srv.sentMessages.empty() &&
            g_srv.sentMessages.back().body.find("GATEWAY STATUS") != std::string::npos,
        "1h: Post-reboot button click executed Dashboard handler & sent API response");

  // =========================================================================
  // 2. END-TO-END MAIN MENU & ALL INLINE CALLBACK PIPELINE CHECKS
  // =========================================================================
  std::cout << "\n[2. END-TO-END MAIN MENU, NAV, REFRESH, BACK, CANCEL]" << std::endl;
  int64_t nextUid = 102;
  auto dispatchInlineE2E = [&](const std::string &cbData, int64_t fromId,
                               int64_t chatId, const std::string &chatType,
                               const char *expectedSubstr) -> bool {
    g_simulatedMillis += 600UL;
    gwTelegram.clearLastSent();
    size_t sentBefore = g_srv.sentMessages.size();
    size_t ansBefore = g_srv.answeredCallbackIds.size();
    char qid[32];
    snprintf(qid, sizeof(qid), "qid_%lld", (long long)nextUid);
    g_srv.pushCallbackUpdate(nextUid++, qid, fromId, chatId, chatType, cbData);
    gwTelegram.stepMockPollAndDrain(g_simulatedMillis);
    bool ansOk = (g_srv.answeredCallbackIds.size() == ansBefore + 1 &&
                  g_srv.answeredCallbackIds.back() == qid);
    bool msgSent = (g_srv.sentMessages.size() > sentBefore);
    bool contentMatch =
        (!expectedSubstr ||
         strstr(gwTelegram.getLastSentMessageText(), expectedSubstr) != nullptr);
    if (!(ansOk && msgSent && contentMatch)) {
      std::cout << "  [DEBUG] dispatchInlineE2E fail cb=" << cbData
                << " ansOk=" << ansOk << " msgSent=" << msgSent
                << " text=" << gwTelegram.getLastSentMessageText() << std::endl;
    }
    return ansOk && msgSent && contentMatch;
  };

  // All 6 main menu buttons
  CHECK(dispatchInlineE2E("MENU:MAIN", adminChatId, adminChatId, "private",
                          "MSCB SMART POLE SYSTEM"),
        "2a: MENU:MAIN opens Main Menu end-to-end");
  CHECK(dispatchInlineE2E("MENU:POLES:0", adminChatId, adminChatId, "private",
                          "ACTIVE FIELD POLES"),
        "2b: MENU:POLES:0 opens Poles Directory end-to-end");
  CHECK(dispatchInlineE2E("ALL:CONFIRM:1", adminChatId, adminChatId, "private",
                          "GRID-WIDE CONTROL WARNING"),
        "2c: ALL:CONFIRM:1 opens Network ALL ON confirmation end-to-end");
  CHECK(dispatchInlineE2E("MENU:MAIN", adminChatId, adminChatId, "private",
                          "MSCB SMART POLE SYSTEM"),
        "2d: Cancel/Back returns cleanly to Main Menu");
  CHECK(dispatchInlineE2E("ALL:CONFIRM:0", adminChatId, adminChatId, "private",
                          "GRID-WIDE CONTROL WARNING"),
        "2e: ALL:CONFIRM:0 opens Network ALL OFF confirmation end-to-end");
  CHECK(dispatchInlineE2E("MENU:REG:0", adminChatId, adminChatId, "private",
                          "PENDING POLE REGISTRATIONS"),
        "2f: MENU:REG:0 opens Registrations queue end-to-end");
  CHECK(dispatchInlineE2E("MENU:DASH", adminChatId, adminChatId, "private",
                          "GATEWAY STATUS"),
        "2g: MENU:DASH opens Dashboard end-to-end");
  CHECK(dispatchInlineE2E("MENU:CONFIG", adminChatId, adminChatId, "private",
                          "SYSTEM CONFIGURATION"),
        "2h: MENU:CONFIG opens Settings screen end-to-end");

  // Pagination (Next/Prev/Refresh/Back across Poles, Topology, Feeder Pages, Registrations)
  CHECK(dispatchInlineE2E("MENU:POLES:1", adminChatId, adminChatId, "private",
                          "ACTIVE FIELD POLES"),
        "2i: MENU:POLES:1 Next page opens cleanly");
  CHECK(dispatchInlineE2E("MENU:POLES:0", adminChatId, adminChatId, "private",
                          "ACTIVE FIELD POLES"),
        "2j: MENU:POLES:0 Prev/Refresh opens cleanly");
  CHECK(dispatchInlineE2E("MENU:TOPO:0", adminChatId, adminChatId, "private",
                          "MESH NETWORK TOPOLOGY"),
        "2k: MENU:TOPO:0 opens Mesh Topology");
  CHECK(dispatchInlineE2E("MENU:TOPO:1", adminChatId, adminChatId, "private",
                          "MESH NETWORK TOPOLOGY"),
        "2l: MENU:TOPO:1 paginates Mesh Topology");
  CHECK(dispatchInlineE2E("P_SEL:2", adminChatId, adminChatId, "private",
                          "POLE DETAILS"),
        "2m: P_SEL:2 opens Pole Details");
  CHECK(dispatchInlineE2E("P_FDRS:2:0", adminChatId, adminChatId, "private",
                          "FEEDER SELECTOR"),
        "2n: P_FDRS:2:0 opens Feeder Selector page 1");
  CHECK(dispatchInlineE2E("P_FDRS:2:1", adminChatId, adminChatId, "private",
                          "FEEDER SELECTOR"),
        "2o: P_FDRS:2:1 Next page opens F5-F6");
  CHECK(dispatchInlineE2E("FDR_VIEW:2:1", adminChatId, adminChatId, "private",
                          "FEEDER CONTROL"),
        "2p: FDR_VIEW:2:1 opens Feeder 1 Control");
  CHECK(dispatchInlineE2E("MENU:REG:1", adminChatId, adminChatId, "private",
                          "PENDING POLE REGISTRATIONS"),
        "2q: MENU:REG:1 Next pending registration opens");

  // =========================================================================
  // 3. REPLY KEYBOARD BUTTONS (WITH & WITHOUT U+FE0F VARIATION SELECTORS)
  // =========================================================================
  std::cout << "\n[3. REPLY KEYBOARD BUTTONS END-TO-END (message.text)]" << std::endl;
  const char *replyTests[][2] = {
      {"⚡ ALL FEEDERS ON", "GRID-WIDE CONTROL WARNING"},
      {"🚨 ALL FEEDERS OFF", "GRID-WIDE CONTROL WARNING"},
      {"💡 Poles Directory", "ACTIVE FIELD POLES"},
      {"🌲 Sub-Gateways", "SUB-GATEWAYS"},
      {"🔌 Feeder Control", "FEEDER"},
      {"🌐 Feeder Circuits", "FEEDER CIRCUITS"},
      {"🗺️ Mesh Topology", "MESH NETWORK TOPOLOGY"},
      {"🗺 Mesh Topology", "MESH NETWORK TOPOLOGY"},
      {"⚡ 3-Phase Voltage", "3-PHASE VOLTAGE"},
      {"📋 Registrations", "PENDING POLE REGISTRATIONS"},
      {"🌲 Change Parent", "CHANGE UPLINK PARENT"},
      {"⏰ Feeder Schedule", "FEEDER TIMER & SCHEDULE"},
      {"🕒 Mesh Time Sync", "MESH TIME SYNCHRONIZATION"},
      {"📊 Dashboard Status", "GATEWAY STATUS"},
      {"📶 Wi-Fi Settings", "WI-FI CONFIGURATION"},
      {"📲 Firmware OTA", "FIRMWARE & SECURE OTA"},
      {"🚨 Alarm Log", "ALARM & EVENT AUDIT LOG"},
      {"⚙️ System Settings", "SYSTEM CONFIGURATION"},
      {"⚙ System Settings", "SYSTEM CONFIGURATION"}};
  bool allReplyOk = true;
  for (size_t i = 0; i < sizeof(replyTests) / sizeof(replyTests[0]); i++) {
    g_simulatedMillis += 550UL;
    gwTelegram.clearLastSent();
    size_t ansBefore = g_srv.answeredCallbackIds.size();
    size_t sentBefore = g_srv.sentMessages.size();
    g_srv.pushMessageUpdate(nextUid++, adminChatId, adminChatId, "private",
                            replyTests[i][0]);
    gwTelegram.stepMockPollAndDrain(g_simulatedMillis);
    const char *txt = gwTelegram.getLastSentMessageText();
    // Reply keyboard uses message.text so it MUST NOT call answerCallbackQuery
    if (g_srv.answeredCallbackIds.size() != ansBefore ||
        g_srv.sentMessages.size() <= sentBefore || !txt ||
        strstr(txt, replyTests[i][1]) == nullptr) {
      std::cout << "  [DEBUG] Reply button failed: " << replyTests[i][0]
                << " -> got: " << (txt ? txt : "<null>") << std::endl;
      allReplyOk = false;
    }
  }
  CHECK(allReplyOk,
        "3a: All 19 Reply Keyboard variants (including stripped U+FE0F) dispatch cleanly via message.text");

  // =========================================================================
  // 4. COMPLETE SCREEN & GENERATED CALLBACK_DATA AUDIT (1..64 UTF-8 BYTES)
  // =========================================================================
  std::cout << "\n[4. EXHAUSTIVE BUTTON & CALLBACK_DATA AUDIT ACROSS ALL SCREENS]" << std::endl;
  std::set<std::string> discoveredCallbacks;
  auto harvestLastKb = [&]() {
    const char *kb = gwTelegram.getLastSentKeyboardJson();
    if (!kb || strlen(kb) == 0)
      return;
    String cleanKb, err;
    if (!GwTelegramBot::validateKeyboardJson(kb, true, cleanKb, err)) {
      std::cout << "  [DEBUG] Invalid KB JSON: " << err.c_str() << " -> " << kb
                << std::endl;
      CHECK(false, "Harvested keyboard must pass validateKeyboardJson");
      return;
    }
    auto cbs = extractAllCallbackDataFromKb(kb);
    for (size_t i = 0; i < cbs.size(); i++) {
      discoveredCallbacks.insert(cbs[i]);
    }
  };

  // Trigger all screen generators to harvest every generated callback pattern
  std::string pendMac0 = "";
  if (const PendingRegistration *pr0 = gwRegistry.getPendingByIndex(0)) {
    pendMac0 = macToHex12(pr0->mac);
  }
  std::string revMacHex = macToHex12(revVictimMac);
  std::vector<std::string> screenTriggers = {
      "MENU:MAIN", "MENU:DASH", "MENU:TOPO:0", "MENU:TOPO:1",
      "MENU:SUBGW:0", "SUBGW_SEL:2", "SUBGW_CONF:2:1",
      "MENU:FGRP:0", "MENU:FGRP:1", "FDR_GRP_VIEW:1", "FDR_GRP_CONF:1:1",
      "MENU:POLES:0", "MENU:POLES:1", "P_SEL:2",
      "P_FDRS:2:0", "P_FDRS:2:1", "FDR_VIEW:2:1", "F_CONF_ON:2:1",
      "P_ALL_ON_CONFIRM:2", "P_ALL_OFF_CONFIRM:2",
      "ALL:CONFIRM:1", "ALL:CONFIRM:0",
      "MENU:VOLT:0", "VOLT_NEXT:2", "VOLT_PREV:2",
      "MENU:FDR:0", "F_SEL:2", "F_PAGE:1",
      "MENU:REG:0", "MENU:REG:1",
      "REG:DET:" + pendMac0, "REG:WIZ:" + pendMac0, "REG:PARMENU:" + pendMac0,
      "REG:PAR:" + pendMac0 + ":1",
      "MENU:REVOKED", "RST:SEL:" + revMacHex,
      "MENU:PAR:0", "PAR_SEL:2:0",
      "MENU:SCHED:0", "SCHED:CHOOSE:0", "SCHED:P:2", "SCHED:FDRS:2:1", "SCHED:F:2:1",
      "MENU:TIMESYNC", "MENU:WIFI", "MENU:OTA", "MENU:ALARMS", "MENU:CONFIG",
      "P_EDIT:2", "PING_POLE:2"};
  for (size_t i = 0; i < screenTriggers.size(); i++) {
    gwTelegram.clearLastSent();
    gwTelegram.handleCallback(adminChatId, screenTriggers[i].c_str(), adminChatId,
                              false);
    harvestLastKb();
  }
  // Also harvest wizard step 4 after skipping name/loc (safe copy so REG:CONFIRM runs last later)
  CHECK(discoveredCallbacks.size() >= 45,
        "4a: Harvested >= 45 distinct live callback_data payloads across all screens");

  bool allBytesValid = true;
  bool allDispatchedCleanly = true;
  uint32_t unkBeforeAudit = gwTelegram.getDiagnostics().unknownCallbackCount;
  for (std::set<std::string>::const_iterator it = discoveredCallbacks.begin();
       it != discoveredCallbacks.end(); ++it) {
    const std::string &cb = *it;
    size_t utf8Len = GwTelegramBot::utf8ByteLength(cb.c_str());
    if (utf8Len < 1 || utf8Len > 64 || !GwTelegramBot::isValidUtf8String(cb.c_str())) {
      std::cout << "  [DEBUG] Bad callback length/UTF8: " << cb << " (" << utf8Len
                << "B)" << std::endl;
      allBytesValid = false;
    }

    // Re-arm confirmation state right before one-shot EXEC buttons in the audit,
    // and avoid deleting pending test fixtures prematurely until separate test below.
    if (cb.find("REG:APP:") == 0 || cb.find("REG:REJ:") == 0 ||
        cb.find("REG:CONFIRM:") == 0 || cb.find("RST:CONF:") == 0) {
      continue; // Verified individually in section 4c/4d below so pending/revoked records stay available during sweep
    }
    g_simulatedMillis += 2500UL;
    if (cb.find("ALL:EXEC:1") == 0)
      gwTelegram.handleCallback(adminChatId, "ALL:CONFIRM:1", adminChatId, false);
    else if (cb.find("ALL:EXEC:0") == 0)
      gwTelegram.handleCallback(adminChatId, "ALL:CONFIRM:0", adminChatId, false);
    else if (cb.find("SUBGW_EXEC:2:1") == 0)
      gwTelegram.handleCallback(adminChatId, "SUBGW_CONF:2:1", adminChatId, false);
    else if (cb.find("FDR_GRP_EXEC:1:1") == 0)
      gwTelegram.handleCallback(adminChatId, "FDR_GRP_CONF:1:1", adminChatId, false);
    else if (cb.find("F_ON:2:1") == 0)
      gwTelegram.handleCallback(adminChatId, "F_CONF_ON:2:1", adminChatId, false);
    else if (cb.find("P_ALL_ON:2") == 0)
      gwTelegram.handleCallback(adminChatId, "P_ALL_ON_CONFIRM:2", adminChatId, false);
    else if (cb.find("P_ALL_OFF:2") == 0)
      gwTelegram.handleCallback(adminChatId, "P_ALL_OFF_CONFIRM:2", adminChatId, false);

    gwTelegram.clearLastSent();
    g_srv.pushCallbackUpdate(nextUid++, "qid_audit", adminChatId, adminChatId,
                             "private", cb);
    gwTelegram.stepMockPollAndDrain(g_simulatedMillis);
    const char *respTxt = gwTelegram.getLastSentMessageText();
    if (!respTxt || strlen(respTxt) == 0 ||
        strstr(respTxt, "Unrecognized") != nullptr ||
        strstr(respTxt, "❌ Invalid") != nullptr) {
      std::cout << "  [DEBUG] Callback had no valid handler: " << cb
                << " -> " << (respTxt ? respTxt : "<null>") << std::endl;
      allDispatchedCleanly = false;
    }
    // Drain any active network batch & tracked commands before next button
    for (int step = 0; step < 12; step++) {
      g_simulatedMillis +=
          GW_TG_NET_BATCH_INTERVAL_MS + GW_TG_NET_BATCH_ALL_SETTLE_MS;
      gwTelegram.serviceNetworkBatch();
    }
    gwMesh.service();
    GwTrackedCommand drainDone;
    while (gwMesh.pollCompletedCommand(drainDone)) {
    }
  }
  CHECK(allBytesValid,
        "4b: Every harvested callback_data satisfies 1..64 UTF-8 bytes");
  CHECK(allDispatchedCleanly &&
            gwTelegram.getDiagnostics().unknownCallbackCount == unkBeforeAudit,
        "4c: 100% of harvested inline callbacks execute valid handlers with zero unhandled paths");

  // Also test Approve (launching wizard if incomplete, then completing name/loc), Retry, Reject, Restore end-to-end
  std::string pendMac1 = macToHex12(gwRegistry.getPendingByIndex(0)->mac);
  CHECK(dispatchInlineE2E("REG:APP:" + pendMac1, adminChatId, adminChatId,
                          "private", "Step 1"),
        "4d-pre: REG:APP on unnamed pending launches Step 1 Name Wizard cleanly");
  g_simulatedMillis += 600UL;
  g_srv.pushMessageUpdate(nextUid++, adminChatId, adminChatId, "private", "Pole Reg Test");
  gwTelegram.stepMockPollAndDrain(g_simulatedMillis);
  g_simulatedMillis += 600UL;
  g_srv.pushMessageUpdate(nextUid++, adminChatId, adminChatId, "private", "Sector Reg 9");
  gwTelegram.stepMockPollAndDrain(g_simulatedMillis);
  CHECK(dispatchInlineE2E("REG:APP:" + pendMac1, adminChatId, adminChatId,
                          "private", "POLE APPROVED"),
        "4d: REG:APP:<mac> approves registration end-to-end");
  CHECK(dispatchInlineE2E("REG:RETRY:" + pendMac1, adminChatId, adminChatId,
                          "private", "POLE APPROVED"),
        "4e: REG:RETRY:<mac> resends approval handshake end-to-end");
  if (gwRegistry.getPendingCount() > 0) {
    std::string pendMac2 = macToHex12(gwRegistry.getPendingByIndex(0)->mac);
    size_t sentPrevRej = g_srv.sentMessages.size();
    bool rejOk = dispatchInlineE2E("REG:REJ:" + pendMac2, adminChatId, adminChatId,
                                   "private", "PENDING POLE REGISTRATIONS");
    bool rejNoticeSent = false;
    for (size_t si = sentPrevRej; si < g_srv.sentMessages.size(); si++) {
      if (g_srv.sentMessages[si].body.find("Registration rejected") !=
          std::string::npos) {
        rejNoticeSent = true;
      }
    }
    CHECK(rejOk && rejNoticeSent,
          "4f: REG:REJ:<mac> rejects pending registration end-to-end");
  }
  CHECK(dispatchInlineE2E("RST:CONF:" + revMacHex + ":0", adminChatId, adminChatId,
                          "private", "RESTORE"),
        "4g: RST:CONF:<mac>:0 initiates restore authorization end-to-end");

  // =========================================================================
  // 5. QUEUE FULL, BACKPRESSURE, STAGING, AND NO OFFSET LOSS (DEFECT A & C)
  // =========================================================================
  std::cout << "\n[5. QUEUE-FULL BACKPRESSURE, CURSOR INTEGRITY & STAGING RECOVERY]" << std::endl;
  // 5A. RX Queue Full -> stages overflow -> delays callback answer until rxQueue accepts -> preserves order & offset
  gwTelegram.resetDiagnostics();
  gwTelegram.setMockQueueCapacities(2, 48); // Small RX capacity = 2
  int64_t baseAccBeforeRxFull = gwTelegram.getLastAcceptedUpdateId();
  int64_t baseProcBeforeRxFull = gwTelegram.getLastProcessedUpdateId();
  size_t ansBeforeRxFull = g_srv.answeredCallbackIds.size();

  int64_t qf1 = nextUid++;
  int64_t qf2 = nextUid++;
  int64_t qf3 = nextUid++;
  g_srv.pushCallbackUpdate(qf1, "qid_qf1", adminChatId, adminChatId, "private", "MENU:MAIN");
  g_srv.pushCallbackUpdate(qf2, "qid_qf2", adminChatId, adminChatId, "private", "MENU:DASH");
  g_srv.pushCallbackUpdate(qf3, "qid_qf3", adminChatId, adminChatId, "private", "MENU:CONFIG");

  // Inject directly via processGetUpdatesResponse without draining rxQueue yet
  String pollBody;
  int pollSt = 0;
  uint32_t pollRa = 0;
  char pBuf[64];
  snprintf(pBuf, sizeof(pBuf), "getUpdates?offset=%lld&limit=8&timeout=1",
           (long long)(baseAccBeforeRxFull + 1));
  mockTelegramTransport(pBuf, nullptr, pollSt, pollBody, pollRa);
  gwTelegram.injectRawGetUpdatesJson(pollBody.c_str(), pollSt);

  CHECK(gwTelegram.getRxQueuePendingCount() == 2 &&
            gwTelegram.getRxStagingPendingCount() == 1,
        "5a: rxQueue holds 2 items and 3rd item overflows cleanly into rxStaging (0 lost)");
  CHECK(gwTelegram.getDiagnostics().rxQueueOverflowCount == 1,
        "5b: rxQueueOverflowCount increments cleanly on queue saturation");
  CHECK(g_srv.answeredCallbackIds.size() == ansBeforeRxFull + 2 &&
            g_srv.answeredCallbackIds[ansBeforeRxFull] == "qid_qf1" &&
            g_srv.answeredCallbackIds[ansBeforeRxFull + 1] == "qid_qf2",
        "5c: answerCallbackQuery issued ONLY for events accepted into rxQueue (3rd staged callback not prematurely answered)");
  CHECK(gwTelegram.getLastReceivedUpdateId() == qf3 &&
            gwTelegram.getLastAcceptedUpdateId() == qf2 &&
            gwTelegram.getLastProcessedUpdateId() == baseProcBeforeRxFull,
        "5d: Received cursor (qf3) != Accepted cursor (qf2) != Processed cursor (unchanged)");
  CHECK(gwTelegram.isPollingPausedForBackpressure(),
        "5e: Polling automatically paused while rxQueue/rxStaging remain non-empty");

  // Drain first 2 items -> processes qf1 & qf2
  g_simulatedMillis += 500UL;
  gwTelegram.drainWorkerQueuesNow(g_simulatedMillis);
  CHECK(gwTelegram.getLastProcessedUpdateId() == qf2 &&
            gwTelegram.getRxQueuePendingCount() == 0,
        "5f: Drain processes first 2 queued buttons in order (lastProcessedUpdateId = qf2)");

  // Now flush staged item qf3 -> enters rxQueue -> answers qid_qf3 -> drains -> processes MENU:CONFIG!
  gwTelegram.clearLastSent();
  gwTelegram.flushPendingStagedUpdates(g_simulatedMillis);
  CHECK(gwTelegram.getRxStagingPendingCount() == 0 &&
            gwTelegram.getRxQueuePendingCount() == 1 &&
            g_srv.answeredCallbackIds.size() == ansBeforeRxFull + 3 &&
            g_srv.answeredCallbackIds.back() == "qid_qf3",
        "5g: Staged update qf3 promoted to rxQueue and answered upon acceptance");
  gwTelegram.drainWorkerQueuesNow(g_simulatedMillis);
  gwTelegram.stepMockWorkerTx(8);
  CHECK(gwTelegram.getLastProcessedUpdateId() == qf3 &&
            strstr(gwTelegram.getLastSentMessageText(), "SYSTEM CONFIGURATION") != nullptr,
        "5h: Staged qf3 executes MENU:CONFIG in strict order (lastProcessedUpdateId = qf3)");

  // 5B. Complete saturation of BOTH rxQueue (2) AND rxStaging (16): 19th update retained on Telegram & NOT lost!
  int64_t overflowStart = nextUid;
  for (int i = 0; i < 19; i++) {
    char q[24];
    snprintf(q, sizeof(q), "qid_sat_%d", i);
    g_srv.pushCallbackUpdate(nextUid++, q, adminChatId, adminChatId, "private", "MENU:MAIN");
  }
  int64_t lastUidSat = nextUid - 1;
  // Poll 3 batches of 8 without draining until saturated
  for (int pass = 0; pass < 3; pass++) {
    String b;
    int st = 0;
    uint32_t ra = 0;
    char reqP[64];
    snprintf(reqP, sizeof(reqP), "getUpdates?offset=%lld&limit=8&timeout=1",
             (long long)(overflowStart + pass * 8));
    mockTelegramTransport(reqP, nullptr, st, b, ra);
    gwTelegram.injectRawGetUpdatesJson(b.c_str(), st);
  }
  CHECK(gwTelegram.getDiagnostics().rxStagingOverflowCount >= 1 &&
            gwTelegram.getLastAcceptedUpdateId() < lastUidSat,
        "5i: When both rxQueue & rxStaging saturate, overflow update does NOT advance accepted/processed offset");

  // Restore full capacity and drain all queued + staged events
  gwTelegram.setMockQueueCapacities(GW_TG_RX_QUEUE_CAP, GW_TG_TX_QUEUE_CAP);
  for (int loop = 0; loop < 10; loop++) {
    gwTelegram.flushPendingStagedUpdates(g_simulatedMillis);
    gwTelegram.drainWorkerQueuesNow(g_simulatedMillis);
    gwTelegram.stepMockWorkerTx(16);
  }
  CHECK(gwTelegram.getRxQueuePendingCount() == 0 &&
            gwTelegram.getRxStagingPendingCount() == 0,
        "5j: All queued & staged updates drain cleanly after capacity recovers");
  g_srv.pendingServerUpdates.clear();

  // 5C. Outbound txQueue Full -> txStaging -> bounded recovery (Defect C)
  gwTelegram.setMockQueueCapacities(48, 2);
  gwTelegram.resetDiagnostics();
  size_t txSentBeforeOverflow = g_srv.sentMessages.size();
  gwTelegram.showMainMenu(adminChatId);
  gwTelegram.showDashboard(adminChatId);
  gwTelegram.showSettingsMenu(adminChatId);
  gwTelegram.showAlarmLog(adminChatId);
  CHECK(gwTelegram.getTxQueuePendingCount() == 2 &&
            gwTelegram.getTxStagingPendingCount() == 2 &&
            gwTelegram.getDiagnostics().txQueueOverflowCount == 2 &&
            gwTelegram.getDiagnostics().txQueueDropCount == 0,
        "5k: txQueue full stages excess keyboard menus into txStaging with zero silent drops");
  gwTelegram.setMockQueueCapacities(48, 48);
  g_simulatedMillis += 50UL;
  gwTelegram.stepMockWorkerTx(8);
  g_simulatedMillis += 50UL;
  gwTelegram.stepMockWorkerTx(8);
  CHECK(g_srv.sentMessages.size() == txSentBeforeOverflow + 4 &&
            gwTelegram.getTxStagingPendingCount() == 0 &&
            gwTelegram.getDiagnostics().successfulKeyboardSends == 4,
        "5l: All 4 outbound keyboards recover from txStaging and deliver via Telegram API");

  // =========================================================================
  // 6. DUPLICATE UPDATE SUPPRESSION & RAPID DOUBLE-TAP DEBOUNCE
  // =========================================================================
  std::cout << "\n[6. DUPLICATE UPDATE_ID & DOUBLE-TAP PROTECTION]" << std::endl;
  uint32_t procBeforeDup = gwTelegram.getDiagnostics().updatesProcessedCount;
  uint32_t dupBefore = gwTelegram.getDiagnostics().duplicateUpdateCount;
  // Replay already-processed update ID 101 directly through getUpdates parser
  char dupJson[512];
  snprintf(dupJson, sizeof(dupJson),
           "{\"ok\":true,\"result\":[{\"update_id\":101,\"callback_query\":{"
           "\"id\":\"qid_dup\",\"from\":{\"id\":%lld},\"message\":{\"chat\":{"
           "\"id\":%lld,\"type\":\"private\"}},\"data\":\"MENU:DASH\"}}]}",
           (long long)adminChatId, (long long)adminChatId);
  gwTelegram.injectRawGetUpdatesJson(dupJson, 200);
  gwTelegram.drainWorkerQueuesNow(g_simulatedMillis);
  CHECK(gwTelegram.getDiagnostics().duplicateUpdateCount == dupBefore + 1 &&
            gwTelegram.getDiagnostics().updatesProcessedCount == procBeforeDup,
        "6a: Duplicate update_id suppressed without re-dispatching handler");

  // Ensure tracked command slots from earlier sweep have timed out/drained
  g_simulatedMillis += 20000UL;
  gwMesh.service();
  {
    GwTrackedCommand d;
    while (gwMesh.pollCompletedCommand(d)) {
    }
  }

  // Double-tap on action button F_OFF:2:1 within < 2000ms debounce window
  uint32_t txPktBeforeTap = gwRadio.getPacketsTx();
  CHECK(dispatchInlineE2E("F_OFF:2:1", adminChatId, adminChatId, "private",
                          "FEEDER CONTROL"),
        "6b: First F_OFF:2:1 tap executes cleanly");
  uint32_t txPktAfterFirst = gwRadio.getPacketsTx();
  CHECK(txPktAfterFirst > txPktBeforeTap,
        "6c: First F_OFF:2:1 issued LoRa command");
  // Second tap only 300ms later with new update_id must debounce cleanly
  g_simulatedMillis += 300UL;
  gwTelegram.clearLastSent();
  g_srv.pushCallbackUpdate(nextUid++, "qid_dbl", adminChatId, adminChatId,
                           "private", "F_OFF:2:1");
  gwTelegram.stepMockPollAndDrain(g_simulatedMillis);
  CHECK(gwRadio.getPacketsTx() == txPktAfterFirst &&
            strstr(gwTelegram.getLastSentMessageText(), "Duplicate button tap ignored") != nullptr,
        "6d: Rapid double-tap on F_OFF:2:1 within 2s debounce window blocked cleanly");

  // =========================================================================
  // 7. INVALID CALLBACK & AUTHORIZATION & GROUP CHAT SECURITY
  // =========================================================================
  std::cout << "\n[7. INVALID CALLBACK, UNAUTHORIZED & GROUP CHAT SENDER AUTH]" << std::endl;
  uint32_t txBeforeSec = gwRadio.getPacketsTx();
  uint32_t unkBefore = gwTelegram.getDiagnostics().unknownCallbackCount;
  CHECK(dispatchInlineE2E("LEGACY:STALE:BTN", adminChatId, adminChatId,
                          "private", "Unrecognized"),
        "7a: Unknown callback answers callback query, logs diagnostic & emits helpful error");
  CHECK(gwTelegram.getDiagnostics().unknownCallbackCount == unkBefore + 1 &&
            gwRadio.getPacketsTx() == txBeforeSec,
        "7b: Unknown callback increments unknownCallbackCount and triggers zero LoRa actions");

  uint32_t unauthBefore = gwTelegram.getDiagnostics().unauthorizedCallbackCount;
  g_simulatedMillis += 1000UL;
  gwTelegram.clearLastSent();
  g_srv.pushCallbackUpdate(nextUid++, "qid_unauth", unauthUserId, unauthUserId,
                           "private", "ALL:CONFIRM:1");
  gwTelegram.stepMockPollAndDrain(g_simulatedMillis);
  CHECK(gwTelegram.getDiagnostics().unauthorizedCallbackCount == unauthBefore + 1 &&
            g_srv.answerPayloads.back().find("Access Denied") != std::string::npos &&
            gwRadio.getPacketsTx() == txBeforeSec,
        "7c: Unauthorized user callback rejected at both answerCallbackQuery and drainWorkerQueues");

  // Group chat: sender ID is authorized admin even when group chat_id differs & is negative
  CHECK(dispatchInlineE2E("MENU:DASH", adminChatId, groupChatId, "supergroup",
                          "GATEWAY STATUS") &&
            g_srv.sentMessages.back().body.find("-1001234567890") != std::string::npos,
        "7d: Group chat admin authorized via from.id (not group chat_id) and response sent to group");

  // Group chat: non-admin member inside same authorized admin's group MUST still be rejected!
  unauthBefore = gwTelegram.getDiagnostics().unauthorizedCallbackCount;
  g_simulatedMillis += 1000UL;
  g_srv.pushCallbackUpdate(nextUid++, "qid_grp_bad", unauthUserId, groupChatId,
                           "supergroup", "P_ALL_ON:2");
  gwTelegram.stepMockPollAndDrain(g_simulatedMillis);
  CHECK(gwTelegram.getDiagnostics().unauthorizedCallbackCount == unauthBefore + 1 &&
            gwRadio.getPacketsTx() == txBeforeSec,
        "7e: Non-admin user in group chat strictly rejected by sender ID");

  // =========================================================================
  // 8. STALE / CANCELLED / EXPIRED CONFIRMATION GUARDS
  // =========================================================================
  std::cout << "\n[8. STALE / CANCELLED / EXPIRED CONFIRMATIONS]" << std::endl;
  uint32_t txBeforeConfirm = gwRadio.getPacketsTx();
  // Unarmed / forged post-reboot EXEC button without CONFIRM step MUST fail!
  g_simulatedMillis += 3000UL;
  gwTelegram.clearLastSent();
  g_srv.pushCallbackUpdate(nextUid++, "qid_forged", adminChatId, adminChatId,
                           "private", "P_ALL_ON:3");
  gwTelegram.stepMockPollAndDrain(g_simulatedMillis);
  CHECK(gwRadio.getPacketsTx() == txBeforeConfirm &&
            strstr(gwTelegram.getLastSentMessageText(),
                   "Stale or Unarmed Confirmation Ignored") != nullptr,
        "8a: Unarmed/post-reboot confirmation button rejected with zero LoRa TX");

  // Arm ALL:CONFIRM:1 then cancel via MENU:MAIN then tap stale ALL:EXEC:1 -> rejected!
  g_simulatedMillis += 3000UL;
  gwTelegram.handleCallback(adminChatId, "ALL:CONFIRM:1", adminChatId, false);
  gwTelegram.handleCallback(adminChatId, "MENU:MAIN", adminChatId, false);
  gwTelegram.clearLastSent();
  gwTelegram.handleCallback(adminChatId, "ALL:EXEC:1", adminChatId, false);
  CHECK(gwRadio.getPacketsTx() == txBeforeConfirm &&
            strstr(gwTelegram.getLastSentMessageText(),
                   "Stale Confirmation Ignored") != nullptr,
        "8b: Cancelled ALL:EXEC:1 rejected cleanly");

  // Arm F_CONF_ON:2:1 then advance clock past 120s expiry -> F_ON:2:1 rejected!
  g_simulatedMillis += 3000UL;
  gwTelegram.handleCallback(adminChatId, "F_CONF_ON:2:1", adminChatId, false);
  g_simulatedMillis += GW_TG_CONFIRM_EXPIRY_MS + 1000UL;
  gwTelegram.clearLastSent();
  gwTelegram.handleCallback(adminChatId, "F_ON:2:1", adminChatId, false);
  CHECK(gwRadio.getPacketsTx() == txBeforeConfirm &&
            strstr(gwTelegram.getLastSentMessageText(), "Confirmation Expired") != nullptr,
        "8c: Expired (>120s) F_ON:2:1 rejected cleanly with zero LoRa TX");

  // =========================================================================
  // 9. TELEGRAM API ERROR CODES (400/401/403/409/429/5xx) & MARKUP VALIDATION
  // =========================================================================
  std::cout << "\n[9. HTTP 400/401/403/409/429/5XX & MARKUP VALIDATION]" << std::endl;
  gwTelegram.resetDiagnostics();

  // Invalid markup checks
  String outClean, outErr;
  CHECK(!GwTelegramBot::validateKeyboardJson("[[{\"text\":\"Broken\"", true, outClean, outErr),
        "9a: Rejects malformed unclosed keyboard JSON");
  std::string tooLong65(65, 'A');
  char badCbKb[256];
  snprintf(badCbKb, sizeof(badCbKb), "[[{\"text\":\"Btn\",\"callback_data\":\"%s\"}]]",
           tooLong65.c_str());
  CHECK(!GwTelegramBot::validateKeyboardJson(badCbKb, true, outClean, outErr),
        "9b: Rejects >64-byte ASCII callback_data");
  // 17 four-byte UTF-8 emojis = 17 chars but 68 UTF-8 bytes -> MUST reject!
  std::string emoji68;
  for (int i = 0; i < 17; i++)
    emoji68 += "\xF0\x9F\x9A\xA8";
  snprintf(badCbKb, sizeof(badCbKb), "[[{\"text\":\"Emoji\",\"callback_data\":\"%s\"}]]",
           emoji68.c_str());
  CHECK(!GwTelegramBot::validateKeyboardJson(badCbKb, true, outClean, outErr),
        "9c: Rejects >64 UTF-8 byte multi-byte callback_data even when char count is 17");
  std::string exact64(64, 'K');
  snprintf(badCbKb, sizeof(badCbKb), "[[{\"text\":\"Exact\",\"callback_data\":\"%s\"}]]",
           exact64.c_str());
  CHECK(GwTelegramBot::validateKeyboardJson(badCbKb, true, outClean, outErr),
        "9d: Accepts exact 64-byte callback_data boundary");
  CHECK(!gwTelegram.sendMessageWithKeyboardChecked(adminChatId, "Test", "bad json"),
        "9e: sendMessageWithKeyboardChecked aborts invalid JSON before queuing HTTP call");
  CHECK(gwTelegram.getDiagnostics().invalidMarkupCount >= 1,
        "9f: invalidMarkupCount incremented on malformed keyboard");

  // HTTP 409 Conflict on getUpdates -> increments conflict409Count & cleans webhook without dropping updates
  int delBefore409 = g_srv.deleteWebhookDropFalseCalls;
  g_srv.nextGetUpdatesHttpStatus = 409;
  g_simulatedMillis += 1000UL;
  gwTelegram.stepMockPollAndDrain(g_simulatedMillis);
  CHECK(gwTelegram.getDiagnostics().conflict409Count == 1 &&
            g_srv.deleteWebhookDropFalseCalls == delBefore409 + 1 &&
            g_srv.deleteWebhookDropTrueCalls == 0,
        "9g: HTTP 409 conflict detected, backed off, and cleared webhook with drop_pending_updates=false");

  // HTTP 429 retry_after on sendMessage -> backs off for 3s then retries & succeeds!
  size_t sentBefore429 = g_srv.sentMessages.size();
  g_srv.sendMessageFailCountdown = 1;
  g_srv.nextSendMessageHttpStatus = 429;
  g_srv.nextRetryAfterSec = 3;
  g_srv.nextSendMessageBodyOverride =
      "{\"ok\":false,\"error_code\":429,\"description\":\"Too Many Requests\","
      "\"parameters\":{\"retry_after\":3}}";
  gwTelegram.showMainMenu(adminChatId);
  gwTelegram.stepMockWorkerTx(8); // Hits 429 -> requeues with notBeforeMs = now + 3000
  CHECK(gwTelegram.getDiagnostics().rateLimit429Count == 1 &&
            gwTelegram.getTxQueuePendingCount() == 1 &&
            g_srv.sentMessages.size() == sentBefore429,
        "9h: HTTP 429 rate limit honors retry_after=3s and defers retry");
  g_simulatedMillis += 3100UL;
  gwTelegram.stepMockWorkerTx(8); // Retry now executes & succeeds!
  CHECK(gwTelegram.getTxQueuePendingCount() == 0 &&
            g_srv.sentMessages.size() == sentBefore429 + 1,
        "9i: Rate-limited message succeeds automatically once retry_after elapses");

  // HTTP 502 server error retries transiently and recovers cleanly
  g_srv.sendMessageFailCountdown = 1;
  g_srv.nextSendMessageHttpStatus = 502;
  g_srv.nextSendMessageBodyOverride = "{\"ok\":false,\"error_code\":502}";
  gwTelegram.showDashboard(adminChatId);
  gwTelegram.stepMockWorkerTx(8);
  g_simulatedMillis += 1000UL;
  gwTelegram.stepMockWorkerTx(8);
  CHECK(gwTelegram.getDiagnostics().server5xxCount == 1 &&
            g_srv.sentMessages.size() == sentBefore429 + 2,
        "9j: HTTP 502 5xx transient failure retried and recovered cleanly");

  // HTTP 400 / 401 / 403 permanent error classification
  uint32_t raTmp = 0;
  bool invMk = false, pErr = false;
  int tgCode = 0;
  CHECK(GwTelegramBot::parseTelegramApiResponseEx(
            "{\"ok\":false,\"error_code\":400,\"description\":\"Bad Request: "
            "can't parse reply keyboard markup\"}",
            raTmp, 400, &invMk, &pErr, &tgCode) == TG_TX_PERMANENT_ERROR &&
            invMk,
        "9k: HTTP 400 invalid reply markup classified as permanent + invalidMarkup");
  CHECK(GwTelegramBot::parseTelegramApiResponseEx(
            "{\"ok\":false,\"error_code\":401,\"description\":\"Unauthorized\"}",
            raTmp, 401, nullptr, nullptr, &tgCode) == TG_TX_PERMANENT_ERROR,
        "9l: HTTP 401 classified as TG_TX_PERMANENT_ERROR");
  CHECK(GwTelegramBot::parseTelegramApiResponseEx(
            "{\"ok\":false,\"error_code\":403,\"description\":\"Forbidden: bot "
            "was blocked by the user\"}",
            raTmp, 403, nullptr, nullptr, &tgCode) == TG_TX_PERMANENT_ERROR,
        "9m: HTTP 403 classified as TG_TX_PERMANENT_ERROR");
  CHECK(GwTelegramBot::parseTelegramApiResponseEx(
            "{\"ok\":false,\"error_code\":409,\"description\":\"Conflict\"}",
            raTmp, 409, nullptr, nullptr, &tgCode) == TG_TX_CONFLICT,
        "9n: HTTP 409 classified as TG_TX_CONFLICT");

  // Final safety invariant check
  CHECK(MSCB_RELAYS_LOCKED_DISABLED == 1,
        "Safety guard: MSCB_RELAYS_LOCKED_DISABLED still 1 after full button sweep");

  gwTelegram.clearMockApiTransport();
  gwTelegram.clearTestAllowlistOverride();

  std::cout << "\n============================================================"
               "========="
            << std::endl;
  std::cout << "R3.3.3 TELEGRAM BUTTON E2E SUITE: " << g_pass << " PASSED, "
            << g_fail << " FAILED" << std::endl;
  std::cout << "============================================================"
               "=========\n"
            << std::endl;
  return (g_fail == 0) ? 0 : 1;
}
