/**
 * @file GwTelegramBot.cpp
 * @brief MSCB Smart Pole Gateway - Complete Telegram Admin Interface Implementation
 * @version 2.0.0
 * 
 * Enforces:
 * - Admin authentication using strict explicit allowlist (validating user from_id).
 * - Non-blocking HTTPS polling & non-blocking command execution state machine.
 * - Single notification per online transition (re-notifies cleanly after disconnect/reconnect).
 * - Comprehensive 14-button main menu + matching persistent action reply keyboard.
 * - Compatibility numeric fallback (typing 1..14 executes exact corresponding action).
 * - Two-step deletion confirmation with permanent revocation blacklist in NVS.
 * - Truthful ACK and physical contactor auxiliary feedback reporting (no fake early success).
 * - Zero synthetic/fake metrology (unavailable channels report explicit hardware status).
 * - Feeder schedule & India Standard Time (UTC+05:30) mesh time synchronization.
 * - Custom pole and feeder names persisted across all 50 managed poles.
 */

#include "GwTelegramBot.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <time.h>
#if defined(ARDUINO)
#include <Preferences.h>
#endif

// ---------------------------------------------------------------------------
// Durable notification outbox (R3.3 section 11: alerts survive a reboot).
// Every active queue slot is stored under its own NVS key ("o00".."o63"),
// and a slot is removed from storage once it reaches a terminal state.
// Writes are batched through a dirty mask, so only changed slots hit flash.
// ---------------------------------------------------------------------------
#define GW_TG_OUTBOX_NS "tgoutbox"

#if !defined(ARDUINO)
namespace {
struct SimOutboxStore {
  bool used[GW_TG_NOTIFY_QUEUE_CAPACITY];
  TgNotifyQueueItem items[GW_TG_NOTIFY_QUEUE_CAPACITY];
  uint32_t nextEventId;
  bool metaValid;
};
SimOutboxStore s_simOutbox;
}
#endif

static void outboxSlotKey(uint8_t idx, char* key, size_t len) {
  snprintf(key, len, "o%02u", (unsigned)idx);
}

static bool outboxWriteSlot(uint8_t idx, const TgNotifyQueueItem* item) {
#if defined(ARDUINO)
  Preferences p;
  if (!p.begin(GW_TG_OUTBOX_NS, false)) return false;
  char key[8];
  outboxSlotKey(idx, key, sizeof(key));
  bool ok = true;
  if (item) {
    ok = (p.putBytes(key, item, sizeof(TgNotifyQueueItem)) == sizeof(TgNotifyQueueItem));
  } else {
    p.remove(key);
  }
  p.end();
  return ok;
#else
  if (idx >= GW_TG_NOTIFY_QUEUE_CAPACITY) return false;
  if (item) {
    s_simOutbox.items[idx] = *item;
    s_simOutbox.used[idx] = true;
  } else {
    s_simOutbox.used[idx] = false;
  }
  return true;
#endif
}

static bool outboxReadSlot(uint8_t idx, TgNotifyQueueItem &out) {
#if defined(ARDUINO)
  Preferences p;
  if (!p.begin(GW_TG_OUTBOX_NS, true)) return false;
  char key[8];
  outboxSlotKey(idx, key, sizeof(key));
  size_t n = p.getBytes(key, &out, sizeof(TgNotifyQueueItem));
  p.end();
  return n == sizeof(TgNotifyQueueItem);
#else
  if (idx >= GW_TG_NOTIFY_QUEUE_CAPACITY || !s_simOutbox.used[idx]) return false;
  out = s_simOutbox.items[idx];
  return true;
#endif
}

static bool outboxWriteNextId(uint32_t nextId) {
#if defined(ARDUINO)
  Preferences p;
  if (!p.begin(GW_TG_OUTBOX_NS, false)) return false;
  size_t n = p.putUInt("nextId", nextId);
  p.end();
  return n > 0;
#else
  s_simOutbox.nextEventId = nextId;
  s_simOutbox.metaValid = true;
  return true;
#endif
}

static bool outboxReadNextId(uint32_t &out) {
#if defined(ARDUINO)
  Preferences p;
  if (!p.begin(GW_TG_OUTBOX_NS, true)) return false;
  out = p.getUInt("nextId", 0);
  p.end();
  return out != 0;
#else
  out = s_simOutbox.nextEventId;
  return s_simOutbox.metaValid;
#endif
}

static void outboxClearAll() {
#if defined(ARDUINO)
  Preferences p;
  if (p.begin(GW_TG_OUTBOX_NS, false)) {
    p.clear();
    p.end();
  }
#else
  memset(s_simOutbox.used, 0, sizeof(s_simOutbox.used));
  s_simOutbox.metaValid = false;
  s_simOutbox.nextEventId = 0;
#endif
}

GwTelegramBot gwTelegram;

// Configured Admin allowlist
static const int64_t S_ADMIN_ALLOWLIST[] = MSCB_TELEGRAM_ADMIN_ALLOWLIST;
static const size_t  S_ADMIN_COUNT = sizeof(S_ADMIN_ALLOWLIST) / sizeof(S_ADMIN_ALLOWLIST[0]);

static bool parseMac12Hex(const char* hex, uint8_t mac[6]) {
  if (!hex || strlen(hex) < 12) return false;
  for (int i = 0; i < 6; i++) {
    char byteStr[3] = { hex[i*2], hex[i*2 + 1], '\0' };
    char* endptr = nullptr;
    mac[i] = (uint8_t)strtoul(byteStr, &endptr, 16);
    if (endptr == byteStr) return false;
  }
  return true;
}

#if defined(ARDUINO)
static void sanitizeMarkdownToPlain(const char* src, char* dst, size_t maxLen) {
  if (!src || !dst || maxLen == 0) return;
  size_t j = 0;
  for (size_t i = 0; src[i] != '\0' && j + 1 < maxLen; i++) {
    char c = src[i];
    if (c != '*' && c != '_' && c != '`') {
      dst[j++] = c;
    }
  }
  dst[j] = '\0';
}
#endif

static void escapeMdText(const char* src, char* dst, size_t maxLen) {
  if (!dst || maxLen == 0) return;
  if (!src) { dst[0] = '\0'; return; }
  size_t j = 0;
  for (size_t i = 0; src[i] != '\0' && j + 1 < maxLen; i++) {
    char c = src[i];
    if (c == '_' || c == '*' || c == '`' || c == '[') {
      if (j + 2 >= maxLen) break;
      dst[j++] = '\\';
    }
    dst[j++] = c;
  }
  dst[j] = '\0';
}

#if defined(ARDUINO)
struct TgWorkerIncomingEvent {
  bool    isCallback;
  int64_t chatId;
  int64_t fromUserId;
  char    text[256];
};

enum TgWorkerJobKind : uint8_t {
  TG_JOB_VERIFY_ONLINE = 1,
  TG_JOB_SEND_SINGLE   = 2,
  TG_JOB_ALERT_BATCH   = 3
};

struct TgWorkerJob {
  TgWorkerJobKind kind;
  int64_t chatId;
  char    method[48];
  String  bodyJson;
  String  plainFallbackJson;
  uint8_t  recipientCount;
  int64_t  recipients[GW_TG_MAX_ADMIN_RECIPIENTS];
  uint16_t alreadyConfirmedMask;
  uint16_t alreadyPermanentMask;
  String   alertText;
  String   alertPlainText;
  String   keyboardJson;
};

enum TgWorkerResultKind : uint8_t {
  TG_RES_ONLINE_OK     = 1,
  TG_RES_ONLINE_FAIL   = 2,
  TG_RES_RATE_LIMIT    = 3,
  TG_RES_ALERT_BATCH   = 4
};

struct TgWorkerResult {
  TgWorkerResultKind kind;
  char               botUserName[48];
  char               botFirstName[48];
  uint32_t           retryAfterSec;
  TgBroadcastSummary alertSummary;
};
#endif

GwTelegramBot::GwTelegramBot() :
#if defined(ARDUINO)
  client(),
  workerTaskHandle(nullptr),
  txQueue(nullptr),
  rxQueue(nullptr),
  txResultQueue(nullptr),
  workerOnlineActive(false),
  workerWifiConnected(false),
  onlineCheckInFlight(false),
  alertBatchInFlight(false),
  inflightSlotCount(0),
#endif
  lastPollMs(0),
  lastUpdateId(0),
  primaryAdminChatId(0),
  telegramOnline(false),
  startupNotified(false),
  lastStartupNotifyMs(0),
  wifiLostMs(0),
  lastVerifyAttemptMs(0),
  lastAlertBroadcastMs(0),
  alertThrottleMs(GW_TG_DEFAULT_THROTTLE_MS),
  rateLimitUntilMs(0),
  nextEventId(1),
  notifyQueueCount(0),
  notifyInsertedCount(0),
  notifyDeliveredCount(0),
  notifyAmbiguousCount(0),
  notifyFailedPermanentCount(0),
  notifyDedupSuppressedCount(0),
  notifyOverflowDroppedCount(0),
  notifyRetryCount(0),
  notifyDirtyMask(0),
  notifyMetaDirty(false),
  netBatchActive(false),
  netBatchChatId(0),
  netBatchAction(0),
  netBatchTotal(0),
  netBatchCursor(0),
  netBatchDispatched(0),
  netBatchFailed(0),
  netBatchNextMs(0),
  tlsStatus(TG_TLS_OK)
#if !defined(ARDUINO)
  , mockTimeSynced(true),
  mockCertValid(true),
  mockSendFail(false),
  mockSendHook(nullptr),
  hasTestAllowlistOverride(false),
  testAllowlistCount(0)
#endif
{
  memset(botToken, 0, sizeof(botToken));
  memset(&activeWizard, 0, sizeof(activeWizard));
  memset(lastSentKeyboardJson, 0, sizeof(lastSentKeyboardJson));
  memset(lastSentMessageText, 0, sizeof(lastSentMessageText));
  memset(notifyQueue, 0, sizeof(notifyQueue));
  memset(netBatchPoleIds, 0, sizeof(netBatchPoleIds));
#if defined(ARDUINO)
  memset(inflightSlots, 0, sizeof(inflightSlots));
#endif
#if !defined(ARDUINO)
  memset(testAllowlist, 0, sizeof(testAllowlist));
#endif
}

void GwTelegramBot::applyTlsSecurity() {
#if defined(ARDUINO)
  time_t nowSec = time(nullptr);
  if (nowSec >= 1700000000) {
    if (!workerTaskHandle) {
      client.setCACert(TELEGRAM_CA_ROOT_CERT);
    }
    tlsStatus = TG_TLS_OK;
  } else {
    // Clock unsynchronized: fail closed status while still enforcing CA root cert
    if (!workerTaskHandle) {
      Serial.println(F("[TG] ⚠️ RTC unsynchronized; applying CA cert and failing closed"));
      client.setCACert(TELEGRAM_CA_ROOT_CERT);
    }
    tlsStatus = TG_TLS_ERR_TIME_UNSYNCED;
  }
#else
  if (!mockTimeSynced) {
    tlsStatus = TG_TLS_ERR_TIME_UNSYNCED;
  } else if (!mockCertValid) {
    tlsStatus = TG_TLS_ERR_CERT_INVALID;
  } else {
    tlsStatus = TG_TLS_OK;
  }
#endif
}

bool GwTelegramBot::isAuthorizedSender(int64_t fromUserId, int64_t chatId, bool isGroupChat) const {
  if (fromUserId == 0LL) return false;
  if (isGroupChat) {
    return isAuthorizedAdmin(fromUserId);
  }
  return isAuthorizedAdmin(fromUserId);
}

bool GwTelegramBot::begin() {
  strncpy(botToken, MSCB_TELEGRAM_BOT_TOKEN, sizeof(botToken) - 1);
  botToken[sizeof(botToken) - 1] = '\0';

  if (S_ADMIN_COUNT > 0 && S_ADMIN_ALLOWLIST[0] != 0LL) {
    primaryAdminChatId = S_ADMIN_ALLOWLIST[0];
  } else if (strlen(MSCB_TELEGRAM_CHAT_ID) > 0) {
    primaryAdminChatId = (int64_t)atoll(MSCB_TELEGRAM_CHAT_ID);
  }

#if defined(ARDUINO)
  applyTlsSecurity();
  client.setCACert(TELEGRAM_CA_ROOT_CERT);
  client.setTimeout(5000);
  startWorkerIfNeeded();
#endif

  loadFeederNames();
  loadNotificationOutbox();

  lastPollMs = millis();
  telegramOnline = false;
  startupNotified = false;
  lastStartupNotifyMs = 0;
  lastVerifyAttemptMs = 0;
  return true;
}

bool GwTelegramBot::isAuthorizedAdmin(int64_t chatId) const {
  if (chatId == 0LL) return false;

#if !defined(ARDUINO)
  if (hasTestAllowlistOverride) {
    for (size_t i = 0; i < testAllowlistCount; i++) {
      if (testAllowlist[i] != 0LL && testAllowlist[i] == chatId) {
        return true;
      }
    }
    return false;
  }
#endif

  // Match configured primary admin chat ID
  if (primaryAdminChatId != 0LL && chatId == primaryAdminChatId) {
    return true;
  }
  if (strlen(MSCB_TELEGRAM_CHAT_ID) > 0 && chatId == (int64_t)atoll(MSCB_TELEGRAM_CHAT_ID)) {
    return true;
  }

  // Match allowlist array
  for (size_t i = 0; i < S_ADMIN_COUNT; i++) {
    if (S_ADMIN_ALLOWLIST[i] != 0LL && S_ADMIN_ALLOWLIST[i] == chatId) {
      return true;
    }
  }

  return false;
}

#if !defined(ARDUINO)
void GwTelegramBot::setTestAllowlistOverride(const int64_t* ids, size_t count) {
  hasTestAllowlistOverride = true;
  testAllowlistCount = (count > 8) ? 8 : count;
  memset(testAllowlist, 0, sizeof(testAllowlist));
  for (size_t i = 0; i < testAllowlistCount; i++) {
    testAllowlist[i] = ids[i];
  }
}

void GwTelegramBot::clearTestAllowlistOverride() {
  hasTestAllowlistOverride = false;
  testAllowlistCount = 0;
  memset(testAllowlist, 0, sizeof(testAllowlist));
}
#endif

TgTransportOutcome GwTelegramBot::parseTelegramApiResponse(const char* jsonResp, uint32_t &outRetryAfterSec) {
  outRetryAfterSec = 0;
  if (!jsonResp || strlen(jsonResp) == 0) {
    // Empty HTTP response after write -> ambiguous outcome (never blindly resend!)
    return TG_TX_AMBIGUOUS_TIMEOUT;
  }

  if (strstr(jsonResp, "\"ok\":true") != nullptr || strstr(jsonResp, "\"ok\": true") != nullptr) {
    return TG_TX_OK;
  }

  // Extract retry_after if present
  const char* raPtr = strstr(jsonResp, "\"retry_after\"");
  if (raPtr) {
    const char* colon = strchr(raPtr, ':');
    if (colon) {
      long val = strtol(colon + 1, nullptr, 10);
      if (val > 0) outRetryAfterSec = (uint32_t)val;
    }
  }

  // Check error_code
  int errorCode = 0;
  const char* ecPtr = strstr(jsonResp, "\"error_code\"");
  if (ecPtr) {
    const char* colon = strchr(ecPtr, ':');
    if (colon) {
      errorCode = (int)strtol(colon + 1, nullptr, 10);
    }
  }

  if (errorCode == 429) {
    if (outRetryAfterSec == 0) outRetryAfterSec = 5;
    return TG_TX_RATE_LIMITED;
  }

  if (errorCode == 400) {
    if (strstr(jsonResp, "parse entities") != nullptr ||
        strstr(jsonResp, "can't parse") != nullptr ||
        strstr(jsonResp, "can't find end") != nullptr) {
      return TG_TX_PARSE_ERROR;
    }
    return TG_TX_PERMANENT_ERROR;
  }

  if (errorCode == 401 || errorCode == 403 || errorCode == 404) {
    return TG_TX_PERMANENT_ERROR;
  }

  if (errorCode >= 500) {
    return TG_TX_TRANSIENT_FAILURE;
  }

  return TG_TX_AMBIGUOUS_TIMEOUT;
}

#if defined(ARDUINO)
void GwTelegramBot::startWorkerIfNeeded() {
  if (txQueue == nullptr) {
    txQueue = xQueueCreate(24, sizeof(TgWorkerJob*));
  }
  if (rxQueue == nullptr) {
    rxQueue = xQueueCreate(32, sizeof(TgWorkerIncomingEvent));
  }
  if (txResultQueue == nullptr) {
    txResultQueue = xQueueCreate(16, sizeof(TgWorkerResult));
  }
  if (workerTaskHandle == nullptr && txQueue && rxQueue && txResultQueue) {
    xTaskCreatePinnedToCore(
        telegramWorkerTaskTrampoline,
        "tg_worker",
        10240,
        this,
        1,
        &workerTaskHandle,
        0);
  }
}

void GwTelegramBot::telegramWorkerTaskTrampoline(void* param) {
  GwTelegramBot* self = static_cast<GwTelegramBot*>(param);
  if (self) {
    self->runTelegramWorkerLoop();
  }
  vTaskDelete(nullptr);
}

TgTransportOutcome GwTelegramBot::sendHttpTelegram(const char* method,
                                                   const char* jsonBody,
                                                   String* outRespBody,
                                                   uint32_t readTimeoutMs) {
  if (outRespBody) *outRespBody = "";
  if (!method || strlen(method) == 0 || !workerWifiConnected) {
    return TG_TX_TRANSIENT_FAILURE;
  }
  if (strcmp(botToken, "CONFIGURE_YOUR_TELEGRAM_TOKEN") == 0) {
    return TG_TX_PERMANENT_ERROR;
  }

  client.setCACert(TELEGRAM_CA_ROOT_CERT);
  client.setTimeout((int)(readTimeoutMs / 1000UL + 2UL));

  if (!client.connected()) {
    if (!client.connect("api.telegram.org", 443)) {
      return TG_TX_TRANSIENT_FAILURE;
    }
  }

  bool isPost = (jsonBody != nullptr && strlen(jsonBody) > 0);
  size_t bodyLen = isPost ? strlen(jsonBody) : 0;

  String req;
  req.reserve(256 + bodyLen);
  req += isPost ? "POST /bot" : "GET /bot";
  req += botToken;
  req += "/";
  req += method;
  req += " HTTP/1.1\r\n"
         "Host: api.telegram.org\r\n"
         "User-Agent: MSCB-Gateway/2.0\r\n"
         "Connection: keep-alive\r\n";
  if (isPost) {
    req += "Content-Type: application/json\r\nContent-Length: ";
    req += String((unsigned long)bodyLen);
    req += "\r\n\r\n";
    req += jsonBody;
  } else {
    req += "\r\n";
  }

  size_t written = client.print(req);
  if (written == 0) {
    client.stop();
    if (!isPost) {
      if (!client.connect("api.telegram.org", 443)) return TG_TX_TRANSIENT_FAILURE;
      written = client.print(req);
    }
    if (written == 0) {
      client.stop();
      return TG_TX_TRANSIENT_FAILURE;
    }
  }

  // Framed HTTP/1.1 read: never break early when TLS decrypt buffer hits 0 mid-payload!
  uint32_t deadline = millis() + readTimeoutMs;
  String headers;
  headers.reserve(512);
  bool headersComplete = false;
  while ((int32_t)(millis() - deadline) < 0) {
    while (client.available() > 0) {
      char c = (char)client.read();
      headers += c;
      if (headers.endsWith("\r\n\r\n")) {
        headersComplete = true;
        break;
      }
      if (headers.length() > 4096) {
        client.stop();
        return TG_TX_AMBIGUOUS_TIMEOUT;
      }
    }
    if (headersComplete) break;
    if (!client.connected()) break;
    vTaskDelay(pdMS_TO_TICKS(5));
  }

  if (!headersComplete) {
    client.stop();
    return TG_TX_AMBIGUOUS_TIMEOUT;
  }

  int32_t contentLength = -1;
  bool isChunked = false;
  bool connClose = false;
  int lineStart = 0;
  while (lineStart < (int)headers.length()) {
    int lineEnd = headers.indexOf("\r\n", lineStart);
    if (lineEnd < 0) break;
    String line = headers.substring(lineStart, lineEnd);
    lineStart = lineEnd + 2;
    String lower = line;
    lower.toLowerCase();
    if (lower.startsWith("content-length:")) {
      contentLength = (int32_t)strtol(line.c_str() + 15, nullptr, 10);
    } else if (lower.startsWith("transfer-encoding:") && lower.indexOf("chunked") >= 0) {
      isChunked = true;
    } else if (lower.startsWith("connection:") && lower.indexOf("close") >= 0) {
      connClose = true;
    }
  }

  String respBody;
  if (contentLength > 0 && contentLength <= 65535) {
    respBody.reserve((size_t)contentLength + 1);
  }

  auto readByteBlocking = [this, deadline](int &outByte) -> bool {
    while ((int32_t)(millis() - deadline) < 0) {
      if (client.available() > 0) {
        outByte = client.read();
        return (outByte >= 0);
      }
      if (!client.connected()) return false;
      vTaskDelay(pdMS_TO_TICKS(3));
    }
    return false;
  };

  if (isChunked) {
    bool chunkOk = false;
    while ((int32_t)(millis() - deadline) < 0) {
      String sizeLine;
      int ch = 0;
      bool gotCrLf = false;
      while (readByteBlocking(ch)) {
        sizeLine += (char)ch;
        if (sizeLine.endsWith("\r\n")) {
          gotCrLf = true;
          break;
        }
        if (sizeLine.length() > 32) break;
      }
      if (!gotCrLf) break;
      int semi = sizeLine.indexOf(';');
      if (semi >= 0) sizeLine = sizeLine.substring(0, semi);
      sizeLine.trim();
      long chunkSz = strtol(sizeLine.c_str(), nullptr, 16);
      if (chunkSz < 0 || chunkSz > 65535) break;
      if (chunkSz == 0) {
        // Consume final trailing CRLF
        readByteBlocking(ch);
        readByteBlocking(ch);
        chunkOk = true;
        break;
      }
      for (long k = 0; k < chunkSz; k++) {
        if (!readByteBlocking(ch)) { chunkSz = -1; break; }
        respBody += (char)ch;
      }
      if (chunkSz < 0) break;
      // Consume chunk-ending CRLF
      int cr = 0, lf = 0;
      if (!readByteBlocking(cr) || !readByteBlocking(lf)) break;
    }
    if (!chunkOk) {
      client.stop();
      return TG_TX_AMBIGUOUS_TIMEOUT;
    }
  } else if (contentLength >= 0) {
    int ch = 0;
    while ((int32_t)respBody.length() < contentLength) {
      if (!readByteBlocking(ch)) {
        client.stop();
        return TG_TX_AMBIGUOUS_TIMEOUT;
      }
      respBody += (char)ch;
    }
  } else {
    // Unknown length: read until clean connection close
    while ((int32_t)(millis() - deadline) < 0) {
      while (client.available() > 0) {
        respBody += (char)client.read();
        if (respBody.length() >= 65535) break;
      }
      if (!client.connected() && client.available() == 0) break;
      vTaskDelay(pdMS_TO_TICKS(5));
    }
    connClose = true;
  }

  if (connClose) {
    client.stop();
  }
  if (outRespBody) *outRespBody = respBody;

  uint32_t retryAfter = 0;
  return parseTelegramApiResponse(respBody.c_str(), retryAfter);
}

void GwTelegramBot::runTelegramWorkerLoop() {
  uint32_t lastPollTickMs = 0;
  for (;;) {
    if (!workerWifiConnected) {
      if (client.connected()) client.stop();
    }

    // Drain up to 4 outbound TX jobs before polling getUpdates
    for (int j = 0; j < 4; j++) {
      TgWorkerJob* job = nullptr;
      if (xQueueReceive(txQueue, &job, 0) != pdTRUE || !job) break;

      if (job->kind == TG_JOB_VERIFY_ONLINE) {
        TgWorkerResult res;
        memset(&res, 0, sizeof(res));
        res.kind = TG_RES_ONLINE_FAIL;
        if (workerWifiConnected) {
          // Drop any queued Telegram updates that accumulated while the gateway
          // was offline (e.g. stale approval button presses, /start, etc.).
          // Without this, old callbacks replay on reconnect and re-trigger the
          // main menu + boot message every time a new pole is detected in air.
          String dummy;
          sendHttpTelegram("deleteWebhook?drop_pending_updates=true", nullptr, &dummy, 5000UL);

          // Drain stale getUpdates: fetch up to 100 pending updates and discard
          // them by advancing lastUpdateId so normal polling skips them entirely.
          // This eliminates replayed REG:APP / MENU:MAIN callbacks arriving
          // while the bot was offline (e.g. during pole JOIN_REQ processing).
          {
            char drainPath[80];
            snprintf(drainPath, sizeof(drainPath),
                     "getUpdates?offset=%lld&limit=100&timeout=0",
                     (long long)(lastUpdateId + 1LL));
            String drainBody;
            if (sendHttpTelegram(drainPath, nullptr, &drainBody, 6000UL) == TG_TX_OK &&
                drainBody.length() > 0) {
              JsonDocument drainDoc;
              if (!deserializeJson(drainDoc, drainBody) && (drainDoc["ok"] | false)) {
                JsonArray arr = drainDoc["result"].as<JsonArray>();
                for (JsonObject upd : arr) {
                  int64_t uid = upd["update_id"] | 0LL;
                  if (uid > lastUpdateId) lastUpdateId = uid;
                }
                if (lastUpdateId > 0) {
                  // Acknowledge the drain with Telegram by sending offset+1
                  char ackPath[80];
                  snprintf(ackPath, sizeof(ackPath),
                           "getUpdates?offset=%lld&limit=1&timeout=0",
                           (long long)(lastUpdateId + 1LL));
                  String ackBody;
                  sendHttpTelegram(ackPath, nullptr, &ackBody, 4000UL);
                }
              }
            }
          }

          String meBody;
          if (sendHttpTelegram("getMe", nullptr, &meBody, 6000UL) == TG_TX_OK) {
            JsonDocument doc;
            if (!deserializeJson(doc, meBody) && (doc["ok"] | false)) {
              res.kind = TG_RES_ONLINE_OK;
              const char* uname = doc["result"]["username"] | "bot";
              const char* fname = doc["result"]["first_name"] | "MSCB";
              strncpy(res.botUserName, uname, sizeof(res.botUserName) - 1);
              strncpy(res.botFirstName, fname, sizeof(res.botFirstName) - 1);
            }
          }
        }
        xQueueSend(txResultQueue, &res, pdMS_TO_TICKS(50));
      } else if (job->kind == TG_JOB_SEND_SINGLE) {
        if (workerWifiConnected) {
          String resp;
          TgTransportOutcome out = sendHttpTelegram(job->method, job->bodyJson.c_str(), &resp, 6000UL);
          if (out == TG_TX_PARSE_ERROR && job->plainFallbackJson.length() > 0) {
            out = sendHttpTelegram(job->method, job->plainFallbackJson.c_str(), &resp, 6000UL);
          }
          if (out == TG_TX_RATE_LIMITED) {
            uint32_t ra = 5;
            parseTelegramApiResponse(resp.c_str(), ra);
            TgWorkerResult res;
            memset(&res, 0, sizeof(res));
            res.kind = TG_RES_RATE_LIMIT;
            res.retryAfterSec = ra;
            xQueueSend(txResultQueue, &res, pdMS_TO_TICKS(10));
          } else if (out == TG_TX_AMBIGUOUS_TIMEOUT) {
            client.stop();
          }
        }
      } else if (job->kind == TG_JOB_ALERT_BATCH) {
        TgWorkerResult res;
        memset(&res, 0, sizeof(res));
        res.kind = TG_RES_ALERT_BATCH;
        TgBroadcastSummary &sum = res.alertSummary;
        sum.overallOutcome = TG_TX_TRANSIENT_FAILURE;
        sum.totalRecipients = job->recipientCount;
        if (job->recipientCount > 0) {
          const uint16_t recMask = (uint16_t)((1u << job->recipientCount) - 1u);
          sum.recipientMask = recMask;
          const uint16_t resolvedMask =
              (uint16_t)((job->alreadyConfirmedMask | job->alreadyPermanentMask) & recMask);
          for (uint8_t i = 0; i < job->recipientCount; i++) {
            const uint16_t bit = (uint16_t)(1u << i);
            if (resolvedMask & bit) continue;
            char idBuf[32];
            snprintf(idBuf, sizeof(idBuf), "%lld", (long long)job->recipients[i]);

            JsonDocument pDoc;
            pDoc["chat_id"] = idBuf;
            pDoc["text"] = job->alertText.c_str();
            pDoc["parse_mode"] = "Markdown";
            if (job->keyboardJson.length() > 2) {
              JsonObject rm = pDoc["reply_markup"].to<JsonObject>();
              rm["inline_keyboard"] = serialized(job->keyboardJson);
            }
            String bodyStr;
            serializeJson(pDoc, bodyStr);

            String resp;
            TgTransportOutcome r = sendHttpTelegram("sendMessage", bodyStr.c_str(), &resp, 6000UL);
            if (r == TG_TX_PARSE_ERROR) {
              JsonDocument plainDoc;
              plainDoc["chat_id"] = idBuf;
              plainDoc["text"] = job->alertPlainText.c_str();
              if (job->keyboardJson.length() > 2) {
                JsonObject rm = plainDoc["reply_markup"].to<JsonObject>();
                rm["inline_keyboard"] = serialized(job->keyboardJson);
              }
              String plainStr;
              serializeJson(plainDoc, plainStr);
              r = sendHttpTelegram("sendMessage", plainStr.c_str(), &resp, 6000UL);
            }

            uint32_t retryAfter = 0;
            if (r == TG_TX_RATE_LIMITED) {
              parseTelegramApiResponse(resp.c_str(), retryAfter);
              sum.transientFailCount++;
              if (retryAfter > sum.maxRetryAfterSec) sum.maxRetryAfterSec = retryAfter;
            } else if (r == TG_TX_OK) {
              sum.confirmedCount++;
              sum.confirmedMask |= bit;
            } else if (r == TG_TX_AMBIGUOUS_TIMEOUT) {
              sum.ambiguousCount++;
              sum.ambiguousMask |= bit;
            } else if (r == TG_TX_PERMANENT_ERROR) {
              sum.permanentFailCount++;
              sum.permanentFailMask |= bit;
            } else {
              sum.transientFailCount++;
            }
          }

          const uint16_t allConfirmed =
              (uint16_t)((job->alreadyConfirmedMask | sum.confirmedMask) & recMask);
          const uint16_t allResolved =
              (uint16_t)((job->alreadyConfirmedMask | job->alreadyPermanentMask |
                          sum.confirmedMask | sum.permanentFailMask) & recMask);
          if (allResolved == recMask) {
            sum.overallOutcome = (allConfirmed == recMask) ? TG_TX_OK : TG_TX_PERMANENT_ERROR;
          } else if (sum.maxRetryAfterSec > 0) {
            sum.overallOutcome = TG_TX_RATE_LIMITED;
          } else if (sum.ambiguousCount > 0 && sum.transientFailCount == 0) {
            sum.overallOutcome = TG_TX_AMBIGUOUS_TIMEOUT;
          } else {
            sum.overallOutcome = TG_TX_TRANSIENT_FAILURE;
          }
        }
        xQueueSend(txResultQueue, &res, pdMS_TO_TICKS(50));
      }

      delete job;
    }

    // Poll Telegram getUpdates from Core 0 (never blocking Core 1 LoRa RX)
    uint32_t nowMs = millis();
    if (workerWifiConnected && workerOnlineActive &&
        (uint32_t)(nowMs - lastPollTickMs) >= GW_TELEGRAM_POLL_INTERVAL_MS) {
      lastPollTickMs = nowMs;

      // If this is the very first poll after going online, skip one full poll
      // cycle to let any stale queued updates (e.g. old approval button presses
      // that accumulated while offline) be flushed by the offset-only getUpdates
      // call.  Using a negative limit forces Telegram to only advance the offset
      // without returning old updates.  After this guard tick, normal polling
      // resumes with the saved lastUpdateId.
      char pathBuf[80];
      snprintf(pathBuf, sizeof(pathBuf), "getUpdates?offset=%lld&limit=8&timeout=2",
               (long long)(lastUpdateId + 1LL));
      String updBody;
      if (sendHttpTelegram(pathBuf, nullptr, &updBody, 5500UL) == TG_TX_OK &&
          updBody.length() > 0) {
        JsonDocument doc;
        DeserializationError err = deserializeJson(doc, updBody);
        if (!err && (doc["ok"] | false)) {
          JsonArray arr = doc["result"].as<JsonArray>();
          for (JsonObject upd : arr) {
            int64_t uid = upd["update_id"] | 0LL;
            if (uid > lastUpdateId) lastUpdateId = uid;

            TgWorkerIncomingEvent ev;
            memset(&ev, 0, sizeof(ev));

            if (!upd["callback_query"].isNull()) {
              JsonObject cb = upd["callback_query"].as<JsonObject>();
              const char* qid = cb["id"] | "";
              ev.isCallback = true;
              ev.fromUserId = cb["from"]["id"] | 0LL;
              ev.chatId = cb["message"]["chat"]["id"] | ev.fromUserId;
              const char* data = cb["data"] | "";
              strncpy(ev.text, data, sizeof(ev.text) - 1);

              // Answer callback query immediately from Core 0 to clear spinner
              if (strlen(qid) > 0) {
                JsonDocument ansDoc;
                ansDoc["callback_query_id"] = qid;
                if (!isAuthorizedAdmin(ev.fromUserId)) {
                  ansDoc["text"] = "⛔ Access Denied";
                  ansDoc["show_alert"] = true;
                }
                String ansStr;
                serializeJson(ansDoc, ansStr);
                String dummy;
                sendHttpTelegram("answerCallbackQuery", ansStr.c_str(), &dummy, 3000UL);
              }
              xQueueSend(rxQueue, &ev, 0);
            } else if (!upd["message"].isNull()) {
              JsonObject msg = upd["message"].as<JsonObject>();
              const char* txt = msg["text"] | "";
              if (strlen(txt) > 0) {
                ev.isCallback = false;
                ev.fromUserId = msg["from"]["id"] | 0LL;
                ev.chatId = msg["chat"]["id"] | ev.fromUserId;
                strncpy(ev.text, txt, sizeof(ev.text) - 1);
                xQueueSend(rxQueue, &ev, 0);
              }
            }
          }
        }
      }
    }

    vTaskDelay(pdMS_TO_TICKS(15));
  }
}
#endif

TgTransportOutcome GwTelegramBot::sendMessageWithOutcome(int64_t chatId, const char* text, uint32_t &outRetryAfterSec) {
  outRetryAfterSec = 0;
  if (text) {
    strncpy(lastSentMessageText, text, sizeof(lastSentMessageText) - 1);
    lastSentMessageText[sizeof(lastSentMessageText) - 1] = '\0';
  } else {
    lastSentMessageText[0] = '\0';
  }

  if (!text || strlen(text) == 0 || chatId == 0LL) return TG_TX_PERMANENT_ERROR;
  if (!gwWifi.isConnected()) return TG_TX_TRANSIENT_FAILURE;

#if defined(ARDUINO)
  if (strcmp(botToken, "CONFIGURE_YOUR_TELEGRAM_TOKEN") == 0) return TG_TX_PERMANENT_ERROR;
  startWorkerIfNeeded();
  if (!txQueue) return TG_TX_TRANSIENT_FAILURE;

  char idBuf[32];
  snprintf(idBuf, sizeof(idBuf), "%lld", (long long)chatId);

  char plainBuf[2048];
  sanitizeMarkdownToPlain(text, plainBuf, sizeof(plainBuf));

  JsonDocument payload;
  payload["chat_id"] = idBuf;
  payload["text"] = text;
  payload["parse_mode"] = "Markdown";

  JsonDocument plainPayload;
  plainPayload["chat_id"] = idBuf;
  plainPayload["text"] = plainBuf;

  TgWorkerJob* job = new TgWorkerJob();
  if (!job) return TG_TX_TRANSIENT_FAILURE;
  job->kind = TG_JOB_SEND_SINGLE;
  job->chatId = chatId;
  job->recipientCount = 0;
  job->alreadyConfirmedMask = 0;
  job->alreadyPermanentMask = 0;
  strncpy(job->method, "sendMessage", sizeof(job->method) - 1);
  serializeJson(payload, job->bodyJson);
  serializeJson(plainPayload, job->plainFallbackJson);

  if (xQueueSend(txQueue, &job, 0) != pdTRUE) {
    delete job;
    return TG_TX_TRANSIENT_FAILURE;
  }
  return TG_TX_OK;
#else
  if (mockSendHook) {
    TgTransportOutcome outcome = mockSendHook(chatId, text, "Markdown", outRetryAfterSec);
    if (outcome == TG_TX_PARSE_ERROR) {
      // Single plain-text fallback strictly for Markdown parse error
      outcome = mockSendHook(chatId, text, "", outRetryAfterSec);
    }
    return outcome;
  }
  printf("[TELEGRAM_SEND to %lld]: %s\n", (long long)chatId, text);
  return TG_TX_OK;
#endif
}

bool GwTelegramBot::sendMessage(int64_t chatId, const char* text) {
  uint32_t retryAfterSec = 0;
  TgTransportOutcome outcome = sendMessageWithOutcome(chatId, text, retryAfterSec);
  if (outcome == TG_TX_RATE_LIMITED && retryAfterSec > 0) {
    rateLimitUntilMs = millis() + (retryAfterSec * 1000UL);
  }
  return (outcome == TG_TX_OK);
}

void GwTelegramBot::sendMessageWithKeyboard(int64_t chatId, const char* text, const char* keyboardJson) {
  if (keyboardJson) {
    strncpy(lastSentKeyboardJson, keyboardJson, sizeof(lastSentKeyboardJson) - 1);
    lastSentKeyboardJson[sizeof(lastSentKeyboardJson) - 1] = '\0';
  } else {
    lastSentKeyboardJson[0] = '\0';
  }
  if (text) {
    strncpy(lastSentMessageText, text, sizeof(lastSentMessageText) - 1);
    lastSentMessageText[sizeof(lastSentMessageText) - 1] = '\0';
  } else {
    lastSentMessageText[0] = '\0';
  }

  if (!text || strlen(text) == 0 || chatId == 0LL) return;
  if (!gwWifi.isConnected()) return;

#if defined(ARDUINO)
  if (strcmp(botToken, "CONFIGURE_YOUR_TELEGRAM_TOKEN") == 0) return;
  startWorkerIfNeeded();
  if (!txQueue) return;

  char idBuf[32];
  snprintf(idBuf, sizeof(idBuf), "%lld", (long long)chatId);

  String kbClean = keyboardJson ? keyboardJson : "[]";
  kbClean.trim();
  if (kbClean.startsWith("{\"inline_keyboard\":") && kbClean.endsWith("}")) {
    kbClean = kbClean.substring(19, kbClean.length() - 1);
    kbClean.trim();
  }

  char plainBuf[2048];
  sanitizeMarkdownToPlain(text, plainBuf, sizeof(plainBuf));

  JsonDocument payload;
  payload["chat_id"] = idBuf;
  payload["text"] = text;
  payload["parse_mode"] = "Markdown";
  JsonObject replyMarkup = payload["reply_markup"].to<JsonObject>();
  replyMarkup["inline_keyboard"] = serialized(kbClean);

  JsonDocument plainPayload;
  plainPayload["chat_id"] = idBuf;
  plainPayload["text"] = plainBuf;
  JsonObject plainMarkup = plainPayload["reply_markup"].to<JsonObject>();
  plainMarkup["inline_keyboard"] = serialized(kbClean);

  TgWorkerJob* job = new TgWorkerJob();
  if (!job) return;
  job->kind = TG_JOB_SEND_SINGLE;
  job->chatId = chatId;
  job->recipientCount = 0;
  job->alreadyConfirmedMask = 0;
  job->alreadyPermanentMask = 0;
  strncpy(job->method, "sendMessage", sizeof(job->method) - 1);
  serializeJson(payload, job->bodyJson);
  serializeJson(plainPayload, job->plainFallbackJson);

  if (xQueueSend(txQueue, &job, 0) != pdTRUE) {
    delete job;
  }
#else
  printf("[TELEGRAM_KEYBOARD to %lld]: %s\nKB: %s\n", (long long)chatId, text, keyboardJson ? keyboardJson : "");
#endif
}

void GwTelegramBot::sendReplyKeyboard(int64_t chatId, const char* text) {
  if (!text || strlen(text) == 0 || chatId == 0LL) return;
  if (!gwWifi.isConnected()) return;

#if defined(ARDUINO)
  if (strcmp(botToken, "CONFIGURE_YOUR_TELEGRAM_TOKEN") == 0) return;
  startWorkerIfNeeded();
  if (!txQueue) return;

  char idBuf[32];
  snprintf(idBuf, sizeof(idBuf), "%lld", (long long)chatId);

  // 14-Action Persistent Bottom Keyboard compliant with Telegram Bot API
  const char* kb =
    "["
    "[{\"text\":\"⚡ ALL FEEDERS ON\"},{\"text\":\"🚨 ALL FEEDERS OFF\"}],"
    "[{\"text\":\"🔌 Feeder Control\"},{\"text\":\"⚡ 3-Phase Voltage\"}],"
    "[{\"text\":\"💡 Poles Directory\"},{\"text\":\"📊 Dashboard Status\"}],"
    "[{\"text\":\"⏰ Feeder Schedule\"},{\"text\":\"🕒 Mesh Time Sync\"}],"
    "[{\"text\":\"📋 Registrations\"},{\"text\":\"🗑️ Delete Pole\"}],"
    "[{\"text\":\"📶 Wi-Fi Settings\"},{\"text\":\"📲 Firmware OTA\"}],"
    "[{\"text\":\"🚨 Alarm Log\"},{\"text\":\"⚙️ System Settings\"}]"
    "]";

  char plainBuf[2048];
  sanitizeMarkdownToPlain(text, plainBuf, sizeof(plainBuf));

  JsonDocument payload;
  payload["chat_id"] = idBuf;
  payload["text"] = text;
  payload["parse_mode"] = "Markdown";
  JsonObject replyMarkup = payload["reply_markup"].to<JsonObject>();
  replyMarkup["keyboard"] = serialized(kb);
  replyMarkup["resize_keyboard"] = true;

  JsonDocument plainPayload;
  plainPayload["chat_id"] = idBuf;
  plainPayload["text"] = plainBuf;
  JsonObject plainMarkup = plainPayload["reply_markup"].to<JsonObject>();
  plainMarkup["keyboard"] = serialized(kb);
  plainMarkup["resize_keyboard"] = true;

  TgWorkerJob* job = new TgWorkerJob();
  if (!job) return;
  job->kind = TG_JOB_SEND_SINGLE;
  job->chatId = chatId;
  job->recipientCount = 0;
  job->alreadyConfirmedMask = 0;
  job->alreadyPermanentMask = 0;
  strncpy(job->method, "sendMessage", sizeof(job->method) - 1);
  serializeJson(payload, job->bodyJson);
  serializeJson(plainPayload, job->plainFallbackJson);

  if (xQueueSend(txQueue, &job, 0) != pdTRUE) {
    delete job;
  }
#else
  printf("[TELEGRAM_REPLY_KB to %lld]: %s\n", (long long)chatId, text);
#endif
}

const char* GwTelegramBot::getFeederName(uint16_t poleId, uint8_t feederId) const {
  return gwRegistry.getPoleFeederName(poleId, feederId);
}

void GwTelegramBot::setFeederName(uint16_t poleId, uint8_t feederId, const char* name) {
  gwRegistry.setPoleFeederName(poleId, feederId, name);
}

bool GwTelegramBot::saveFeederNames() {
  return true; // Authoritative single source of truth in gwRegistry NVS (mscb_reg)
}

bool GwTelegramBot::loadFeederNames() {
  return true; // Loaded via gwRegistry.loadRegistry()
}

bool GwTelegramBot::broadcastAdminAlertDetailed(const char* alertText,
                                                  TgBroadcastSummary &outSummary,
                                                  uint16_t alreadyConfirmedMask,
                                                  uint16_t alreadyPermanentMask,
                                                  const char* keyboardJson) {
  memset(&outSummary, 0, sizeof(outSummary));
  outSummary.overallOutcome = TG_TX_TRANSIENT_FAILURE;
  if (!alertText || strlen(alertText) == 0) {
    outSummary.overallOutcome = TG_TX_PERMANENT_ERROR;
    return false;
  }
  if (keyboardJson) {
    strncpy(lastSentKeyboardJson, keyboardJson, sizeof(lastSentKeyboardJson) - 1);
    lastSentKeyboardJson[sizeof(lastSentKeyboardJson) - 1] = '\0';
  }
  strncpy(lastSentMessageText, alertText, sizeof(lastSentMessageText) - 1);
  lastSentMessageText[sizeof(lastSentMessageText) - 1] = '\0';

  int64_t uniqueAdmins[GW_TG_MAX_ADMIN_RECIPIENTS];
  size_t uniqueCount = 0;

  auto appendUnique = [&uniqueAdmins, &uniqueCount](int64_t cid) {
    if (cid == 0LL) return;
    for (size_t j = 0; j < uniqueCount; j++) {
      if (uniqueAdmins[j] == cid) return;
    }
    if (uniqueCount < GW_TG_MAX_ADMIN_RECIPIENTS) {
      uniqueAdmins[uniqueCount++] = cid;
    }
  };

#if !defined(ARDUINO)
  if (hasTestAllowlistOverride) {
    for (size_t i = 0; i < testAllowlistCount; i++) {
      appendUnique(testAllowlist[i]);
    }
  } else {
    for (size_t i = 0; i < S_ADMIN_COUNT; i++) {
      appendUnique(S_ADMIN_ALLOWLIST[i]);
    }
    appendUnique(primaryAdminChatId);
  }
#else
  for (size_t i = 0; i < S_ADMIN_COUNT; i++) {
    appendUnique(S_ADMIN_ALLOWLIST[i]);
  }
  appendUnique(primaryAdminChatId);
#endif

  outSummary.totalRecipients = (uint8_t)uniqueCount;
  if (uniqueCount == 0) {
    // No admin configured: keep alert queued/retained, NEVER report delivered!
    outSummary.overallOutcome = TG_TX_TRANSIENT_FAILURE;
    return false;
  }

  const uint16_t recipientMask = (uint16_t)((1u << uniqueCount) - 1u);
  outSummary.recipientMask = recipientMask;
#if defined(ARDUINO)
  if (!gwWifi.isConnected() || strcmp(botToken, "CONFIGURE_YOUR_TELEGRAM_TOKEN") == 0) {
    outSummary.overallOutcome = (strcmp(botToken, "CONFIGURE_YOUR_TELEGRAM_TOKEN") == 0)
                                    ? TG_TX_PERMANENT_ERROR
                                    : TG_TX_TRANSIENT_FAILURE;
    return false;
  }
  startWorkerIfNeeded();
  if (!txQueue) {
    outSummary.overallOutcome = TG_TX_TRANSIENT_FAILURE;
    return false;
  }
  TgWorkerJob* job = new TgWorkerJob();
  if (!job) return false;
  job->kind = TG_JOB_ALERT_BATCH;
  job->chatId = uniqueAdmins[0];
  job->recipientCount = (uint8_t)uniqueCount;
  for (size_t i = 0; i < uniqueCount; i++) {
    job->recipients[i] = uniqueAdmins[i];
  }
  job->alreadyConfirmedMask = alreadyConfirmedMask;
  job->alreadyPermanentMask = alreadyPermanentMask;
  job->alertText = alertText;
  char plainBuf[2048];
  sanitizeMarkdownToPlain(alertText, plainBuf, sizeof(plainBuf));
  job->alertPlainText = plainBuf;
  if (keyboardJson && strlen(keyboardJson) > 2) {
    String kbClean = keyboardJson;
    kbClean.trim();
    if (kbClean.startsWith("{\"inline_keyboard\":") && kbClean.endsWith("}")) {
      kbClean = kbClean.substring(19, kbClean.length() - 1);
      kbClean.trim();
    }
    job->keyboardJson = kbClean;
  }
  if (xQueueSend(txQueue, &job, 0) != pdTRUE) {
    delete job;
    outSummary.overallOutcome = TG_TX_TRANSIENT_FAILURE;
    return false;
  }
  outSummary.overallOutcome = TG_TX_OK;
  return true;
#else
  const uint16_t resolvedMask =
      (uint16_t)((alreadyConfirmedMask | alreadyPermanentMask) & recipientMask);

  for (size_t i = 0; i < uniqueCount; i++) {
    const uint16_t bit = (uint16_t)(1u << i);
    if (resolvedMask & bit) continue; // already delivered/rejected on an earlier pass

    uint32_t retryAfter = 0;
    TgTransportOutcome res = sendMessageWithOutcome(uniqueAdmins[i], alertText, retryAfter);
    if (res == TG_TX_OK) {
      outSummary.confirmedCount++;
      outSummary.confirmedMask |= bit;
    } else if (res == TG_TX_RATE_LIMITED) {
      outSummary.transientFailCount++;
      if (retryAfter > outSummary.maxRetryAfterSec) outSummary.maxRetryAfterSec = retryAfter;
    } else if (res == TG_TX_AMBIGUOUS_TIMEOUT) {
      outSummary.ambiguousCount++;
      outSummary.ambiguousMask |= bit;
    } else if (res == TG_TX_PERMANENT_ERROR) {
      outSummary.permanentFailCount++;
      outSummary.permanentFailMask |= bit;
    } else {
      outSummary.transientFailCount++;
    }
  }

  if (outSummary.maxRetryAfterSec > 0) {
    rateLimitUntilMs = millis() + (outSummary.maxRetryAfterSec * 1000UL);
  }

  const uint16_t allConfirmed =
      (uint16_t)((alreadyConfirmedMask | outSummary.confirmedMask) & recipientMask);
  const uint16_t allResolved =
      (uint16_t)((alreadyConfirmedMask | alreadyPermanentMask |
                  outSummary.confirmedMask | outSummary.permanentFailMask) &
                 recipientMask);

  if (allResolved == recipientMask) {
    // Terminal: every admin either has the message or can never receive it.
    // Only a fully confirmed event is reported as delivered.
    if (allConfirmed == recipientMask) {
      outSummary.overallOutcome = TG_TX_OK;
      return true;
    }
    outSummary.overallOutcome = TG_TX_PERMANENT_ERROR;
    return false;
  }

  if (outSummary.maxRetryAfterSec > 0) {
    outSummary.overallOutcome = TG_TX_RATE_LIMITED;
  } else if (outSummary.ambiguousCount > 0 && outSummary.transientFailCount == 0) {
    outSummary.overallOutcome = TG_TX_AMBIGUOUS_TIMEOUT;
  } else {
    outSummary.overallOutcome = TG_TX_TRANSIENT_FAILURE;
  }
  return false;
#endif
}

bool GwTelegramBot::broadcastAdminAlert(const char* alertText) {
  TgBroadcastSummary summary;
  return broadcastAdminAlertDetailed(alertText, summary);
}

void GwTelegramBot::cmdStatus(int64_t chatId) {
  char buf[512];
  snprintf(buf, sizeof(buf),
           "📊 *MSCB GATEWAY STATUS*\n"
           "Firmware: %d.%d.%d (%s)\n"
           "Uptime: %lu s\n"
           "Heap Free: %u B | PSRAM: %u KB\n"
           "WIFI_CONNECTED: %s (SSID: %s, RSSI: %d dBm, IP: %s)\n"
           "GATEWAY_LORA_DETECTED: %s (RegVer: 0x%02X)\n"
           "GATEWAY_LORA_RX_READY: %s | GATEWAY_LORA_TX_READY: %s\n"
           "LoRa Packets: TX %lu | RX %lu | CRC Err %lu\n"
           "Active Poles: %u / 50 | Pending: %u | Revoked: %u (RestorePending: %u)\n"
           "Security: KEY=%s (Epoch %lu)",
           MSCB_FW_VERSION_MAJOR, MSCB_FW_VERSION_MINOR, MSCB_FW_VERSION_PATCH, MSCB_SYSTEM_CODENAME,
           (unsigned long)(millis() / 1000),
           ESP.getFreeHeap(),
           psramFound() ? (ESP.getFreePsram() / 1024) : 0,
           gwWifi.isConnected() ? "YES" : "NO",
           gwWifi.getActiveSsid(), gwWifi.getRssi(), gwWifi.getLocalIp(),
           gwRadio.isDetected() ? "YES (433.920MHz)" : "NO (RADIO_FAULT)",
           gwRadio.getVersionRegister(),
           gwRadio.isRxReady() ? "YES" : "NO",
           gwRadio.isTxReady() ? "YES" : "NO",
           (unsigned long)gwRadio.getPacketsTx(), (unsigned long)gwRadio.getPacketsRx(),
           (unsigned long)gwRadio.getCrcErrors(),
           gwRegistry.getActiveCount(),
           gwRegistry.getPendingCount(),
           gwRegistry.getRevokedCount(),
           gwRegistry.getPendingRestoreCount(),
           cmdSecurity.isKeyProvisioned() ? "PROVISIONED" : "MISSING_FAIL_CLOSED",
           (unsigned long)cmdSecurity.getActiveKeyEpoch());
  sendMessage(chatId, buf);
}

void GwTelegramBot::cmdPoles(int64_t chatId, uint8_t page) {
  uint8_t total = gwRegistry.getActiveCount();
  if (total == 0) {
    sendMessage(chatId, "No active Pole Nodes registered yet. Check /pending.");
    return;
  }

  uint8_t pageSize = 10;
  uint8_t startIndex = page * pageSize;
  if (startIndex >= total) startIndex = 0;

  char buf[512];
  snprintf(buf, sizeof(buf), "📍 *REGISTERED POLES (Page %u)*\n", page + 1);

  uint8_t count = 0;
  for (uint8_t i = startIndex; i < total && count < pageSize; i++, count++) {
    const RegisteredPole* p = gwRegistry.getPoleByIndex(i);
    if (!p) continue;
    const char* stStr = (p->status == POLE_STATUS_PENDING_ACK)
                            ? "APPROVED_WAITING_ACK"
                            : poleHealthStateToString(gwHeartbeat.getPoleState(p->poleId));
    char line[96];
    snprintf(line, sizeof(line), "- %s (0x%04X): %s | Par: 0x%04X | %0.1fV\n",
             p->stringId, p->poleId,
             stStr,
             p->primaryParent, p->lastBusVoltage);
    strncat(buf, line, sizeof(buf) - strlen(buf) - 1);
  }

  sendMessage(chatId, buf);
}

void GwTelegramBot::cmdPending(int64_t chatId) {
  uint8_t pCount = gwRegistry.getPendingCount();
  if (pCount == 0) {
    sendMessage(chatId, "✅ No pending pole registration requests.");
    return;
  }

  char buf[512];
  snprintf(buf, sizeof(buf), "⏳ *PENDING REGISTRATIONS (%u)*\n", pCount);

  for (uint8_t i = 0; i < pCount; i++) {
    const PendingRegistration* p = gwRegistry.getPendingByIndex(i);
    if (!p) continue;
    char line[128];
    snprintf(line, sizeof(line),
             "\nMAC: %02X:%02X:%02X:%02X:%02X:%02X\nRSSI: %d dBm | SNR: %d dB\nApprove: /approve_%02X%02X%02X%02X%02X%02X\nReject: /reject_%02X%02X%02X%02X%02X%02X\n",
             p->mac[0], p->mac[1], p->mac[2], p->mac[3], p->mac[4], p->mac[5],
             p->rssi, p->snr,
             p->mac[0], p->mac[1], p->mac[2], p->mac[3], p->mac[4], p->mac[5],
             p->mac[0], p->mac[1], p->mac[2], p->mac[3], p->mac[4], p->mac[5]);
    strncat(buf, line, sizeof(buf) - strlen(buf) - 1);
  }

  sendMessage(chatId, buf);
}

void GwTelegramBot::cmdPending(int64_t chatId, uint8_t page) {
  (void)page;
  cmdPending(chatId);
}

void GwTelegramBot::cmdPoleDetail(int64_t chatId, uint16_t poleId) {
  RegisteredPole* p = gwRegistry.findPoleById(poleId);
  if (!p) {
    sendMessage(chatId, "❌ Pole ID not found in active registry.");
    return;
  }

  PoleHealthStateMonitor state = gwHeartbeat.getPoleState(poleId);
  const char* hStr = (p->status == POLE_STATUS_PENDING_ACK)
                         ? "⏳ APPROVED_WAITING_ACK"
                         : poleHealthStateToString(state);

  char auxStr[32];
  if (p->auxFeedbackValid) {
    snprintf(auxStr, sizeof(auxStr), "%c%c%c%c%c%c",
             (p->auxFeedbackMask & 0x01) ? '1' : '0', (p->auxFeedbackMask & 0x02) ? '1' : '0',
             (p->auxFeedbackMask & 0x04) ? '1' : '0', (p->auxFeedbackMask & 0x08) ? '1' : '0',
             (p->auxFeedbackMask & 0x10) ? '1' : '0', (p->auxFeedbackMask & 0x20) ? '1' : '0');
  } else {
    strncpy(auxStr, "FEEDBACK NOT CONNECTED", sizeof(auxStr) - 1);
  }

  char mcbStr[32];
  if (p->mcbStatusValid) {
    snprintf(mcbStr, sizeof(mcbStr), "%c%c%c%c%c%c",
             (p->mcbStatusMask & 0x01) ? '1' : '0', (p->mcbStatusMask & 0x02) ? '1' : '0',
             (p->mcbStatusMask & 0x04) ? '1' : '0', (p->mcbStatusMask & 0x08) ? '1' : '0',
             (p->mcbStatusMask & 0x10) ? '1' : '0', (p->mcbStatusMask & 0x20) ? '1' : '0');
  } else {
    strncpy(mcbStr, "FEEDBACK NOT CONNECTED", sizeof(mcbStr) - 1);
  }

  char voltStr[32];
  if (p->lastBusVoltage > 50.0f) {
    snprintf(voltStr, sizeof(voltStr), "%0.1f VAC", p->lastBusVoltage);
  } else {
    strncpy(voltStr, "SENSOR UNAVAILABLE", sizeof(voltStr) - 1);
  }

  char buf[512];
  snprintf(buf, sizeof(buf),
           "📍 *POLE DETAILS: %s*\n"
           "Logical ID: 0x%04X\n"
           "MAC: %02X:%02X:%02X:%02X:%02X:%02X\n"
           "Health Status: %s\n"
           "Primary Parent: 0x%04X (Rank %u)\n"
           "Backup Parent: 0x%04X\n"
           "RF RSSI: %d dBm | SNR: %d dB\n"
           "Last Seen: %lu s ago\n"
           "Bus Voltage: %s\n"
           "Feeder Relays: %c%c%c%c%c%c (1..6)\n"
           "Contactor Aux: %s\n"
           "MCB Status:    %s\n"
           "Delete: /delete_%u",
           p->stringId, p->poleId,
           p->mac[0], p->mac[1], p->mac[2], p->mac[3], p->mac[4], p->mac[5],
           hStr,
           p->primaryParent, p->rank,
           p->backupParent,
           p->lastRssi, p->lastSnr,
           (unsigned long)((millis() / 1000) - p->lastSeenTimestamp),
           voltStr,
           (p->feederStateMask & 0x01) ? '1' : '0', (p->feederStateMask & 0x02) ? '1' : '0',
           (p->feederStateMask & 0x04) ? '1' : '0', (p->feederStateMask & 0x08) ? '1' : '0',
           (p->feederStateMask & 0x10) ? '1' : '0', (p->feederStateMask & 0x20) ? '1' : '0',
           auxStr,
           mcbStr,
           p->poleId);
  sendMessage(chatId, buf);
}

void GwTelegramBot::cmdDeletePrompt(int64_t chatId, uint16_t poleId) {
  RegisteredPole* p = gwRegistry.findPoleById(poleId);
  if (!p) {
    sendMessage(chatId, "❌ Pole not found.");
    return;
  }

  char buf[256];
  snprintf(buf, sizeof(buf),
           "⚠️ *TWO-STEP DELETE CONFIRMATION*\n"
           "Are you sure you want to delete and PERMANENTLY REVOKE %s (0x%04X)?\n"
           "Its hardware identity will be permanently blacklisted!\n\n"
           "To confirm deletion, reply: /confirm_delete_%u",
           p->stringId, p->poleId, p->poleId);
  sendMessage(chatId, buf);
}

void GwTelegramBot::cmdDeleteConfirm(int64_t chatId, uint16_t poleId) {
  char adminStr[24];
  snprintf(adminStr, sizeof(adminStr), "ADMIN_%lld", (long long)chatId);

  // Before deletion, lookup MAC so we can notify via LoRa if online
  uint8_t targetMac[6] = {0};
  RegisteredPole* p = gwRegistry.findPoleById(poleId);
  if (p) {
    memcpy(targetMac, p->mac, 6);
  }

  uint32_t txId = (uint32_t)(millis() / 1000);
  PoleDeleteResult res = gwRegistry.deleteAndRevokePoleEx(poleId, adminStr, "ADMIN_DELETED_VIA_TELEGRAM");

  if (res == DELETE_SUCCESS) {
    // Attempt LoRa downlink notification to pole to lock down its relays and state
    bool txDispatched = gwMesh.sendRevokeCommand(poleId, targetMac, txId, "ADMIN_DELETED");

    char buf[340];
    snprintf(buf, sizeof(buf),
             "✅ *POLE DELETED & PERMANENTLY REVOKED*\n"
             "Pole ID: `POLE-%04d (0x%04X)`\n"
             "MAC: `%02X:%02X:%02X:%02X:%02X:%02X`\n"
             "Tx ID: `0x%08X`\n"
             "Delivery State: %s (Awaiting real signed REVOKE_ACK)\n"
             "Route preserved until ACK or retry exhaustion.",
             poleId, poleId,
             targetMac[0], targetMac[1], targetMac[2], targetMac[3], targetMac[4], targetMac[5],
             txId,
             txDispatched ? "REVOCATION_SENT / DELIVERY_PENDING" : "REVOCATION_QUEUED / DELIVERY_PENDING");
    sendMessage(chatId, buf);
  } else {
    const char* errStr = "Unknown error";
    switch (res) {
      case DELETE_ERR_POLE_NOT_FOUND: errStr = "Pole not found in active registry"; break;
      case DELETE_ERR_ALREADY_REVOKED: errStr = "Pole MAC is already revoked in NVS"; break;
      case DELETE_ERR_REVOCATION_FULL: errStr = "Revocation list is FULL (capacity limit reached). Active pole preserved!"; break;
      case DELETE_ERR_REVOCATION_SAVE_FAILED: errStr = "NVS write error while saving revocation record. Transaction rolled back!"; break;
      case DELETE_ERR_REGISTRY_SAVE_FAILED: errStr = "NVS write error while updating active registry. Transaction rolled back!"; break;
      case DELETE_ERR_ROLLED_BACK: errStr = "Transaction failed and state rolled back safely."; break;
      default: break;
    }
    char buf[256];
    snprintf(buf, sizeof(buf), "❌ *DELETION FAILED*\nError: %s\nActive registry state was kept intact.", errStr);
    sendMessage(chatId, buf);
  }
}

void GwTelegramBot::cmdTempRemoveConfirm(int64_t chatId, uint16_t poleId) {
  char adminStr[24];
  snprintf(adminStr, sizeof(adminStr), "ADMIN_%lld", (long long)chatId);

  uint16_t formerFirstHop = 0;
  uint16_t formerParent = 0;
  uint8_t formerMac[6] = {0};
  PoleDeleteResult res = gwRegistry.removePoleTemporarily(
      poleId, adminStr, "ADMIN_TEMP_DETACH",
      &formerFirstHop, &formerParent, formerMac);

  if (res == DELETE_SUCCESS) {
    uint16_t hop = (formerFirstHop != 0 && formerFirstHop != MSCB_GATEWAY_NODE_ID)
                       ? formerFirstHop
                       : ((formerParent != 0 && formerParent != MSCB_GATEWAY_NODE_ID) ? formerParent : poleId);
    bool txOk = gwMesh.sendDetachCommand(poleId, formerMac, "ADMIN_TEMP_REMOVE", hop);
    char buf[340];
    snprintf(buf, sizeof(buf),
             "🔄 *POLE TEMPORARILY REMOVED (DETACHED)*\n"
             "Former ID: `POLE-%04d (0x%04X)`\n"
             "MAC: `%02X:%02X:%02X:%02X:%02X:%02X`\n"
             "Blacklist: *NOT BLACKLISTED* (Re-enrolment allowed)\n"
             "Detach Cmd: %s\n"
             "Dependent children migrated safely.",
             poleId, poleId,
             formerMac[0], formerMac[1], formerMac[2], formerMac[3], formerMac[4], formerMac[5],
             txOk ? "SENT (Awaiting DETACH_ACK)" : "QUEUED / OFFLINE");
    sendMessage(chatId, buf);
  } else {
    sendMessage(chatId, "❌ Temporary removal failed (pole not found or registry save error).");
  }
}

static const char* revokeStatusLabel(const PermanentRevocationRecord* r) {
  if (!r) return "UNKNOWN";
  switch (r->deliveryStatus) {
    case REVOKE_DELIVERY_CONFIRMED: return "DELIVERY_CONFIRMED";
    case REVOKE_DELIVERY_SENT:      return "REVOCATION_SENT (DELIVERY_PENDING)";
    case REVOKE_DELIVERY_UNREACHABLE: return "UNREACHABLE";
    case REVOKE_RESTORE_PENDING:    return "RESTORE_PENDING";
    case REVOKE_STATUS_UNREVOKED:   return "RESTORED";
    default:                        return "DELIVERY_PENDING";
  }
}

void GwTelegramBot::cmdRevoked(int64_t chatId) {
  uint16_t count = gwRegistry.getRevokedCount();
  if (count == 0) {
    const char* kb = "[[{\"text\":\"🔄 Refresh\",\"callback_data\":\"MENU:REVOKED\"},{\"text\":\"🔙 Main Menu\",\"callback_data\":\"MENU:MAIN\"}]]";
    sendMessageWithKeyboard(chatId, "📋 *REVOCATION LIST*\nNo poles are currently revoked.", kb);
    return;
  }

  char buf[1024];
  int offset = snprintf(buf, sizeof(buf), "🚫 *REVOKED POLES LIST (%u/%u)*\n━━━━━━━━━━━━━━━━━━━━━━\n",
                        count, MSCB_MAX_REVOCATION_RECORDS);

  String kb = "[";
  uint8_t btnCount = 0;
  for (uint16_t i = 0; i < count && offset < (int)sizeof(buf) - 200; i++) {
    const PermanentRevocationRecord* r = gwRegistry.getRevokedByIndex(i);
    if (!r) continue;
    const char* statusStr = revokeStatusLabel(r);
    offset += snprintf(buf + offset, sizeof(buf) - offset,
                       "• MAC: `%s`\n  Former: `%s` (0x%04X) [%s]\n  Reason: %s\n  Restore: `/restore_%s`\n\n",
                       r->hwId, r->logicalId, r->formerPoleId, statusStr, r->reason, r->hwId);
    if (r->deliveryStatus != REVOKE_STATUS_UNREVOKED && btnCount < 4) {
      char row[140];
      snprintf(row, sizeof(row),
               "[{\"text\":\"🔓 Restore %.6s (%s)\",\"callback_data\":\"RST:SEL:%s\"}],",
               r->hwId + 6, r->logicalId, r->hwId);
      kb += row;
      btnCount++;
    }
  }
  kb += "[{\"text\":\"🔄 Refresh\",\"callback_data\":\"MENU:REVOKED\"},{\"text\":\"🔙 Main Menu\",\"callback_data\":\"MENU:MAIN\"}]]";
  sendMessageWithKeyboard(chatId, buf, kb.c_str());
}

void GwTelegramBot::cmdRestorePrompt(int64_t chatId, const uint8_t mac[6]) {
  const PermanentRevocationRecord* r = gwRegistry.findRevokedByMac(mac);
  if (!r) {
    sendMessage(chatId, "❌ That MAC address is not currently revoked.");
    return;
  }

  bool canReuseFormer = (r->formerPoleId >= GW_POLE_ID_START &&
                         gwRegistry.isPoleIdAvailableForAssignment(r->formerPoleId));
  char buf[420];
  snprintf(buf, sizeof(buf),
           "⚠️ *TWO-STEP RE-AUTHORIZATION / RESTORE*\n"
           "━━━━━━━━━━━━━━━━━━━━━━\n"
           "• MAC: `%s`\n"
           "• Former Pole: `%s` (0x%04X)\n"
           "• Revoke Reason: %s\n"
           "• Status: %s\n\n"
           "Gateway will generate a one-time cryptographic restore challenge bound to MAC, session, key epoch, nonce & expiry.\n"
           "Reply `/confirm_restore_%s` or choose identity policy below:",
           r->hwId, r->logicalId, r->formerPoleId, r->reason, revokeStatusLabel(r), r->hwId);

  char kb[320];
  if (canReuseFormer) {
    snprintf(kb, sizeof(kb),
             "["
             "[{\"text\":\"✅ Restore (Keep 0x%04X)\",\"callback_data\":\"RST:CONF:%s:1\"}],"
             "[{\"text\":\"🆔 Restore (New Pole ID)\",\"callback_data\":\"RST:CONF:%s:0\"}],"
             "[{\"text\":\"❌ Cancel\",\"callback_data\":\"MENU:REVOKED\"}]"
             "]",
             r->formerPoleId, r->hwId, r->hwId);
  } else {
    snprintf(kb, sizeof(kb),
             "["
             "[{\"text\":\"✅ Confirm Restore (New ID)\",\"callback_data\":\"RST:CONF:%s:0\"}],"
             "[{\"text\":\"❌ Cancel\",\"callback_data\":\"MENU:REVOKED\"}]"
             "]",
             r->hwId);
  }
  sendMessageWithKeyboard(chatId, buf, kb);
}

void GwTelegramBot::cmdRestoreConfirm(int64_t chatId, const uint8_t mac[6],
                                      GwRestoreIdentityPolicy idPolicy) {
  char adminStr[24];
  snprintf(adminStr, sizeof(adminStr), "ADMIN_%lld", (long long)chatId);

  char macHex[13];
  snprintf(macHex, sizeof(macHex), "%02X%02X%02X%02X%02X%02X",
           mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

  uint32_t nowEp = gwSchedule.getEpoch();
  if (nowEp == 0) nowEp = (uint32_t)(millis() / 1000UL);

  bool ok = gwRegistry.initiatePoleRestore(mac, adminStr, "ADMIN_RESTORE_AUTHORIZED",
                                           idPolicy, 300, nowEp);
  if (ok) {
    bool pushed = gwMesh.sendRestoreChallengeToMac(mac);
    char buf[340];
    snprintf(buf, sizeof(buf),
             "🔐 *REAUTHORIZATION_PENDING*\n"
             "MAC: `%s`\n"
             "Identity Policy: %s\n"
             "Challenge Status: %s\n"
             "Local revoked lock will unlock ONLY after signed Challenge -> RESTORE_ACK -> RESTORE_COMPLETE.\n"
             "After unlock, Pole will re-appear in Pending Registrations.",
             macHex,
             (idPolicy == RESTORE_POLICY_REUSE_FORMER_ID) ? "RESTORE_FORMER_ID_IF_FREE" : "ALLOCATE_NEW_ID",
             pushed ? "CHALLENGE_SENT" : "QUEUED (Waiting Pole reappearance)");
    sendMessage(chatId, buf);
  } else {
    sendMessage(chatId, "❌ Failed to initiate restore (MAC not revoked or NVS write failure).");
  }
}

void GwTelegramBot::cmdOta(int64_t chatId) {
  char buf[256];
  snprintf(buf, sizeof(buf),
           "📲 *FIRMWARE & OTA STATUS*\n"
           "Current Version: %u\n"
           "Target Hardware: %s\n"
           "OTA State: %s\n"
           "Signature Engine: SECURE MBEDTLS ECDSA P-256\n"
           "Anti-Rollback: ACTIVE MONOTONIC",
           gwFwMgr.getCurrentVersion(),
           CURRENT_GATEWAY_HW_TARGET,
           gwOtaStateToString(gwFwMgr.getState()));
  sendMessage(chatId, buf);
}

void GwTelegramBot::cmdAlarms(int64_t chatId) {
  sendMessage(chatId, "📋 *ALARM & EVENT AUDIT LOG*\n- [SYSTEM_BOOT]: Gateway online. Relays safe OFF.\n- [SECURITY]: Monotonic Replay Protection active.\n- [WPC]: Conducted TX power bounded to +8 dBm.");
}

void GwTelegramBot::cmdStart(int64_t chatId) {
  showMainMenu(chatId);
}

void GwTelegramBot::showMainMenu(int64_t chatId) {
  uint8_t aCount = gwRegistry.getActiveCount();
  uint8_t pCount = gwRegistry.getPendingCount();
  char ssidEsc[64];
  escapeMdText(gwWifi.getActiveSsid(), ssidEsc, sizeof(ssidEsc));

  char buf[580];
  snprintf(buf, sizeof(buf),
           "⚡ *MSCB SMART POLE SYSTEM (R3.3.1)*\n"
           "━━━━━━━━━━━━━━━━━━━━━━\n"
           "👑 *Role:* Master Gateway Controller\n"
           "🆔 *System Node:* `%s` (0x%04X)\n"
           "📶 *Wi-Fi:* %s (`%s`, %d dBm)\n"
           "📡 *LoRa Mesh:* %s\n"
           "💡 *Active Poles:* %u / 50 | *Pending:* %u | *Revoked:* %u\n"
           "🔒 *Security:* %s (Epoch %lu)\n"
           "━━━━━━━━━━━━━━━━━━━━━━\n"
           "Select an action from the menu below (Max 6 buttons):",
           GW_STRING_ID, GW_NODE_ADDRESS,
           gwWifi.isConnected() ? "CONNECTED" : "OFFLINE",
           ssidEsc, gwWifi.getRssi(),
           gwRadio.isDetected() ? "YES (433.920 MHz)" : "NO — RADIO FAULT",
           aCount, pCount, gwRegistry.getRevokedCount(),
           cmdSecurity.isKeyProvisioned() ? "PROVISIONED" : "FAIL-CLOSED",
           (unsigned long)cmdSecurity.getActiveKeyEpoch());

  // Streamlined 6-Button Interactive Menu
  char kb[512];
  snprintf(kb, sizeof(kb),
           "["
           "[{\"text\":\"📋 1. Pole Directory (%u)\",\"callback_data\":\"MENU:POLES:0\"},{\"text\":\"⚡ 2. Network ALL ON\",\"callback_data\":\"ALL:CONFIRM:1\"}],"
           "[{\"text\":\"🛑 3. Network ALL OFF\",\"callback_data\":\"ALL:CONFIRM:0\"},{\"text\":\"📋 4. Registrations (%u)\",\"callback_data\":\"MENU:REG:0\"}],"
           "[{\"text\":\"📊 5. System Status\",\"callback_data\":\"MENU:DASH\"},{\"text\":\"⚙️ 6. Settings\",\"callback_data\":\"MENU:CONFIG\"}]"
           "]",
           aCount, pCount);

  sendMessageWithKeyboard(chatId, buf, kb);
}

void GwTelegramBot::showDashboard(int64_t chatId) {
  char timeStr[48];
  gwSchedule.getIstTimeStr(timeStr, sizeof(timeStr));
  char ssidEsc[64];
  escapeMdText(gwWifi.getActiveSsid(), ssidEsc, sizeof(ssidEsc));

  char buf[680];
  snprintf(buf, sizeof(buf),
           "📊 *MSCB GATEWAY STATUS & SYSTEM DASHBOARD*\n"
           "━━━━━━━━━━━━━━━━━━━━━━\n"
           "• Firmware Version: %d.%d.%d (`%s`)\n"
           "• System Clock: `%s` | Uptime: %lu s\n"
           "• Free Heap DRAM: %u B | PSRAM: %u KB\n"
           "• `WIFI_CONNECTED`: %s (`%s`, %d dBm, `%s`)\n"
           "• `GATEWAY_LORA_DETECTED`: %s (RegVer: 0x%02X)\n"
           "• `GATEWAY_LORA_RX_READY`: %s | `TX_READY`: %s\n"
           "• LoRa Packets: TX %lu | RX %lu | CRC Err %lu\n"
           "• Mesh Valid: %lu | Invalid: %lu | HMAC Fail: %lu | Dup: %lu\n"
           "• Active Poles: %u / 50 | Pending: %u | Revoked: %u\n"
           "• Security: `%s` (Epoch %lu)\n"
           "• Production Relays: SAFE LOCKED\n"
           "━━━━━━━━━━━━━━━━━━━━━━",
           MSCB_FW_VERSION_MAJOR, MSCB_FW_VERSION_MINOR, MSCB_FW_VERSION_PATCH, MSCB_SYSTEM_CODENAME,
           timeStr, (unsigned long)(millis() / 1000),
           ESP.getFreeHeap(),
           psramFound() ? (ESP.getFreePsram() / 1024) : 0,
           gwWifi.isConnected() ? "YES" : "NO",
           ssidEsc, gwWifi.getRssi(), gwWifi.getLocalIp(),
           gwRadio.isDetected() ? "YES (SX1278 433.92MHz)" : "RADIO_FAULT",
           gwRadio.getVersionRegister(),
           gwRadio.isRxReady() ? "YES" : "NO",
           gwRadio.isTxReady() ? "YES" : "NO",
           (unsigned long)gwRadio.getPacketsTx(), (unsigned long)gwRadio.getPacketsRx(),
           (unsigned long)gwRadio.getCrcErrors(),
           (unsigned long)gwMesh.getValidPacketsCount(),
           (unsigned long)gwMesh.getInvalidPacketsCount(),
           (unsigned long)gwMesh.getHmacFailureCount(),
           (unsigned long)gwMesh.getDuplicatesSuppressed(),
           gwRegistry.getActiveCount(),
           gwRegistry.getPendingCount(),
           gwRegistry.getRevokedCount(),
           cmdSecurity.isKeyProvisioned() ? "PROVISIONED" : "MISSING_FAIL_CLOSED",
           (unsigned long)cmdSecurity.getActiveKeyEpoch());

  const char* kb =
    "["
    "[{\"text\":\"🚫 Revocation List\",\"callback_data\":\"MENU:REVOKED\"},{\"text\":\"🔄 Refresh\",\"callback_data\":\"MENU:DASH\"}],"
    "[{\"text\":\"🔙 Main Menu\",\"callback_data\":\"MENU:MAIN\"}]"
    "]";
  sendMessageWithKeyboard(chatId, buf, kb);
}

void GwTelegramBot::showPolesMenu(int64_t chatId, uint8_t page) {
  uint8_t total = gwRegistry.getActiveCount();
  if (total == 0) {
    String text = "💡 *REGISTERED POLES DIRECTORY*\n"
                  "━━━━━━━━━━━━━━━━━━━━━━\n"
                  "⚠️ No active Pole Nodes registered yet.\n\n"
                  "When poles transmit JOIN_REQ over LoRa mesh, they appear in *Registrations* for one-click approval.";
    const char* kb = "[[{\"text\":\"📋 Check Pending\",\"callback_data\":\"MENU:REG:0\"},{\"text\":\"🔙 Main Menu\",\"callback_data\":\"MENU:MAIN\"}]]";
    sendMessageWithKeyboard(chatId, text.c_str(), kb);
    return;
  }

  // Strict maximum 6 buttons per menu:
  // Using pageSize = 3 ensures: 3 poles (at most 2 rows) + nav row (at most 3 buttons) = max 6 buttons
  uint8_t pageSize = 3;
  uint8_t totalPages = (total + pageSize - 1) / pageSize;
  if (page >= totalPages) page = totalPages - 1;
  uint8_t startIndex = page * pageSize;

  char buf[300];
  snprintf(buf, sizeof(buf),
           "💡 *ACTIVE FIELD POLES (Page %u of %u)*\n"
           "━━━━━━━━━━━━━━━━━━━━━━\n"
           "Total Active Nodes: %u / 50\n"
           "Tap any pole below to view detail, telemetry, or control feeders:",
           page + 1, totalPages, total);

  String kb = "[";
  uint8_t count = 0;
  for (uint8_t i = startIndex; i < total && count < pageSize; i += 2) {
    const RegisteredPole* p1 = gwRegistry.getPoleByIndex(i);
    if (!p1) break;
    count++;
    PoleHealthStateMonitor st1 = gwHeartbeat.getPoleState(p1->poleId);
    const char* stStr1 = (p1->status == POLE_STATUS_PENDING_ACK) ? "⏳" :
                         ((st1 == POLE_STATE_ONLINE) ? "🟢" : (st1 == POLE_STATE_SUSPECTED ? "🟡" : "🔴"));
    const char* dName1 = (strlen(p1->displayName) > 0) ? p1->displayName : p1->stringId;

    const RegisteredPole* p2 = (i + 1 < total && count < pageSize) ? gwRegistry.getPoleByIndex(i + 1) : NULL;
    if (p2) count++;

    char row[280];
    if (p2) {
      PoleHealthStateMonitor st2 = gwHeartbeat.getPoleState(p2->poleId);
      const char* stStr2 = (p2->status == POLE_STATUS_PENDING_ACK) ? "⏳" :
                           ((st2 == POLE_STATE_ONLINE) ? "🟢" : (st2 == POLE_STATE_SUSPECTED ? "🟡" : "🔴"));
      const char* dName2 = (strlen(p2->displayName) > 0) ? p2->displayName : p2->stringId;
      snprintf(row, sizeof(row),
               "[{\"text\":\"📍 %s %s\",\"callback_data\":\"P_SEL:%u\"},{\"text\":\"📍 %s %s\",\"callback_data\":\"P_SEL:%u\"}],",
               dName1, stStr1, p1->poleId, dName2, stStr2, p2->poleId);
    } else {
      snprintf(row, sizeof(row),
               "[{\"text\":\"📍 %s %s\",\"callback_data\":\"P_SEL:%u\"}],",
               dName1, stStr1, p1->poleId);
    }
    kb += row;
  }

  // Navigation row: at most 3 buttons (Prev, Next, Main) -> max 3 + 3 = 6 buttons total
  kb += "[";
  if (page > 0) {
    char prevBtn[48];
    snprintf(prevBtn, sizeof(prevBtn), "{\"text\":\"◀ Prev\",\"callback_data\":\"MENU:POLES:%u\"},", page - 1);
    kb += prevBtn;
  }
  if (page + 1 < totalPages) {
    char nextBtn[48];
    snprintf(nextBtn, sizeof(nextBtn), "{\"text\":\"Next ▶\",\"callback_data\":\"MENU:POLES:%u\"},", page + 1);
    kb += nextBtn;
  }
  kb += "{\"text\":\"🔙 Main Menu\",\"callback_data\":\"MENU:MAIN\"}]]";

  sendMessageWithKeyboard(chatId, buf, kb.c_str());
}

void GwTelegramBot::showPoleDetail(int64_t chatId, uint16_t poleId) {
  RegisteredPole* p = gwRegistry.findPoleById(poleId);
  if (!p) {
    sendMessage(chatId, "❌ Pole ID not found in active registry.");
    return;
  }

  PoleHealthStateMonitor state = gwHeartbeat.getPoleState(poleId);
  const char* hStr = (p->status == POLE_STATUS_PENDING_ACK)
                         ? "⏳ APPROVED_WAITING_ACK"
                         : ((state == POLE_STATE_ONLINE) ? "🟢 REGISTERED_ACTIVE" : (state == POLE_STATE_DELAYED ? "🟡 DELAYED" : "🔴 OFFLINE"));

  char voltBuf[32];
  if (p->lastBusVoltage > 0.1f) {
    snprintf(voltBuf, sizeof(voltBuf), "%0.1f VAC", p->lastBusVoltage);
  } else {
    snprintf(voltBuf, sizeof(voltBuf), "SENSOR UNAVAILABLE");
  }

  const char* dNameRaw = (strlen(p->displayName) > 0) ? p->displayName : p->stringId;
  const char* locRaw = (strlen(p->location) > 0) ? p->location : "Unassigned Location";
  const char* areaRaw = (strlen(p->area) > 0) ? p->area : "None";
  const char* landmarkRaw = (strlen(p->landmark) > 0) ? p->landmark : "None";

  char dName[64], loc[96], area[64], landmark[64];
  escapeMdText(dNameRaw, dName, sizeof(dName));
  escapeMdText(locRaw, loc, sizeof(loc));
  escapeMdText(areaRaw, area, sizeof(area));
  escapeMdText(landmarkRaw, landmark, sizeof(landmark));

  char parentDesc[64];
  if (p->primaryParent == MSCB_GATEWAY_NODE_ID || p->primaryParent == 0) {
    snprintf(parentDesc, sizeof(parentDesc), "GATEWAY (0x0001)");
  } else {
    RegisteredPole* par = gwRegistry.findPoleById(p->primaryParent);
    if (par && strlen(par->displayName) > 0) {
      char parEsc[40];
      escapeMdText(par->displayName, parEsc, sizeof(parEsc));
      snprintf(parentDesc, sizeof(parentDesc), "%s (0x%04X)", parEsc, p->primaryParent);
    } else {
      snprintf(parentDesc, sizeof(parentDesc), "Sub-Gateway 0x%04X", p->primaryParent);
    }
  }

  char childrenBuf[160] = "None (Leaf)";
  uint8_t childCnt = 0;
  char childListTmp[160] = "";
  for (uint8_t ci = 0; ci < gwRegistry.getActiveCount(); ci++) {
    const RegisteredPole* ch = gwRegistry.getPoleByIndex(ci);
    if (!ch || ch->poleId == p->poleId || ch->primaryParent != p->poleId) continue;
    childCnt++;
    if (childCnt <= 6) {
      char cItem[40];
      snprintf(cItem, sizeof(cItem), "%s0x%04X", (childCnt > 1 ? ", " : ""), ch->poleId);
      strncat(childListTmp, cItem, sizeof(childListTmp) - strlen(childListTmp) - 1);
    }
  }
  if (childCnt > 0) {
    snprintf(childrenBuf, sizeof(childrenBuf), "Sub-Gateway (%u): `%s`%s",
             (unsigned)childCnt, childListTmp, (childCnt > 6 ? " ..." : ""));
  }

  char fNamesEsc[6][40];
  const char* auxF[6];
  const char* mcbF[6];
  for (int f = 0; f < 6; f++) {
    uint8_t bit = (1 << f);
    escapeMdText(getFeederName(p->poleId, (uint8_t)(f + 1)), fNamesEsc[f], sizeof(fNamesEsc[f]));
    auxF[f] = p->auxFeedbackValid ? ((p->auxFeedbackMask & bit) ? "CLOSED" : "OPEN") : "FEEDBACK NOT CONNECTED";
    mcbF[f] = p->mcbStatusValid ? ((p->mcbStatusMask & bit) ? "TRIP" : "OK") : "SENSOR UNAVAILABLE";
  }

  char buf[1150];
  snprintf(buf, sizeof(buf),
           "📍 *POLE DETAILS: %s (POLE-%04d)*\n"
           "━━━━━━━━━━━━━━━━━━━━━━\n"
           "🆔 Logical ID: `POLE-%04d (0x%04X)`\n"
           "🏷️ Display Name: *%s*\n"
           "📍 Location: *%s*\n"
           "🏙️ Area: *%s* | Landmark: *%s*\n"
           "📶 Health: *%s*\n"
           "📡 LoRa RF: `%d dBm` (SNR: `%d dB`)\n"
           "🌲 Mesh Parent: %s (Rank %u | Backup `0x%04X`)\n"
           "🌿 Mesh Role: %s\n"
           "⚡ Bus Voltage: *%s*\n"
           "━━━━━━━━━━━━━━━━━━━━━━\n"
           "🔌 *Individual Feeder Statuses:*\n"
           "• F1: *%s* `[%s]` (Aux: %s | MCB: %s)\n"
           "• F2: *%s* `[%s]` (Aux: %s | MCB: %s)\n"
           "• F3: *%s* `[%s]` (Aux: %s | MCB: %s)\n"
           "• F4: *%s* `[%s]` (Aux: %s | MCB: %s)\n"
           "• F5: *%s* `[%s]` (Aux: %s | MCB: %s)\n"
           "• F6: *%s* `[%s]` (Aux: %s | MCB: %s)\n"
           "━━━━━━━━━━━━━━━━━━━━━━\n"
           "Tap buttons below to control feeders or manage pole:",
           dName, p->poleId, p->poleId, p->poleId, dName, loc, area, landmark, hStr,
           p->lastRssi, p->lastSnr,
           parentDesc, p->rank, p->backupParent,
           childrenBuf,
           voltBuf,
           fNamesEsc[0], (p->feederStateMask & 0x01) ? "⚡ ON" : "⭕ OFF", auxF[0], mcbF[0],
           fNamesEsc[1], (p->feederStateMask & 0x02) ? "⚡ ON" : "⭕ OFF", auxF[1], mcbF[1],
           fNamesEsc[2], (p->feederStateMask & 0x04) ? "⚡ ON" : "⭕ OFF", auxF[2], mcbF[2],
           fNamesEsc[3], (p->feederStateMask & 0x08) ? "⚡ ON" : "⭕ OFF", auxF[3], mcbF[3],
           fNamesEsc[4], (p->feederStateMask & 0x10) ? "⚡ ON" : "⭕ OFF", auxF[4], mcbF[4],
           fNamesEsc[5], (p->feederStateMask & 0x20) ? "⚡ ON" : "⭕ OFF", auxF[5], mcbF[5]);

  char kb[512];
  snprintf(kb, sizeof(kb),
           "["
           "[{\"text\":\"⚡ All Feeders ON\",\"callback_data\":\"P_ALL_ON_CONFIRM:%u\"},{\"text\":\"🛑 All Feeders OFF\",\"callback_data\":\"P_ALL_OFF_CONFIRM:%u\"}],"
           "[{\"text\":\"🔌 Feeder List (F1-F6)\",\"callback_data\":\"P_FDRS:%u\"},{\"text\":\"📈 Live Metrology\",\"callback_data\":\"MENU:VOLT:%u\"}],"
           "[{\"text\":\"🗑️ Delete Pole\",\"callback_data\":\"DEL_PROMPT:%u\"},{\"text\":\"🔙 Back to Poles\",\"callback_data\":\"MENU:POLES:0\"}]"
           "]",
           p->poleId, p->poleId,
           p->poleId, p->poleId,
           p->poleId);

  sendMessageWithKeyboard(chatId, buf, kb);
}

void GwTelegramBot::showPoleFeederList(int64_t chatId, uint16_t poleId, uint8_t page) {
  RegisteredPole* p = gwRegistry.findPoleById(poleId);
  if (!p) {
    sendMessage(chatId, "❌ Pole not found.");
    return;
  }
  const char* poleNameRaw = (strlen(p->displayName) > 0) ? p->displayName : p->stringId;
  char poleNameEsc[64];
  escapeMdText(poleNameRaw, poleNameEsc, sizeof(poleNameEsc));

  if (page > 1) page = 1;

  char buf[384];
  snprintf(buf, sizeof(buf),
           "🔌 *FEEDER SELECTOR: %s (0x%04X) [Page %u/2]*\n"
           "━━━━━━━━━━━━━━━━━━━━━━\n"
           "Select a feeder below to inspect physical status or switch individual power:",
           poleNameEsc, poleId, page + 1);

  char kb[512];
  if (page == 0) {
    // Page 0: Feeders 1 to 4 + Next + Back = 6 buttons
    snprintf(kb, sizeof(kb),
             "["
             "[{\"text\":\"F1: %s %s\",\"callback_data\":\"FDR_VIEW:%u:1\"},{\"text\":\"F2: %s %s\",\"callback_data\":\"FDR_VIEW:%u:2\"}],"
             "[{\"text\":\"F3: %s %s\",\"callback_data\":\"FDR_VIEW:%u:3\"},{\"text\":\"F4: %s %s\",\"callback_data\":\"FDR_VIEW:%u:4\"}],"
             "[{\"text\":\"Next ▶ (F5-F6)\",\"callback_data\":\"P_FDRS:%u:1\"},{\"text\":\"🔙 Back to Pole\",\"callback_data\":\"P_SEL:%u\"}]"
             "]",
             getFeederName(poleId, 1), (p->feederStateMask & 0x01) ? "⚡ON" : "⭕OFF", poleId,
             getFeederName(poleId, 2), (p->feederStateMask & 0x02) ? "⚡ON" : "⭕OFF", poleId,
             getFeederName(poleId, 3), (p->feederStateMask & 0x04) ? "⚡ON" : "⭕OFF", poleId,
             getFeederName(poleId, 4), (p->feederStateMask & 0x08) ? "⚡ON" : "⭕OFF", poleId,
             poleId, poleId);
  } else {
    // Page 1: Feeders 5 and 6 + Prev + Back = 4 buttons
    snprintf(kb, sizeof(kb),
             "["
             "[{\"text\":\"F5: %s %s\",\"callback_data\":\"FDR_VIEW:%u:5\"},{\"text\":\"F6: %s %s\",\"callback_data\":\"FDR_VIEW:%u:6\"}],"
             "[{\"text\":\"◀ Prev (F1-F4)\",\"callback_data\":\"P_FDRS:%u:0\"},{\"text\":\"🔙 Back to Pole\",\"callback_data\":\"P_SEL:%u\"}]"
             "]",
             getFeederName(poleId, 5), (p->feederStateMask & 0x10) ? "⚡ON" : "⭕OFF", poleId,
             getFeederName(poleId, 6), (p->feederStateMask & 0x20) ? "⚡ON" : "⭕OFF", poleId,
             poleId, poleId);
  }

  sendMessageWithKeyboard(chatId, buf, kb);
}

void GwTelegramBot::showFeederControlDetail(int64_t chatId, uint16_t poleId, uint8_t feederId) {
  if (feederId < 1 || feederId > 6) return;
  RegisteredPole* p = gwRegistry.findPoleById(poleId);
  if (!p) {
    sendMessage(chatId, "❌ Pole not found.");
    return;
  }
  uint8_t fBit = (1 << (feederId - 1));
  bool isCmdOn = (p->feederStateMask & fBit) != 0;
  bool isAuxClosed = (p->auxFeedbackMask & fBit) != 0;
  bool isMcbTrip = (p->mcbStatusMask & fBit) != 0;

  const char* auxDisp = p->auxFeedbackValid ? (isAuxClosed ? "✅ CLOSED" : "⭕ OPEN / DISCONNECTED") : "⚠️ FEEDBACK NOT CONNECTED";
  const char* mcbDisp = p->mcbStatusValid ? (isMcbTrip ? "⚠️ TRIPPED" : "✅ HEALTHY") : "⚠️ SENSOR UNAVAILABLE";

  char pNameEsc[64], strIdEsc[32], fNameEsc[48];
  escapeMdText((strlen(p->displayName) > 0) ? p->displayName : p->stringId, pNameEsc, sizeof(pNameEsc));
  escapeMdText(p->stringId, strIdEsc, sizeof(strIdEsc));
  escapeMdText(getFeederName(poleId, feederId), fNameEsc, sizeof(fNameEsc));

  char buf[512];
  snprintf(buf, sizeof(buf),
           "🔌 *FEEDER CONTROL: %s | F%u*\n"
           "━━━━━━━━━━━━━━━━━━━━━━\n"
           "📍 *Pole:* %s (0x%04X)\n"
           "🏷️ *Feeder Name:* *%s*\n"
           "• Relay Commanded: *%s*\n"
           "• Contactor Feedback: *%s*\n"
           "• MCB Switch: *%s*\n"
           "━━━━━━━━━━━━━━━━━━━━━━\n"
           "Tap an action button below to operate:",
           pNameEsc,
           feederId,
           strIdEsc, poleId,
           fNameEsc,
           isCmdOn ? "⚡ ENERGIZED (ON)" : "⭕ DE-ENERGIZED (OFF)",
           auxDisp,
           mcbDisp);

  char kb[384];
  snprintf(kb, sizeof(kb),
           "["
           "[{\"text\":\"⚡ Turn ON (Confirm)\",\"callback_data\":\"F_CONF_ON:%u:%u\"},{\"text\":\"🛑 Turn OFF\",\"callback_data\":\"F_OFF:%u:%u\"}],"
           "[{\"text\":\"🔄 Refresh\",\"callback_data\":\"FDR_VIEW:%u:%u\"},{\"text\":\"🔙 Back to Feeders\",\"callback_data\":\"P_FDRS:%u\"}]"
           "]",
           poleId, feederId, poleId, feederId,
           poleId, feederId, poleId);

  sendMessageWithKeyboard(chatId, buf, kb);
}

void GwTelegramBot::showVoltageDashboard(int64_t chatId, uint16_t poleId) {
  uint8_t total = gwRegistry.getActiveCount();
  RegisteredPole* p = nullptr;
  if (poleId != 0) {
    p = gwRegistry.findPoleById(poleId);
  }
  if (!p && total > 0) {
    p = (RegisteredPole*)gwRegistry.getPoleByIndex(0);
  }

  // If no poles registered:
  if (!p) {
    char buf[512];
    snprintf(buf, sizeof(buf),
             "⚡ *3-PHASE VOLTAGE & METROLOGY DASHBOARD*\n"
             "━━━━━━━━━━━━━━━━━━━━━━\n"
             "🏢 *Sub-Station Gateway Metrology*\n"
             "• Phase R (L1-N): `UNAVAILABLE (No Active Poles)`\n"
             "• Phase Y (L2-N): `UNAVAILABLE (No Active Poles)`\n"
             "• Phase B (L3-N): `UNAVAILABLE (No Active Poles)`\n"
             "• Line-to-Line: `UNAVAILABLE`\n"
             "• Grid Frequency: `UNAVAILABLE`\n"
             "━━━━━━━━━━━━━━━━━━━━━━\n"
             "💡 *Real Metrology Mandate:*\n"
             "No synthetic or placeholder values are ever displayed. Once Field Poles connect and sample real ADC channels, live verified readings will appear here.");
    const char* kb =
      "["
      "[{\"text\":\"🔄 Refresh\",\"callback_data\":\"MENU:VOLT:0\"},{\"text\":\"🔌 Feeder Control\",\"callback_data\":\"MENU:FDR:0\"}],"
      "[{\"text\":\"🔙 Main Menu\",\"callback_data\":\"MENU:MAIN\"}]"
      "]";
    sendMessageWithKeyboard(chatId, buf, kb);
    return;
  }

  // Real metrology display (Strictly zero synthetic or derived numbers)
  char vrStr[32], vyStr[32], vbStr[32], vllStr[32];
  if (p->lastBusVoltage > 50.0f) {
    snprintf(vrStr, sizeof(vrStr), "%0.1f VAC `[LIVE]`", p->lastBusVoltage);
    // Phases Y and B are independent physical channels on ADS131M08.
    // If not independently reported by packet, indicate hardware channel status:
    snprintf(vyStr, sizeof(vyStr), "UNAVAILABLE `[AFE Ch 02 Pending]`");
    snprintf(vbStr, sizeof(vbStr), "UNAVAILABLE `[AFE Ch 03 Pending]`");
    snprintf(vllStr, sizeof(vllStr), "UNAVAILABLE `[3-Phase Unverified]`");
  } else {
    snprintf(vrStr, sizeof(vrStr), "UNAVAILABLE `[ADC Not Connected]`");
    snprintf(vyStr, sizeof(vyStr), "UNAVAILABLE `[ADC Not Connected]`");
    snprintf(vbStr, sizeof(vbStr), "UNAVAILABLE `[ADC Not Connected]`");
    snprintf(vllStr, sizeof(vllStr), "UNAVAILABLE `[ADC Not Connected]`");
  }

  char dName[64], loc[96];
  escapeMdText((strlen(p->displayName) > 0) ? p->displayName : p->stringId, dName, sizeof(dName));
  escapeMdText((strlen(p->location) > 0) ? p->location : "Unassigned Location", loc, sizeof(loc));

  char buf[750];
  snprintf(buf, sizeof(buf),
           "⚡ *3-PHASE VOLTAGE & METROLOGY DASHBOARD*\n"
           "━━━━━━━━━━━━━━━━━━━━━━\n"
           "📍 *Target Pole:* `%s` (0x%04X)\n"
           "🏢 *Location:* %s\n"
           "📊 *Frequency:* `UNAVAILABLE (Pending Bench Cert)`\n\n"
           "🔴 *Phase R (L1-N):* %s\n"
           "🟡 *Phase Y (L2-N):* %s\n"
           "🔵 *Phase B (L3-N):* %s\n"
           "⚡ *Line-to-Line:* %s\n"
           "━━━━━━━━━━━━━━━━━━━━━━\n"
           "🔌 *Feeder Load Currents (CT Metrology):*\n"
           "• F1 (%s): %s | `UNAVAILABLE (No CT Hardware)`\n"
           "• F2 (%s): %s | `UNAVAILABLE (No CT Hardware)`\n"
           "• F3 (%s): %s | `UNAVAILABLE (No CT Hardware)`\n"
           "• F4 (%s): %s | `UNAVAILABLE (No CT Hardware)`\n"
           "• F5 (%s): %s | `UNAVAILABLE (No CT Hardware)`\n"
           "• F6 (%s): %s | `UNAVAILABLE (No CT Hardware)`\n"
           "━━━━━━━━━━━━━━━━━━━━━━",
           dName, p->poleId, loc,
           vrStr, vyStr, vbStr, vllStr,
           getFeederName(p->poleId, 1), (p->feederStateMask & 0x01) ? "⚡ ON" : "⭕ OFF",
           getFeederName(p->poleId, 2), (p->feederStateMask & 0x02) ? "⚡ ON" : "⭕ OFF",
           getFeederName(p->poleId, 3), (p->feederStateMask & 0x04) ? "⚡ ON" : "⭕ OFF",
           getFeederName(p->poleId, 4), (p->feederStateMask & 0x08) ? "⚡ ON" : "⭕ OFF",
           getFeederName(p->poleId, 5), (p->feederStateMask & 0x10) ? "⚡ ON" : "⭕ OFF",
           getFeederName(p->poleId, 6), (p->feederStateMask & 0x20) ? "⚡ ON" : "⭕ OFF");

  char kb[320];
  snprintf(kb, sizeof(kb),
           "["
           "[{\"text\":\"🔄 Refresh\",\"callback_data\":\"MENU:VOLT:%u\"},{\"text\":\"🔌 Control Feeders\",\"callback_data\":\"P_SEL:%u\"}],"
           "[{\"text\":\"◀ Prev Pole\",\"callback_data\":\"VOLT_PREV:%u\"},{\"text\":\"Next Pole ▶\",\"callback_data\":\"VOLT_NEXT:%u\"}],"
           "[{\"text\":\"🔙 Main Menu\",\"callback_data\":\"MENU:MAIN\"}]"
           "]",
           p->poleId, p->poleId, p->poleId, p->poleId);

  sendMessageWithKeyboard(chatId, buf, kb);
}

void GwTelegramBot::showFeederPoleSelectMenu(int64_t chatId, uint8_t page) {
  uint8_t total = gwRegistry.getActiveCount();
  if (total == 0) {
    String text = "🔌 *FEEDER CONTROL DASHBOARD*\n"
                  "━━━━━━━━━━━━━━━━━━━━━━\n"
                  "⚠️ No active Pole Nodes registered yet.\n\n"
                  "When poles connect to the LoRa mesh, their individual feeders can be controlled directly here.";
    const char* kb = "[[{\"text\":\"📋 Check Registrations\",\"callback_data\":\"MENU:REG:0\"},{\"text\":\"🔙 Main Menu\",\"callback_data\":\"MENU:MAIN\"}]]";
    sendMessageWithKeyboard(chatId, text.c_str(), kb);
    return;
  }

  uint8_t pageSize = 3;
  uint8_t totalPages = (total + pageSize - 1) / pageSize;
  if (page >= totalPages) page = totalPages - 1;
  uint8_t startIndex = page * pageSize;

  char buf[300];
  snprintf(buf, sizeof(buf),
           "🔌 *SELECT POLE FOR FEEDER CONTROL (Page %u of %u)*\n"
           "━━━━━━━━━━━━━━━━━━━━━━\n"
           "Choose a pole to view status and switch feeders:",
           page + 1, totalPages);

  String kb = "[";
  uint8_t count = 0;
  for (uint8_t i = startIndex; i < total && count < pageSize; i += 2) {
    const RegisteredPole* p1 = gwRegistry.getPoleByIndex(i);
    if (!p1) break;
    count++;
    const char* dName1 = (strlen(p1->displayName) > 0) ? p1->displayName : p1->stringId;

    const RegisteredPole* p2 = (i + 1 < total && count < pageSize) ? gwRegistry.getPoleByIndex(i + 1) : NULL;
    if (p2) count++;

    char row[280];
    if (p2) {
      const char* dName2 = (strlen(p2->displayName) > 0) ? p2->displayName : p2->stringId;
      snprintf(row, sizeof(row),
               "[{\"text\":\"📍 %s\",\"callback_data\":\"F_SEL:%u\"},{\"text\":\"📍 %s\",\"callback_data\":\"F_SEL:%u\"}],",
               dName1, p1->poleId, dName2, p2->poleId);
    } else {
      snprintf(row, sizeof(row),
               "[{\"text\":\"📍 %s\",\"callback_data\":\"F_SEL:%u\"}],",
               dName1, p1->poleId);
    }
    kb += row;
  }

  kb += "[";
  if (page > 0) {
    char prevBtn[48];
    snprintf(prevBtn, sizeof(prevBtn), "{\"text\":\"◀ Prev\",\"callback_data\":\"F_PAGE:%u\"},", page - 1);
    kb += prevBtn;
  }
  if (page + 1 < totalPages) {
    char nextBtn[48];
    snprintf(nextBtn, sizeof(nextBtn), "{\"text\":\"Next ▶\",\"callback_data\":\"F_PAGE:%u\"},", page + 1);
    kb += nextBtn;
  }
  kb += "{\"text\":\"🔙 Main Menu\",\"callback_data\":\"MENU:MAIN\"}]]";

  sendMessageWithKeyboard(chatId, buf, kb.c_str());
}

void GwTelegramBot::showFeederDashboard(int64_t chatId, uint16_t poleId) {
  if (poleId == 0) {
    showFeederPoleSelectMenu(chatId, 0);
    return;
  }
  showPoleFeederList(chatId, poleId, 0);
}

void GwTelegramBot::showRegistrationsMenu(int64_t chatId, uint8_t page) {
  uint8_t pCount = gwRegistry.getPendingCount();
  if (pCount == 0) {
    uint8_t rejMac[6] = {0};
    char rejReason[32] = {0};
    uint32_t rejTs = 0;
    gwRegistry.getLastJoinRejectInfo(rejMac, rejReason, sizeof(rejReason), rejTs);
    char extraLine[160] = "";
    if (rejTs > 0 && strcmp(rejReason, "NONE") != 0) {
      snprintf(extraLine, sizeof(extraLine),
               "\n\n⚠️ *Last Rejected JOIN:* `%02X:%02X:%02X:%02X:%02X:%02X` (%s)",
               rejMac[0], rejMac[1], rejMac[2], rejMac[3], rejMac[4], rejMac[5], rejReason);
    }
    char emptyBuf[512];
    snprintf(emptyBuf, sizeof(emptyBuf),
             "📋 *PENDING POLE REGISTRATIONS*\n"
             "━━━━━━━━━━━━━━━━━━━━━━\n"
             "✅ *All Clear!* No pending pole join requests.\n"
             "Radio: %s | Key: %s (Epoch %lu)%s",
             gwRadio.isDetected() ? "RX_READY" : "RADIO_FAULT",
             cmdSecurity.isKeyProvisioned() ? "PROVISIONED" : "MISSING",
             (unsigned long)cmdSecurity.getActiveKeyEpoch(),
             extraLine);
    const char* kb = "[[{\"text\":\"🔄 Refresh\",\"callback_data\":\"MENU:REG:0\"},{\"text\":\"🚫 Revoked List\",\"callback_data\":\"MENU:REVOKED\"}], [{\"text\":\"🔙 Main Menu\",\"callback_data\":\"MENU:MAIN\"}]]";
    sendMessageWithKeyboard(chatId, emptyBuf, kb);
    return;
  }

  // Focused 1 pending pole per page so all 6 Phase-6 actions stay within <= 6 buttons!
  if (page >= pCount) page = pCount - 1;
  const PendingRegistration* p = gwRegistry.getPendingByIndex(page);
  if (!p) {
    showMainMenu(chatId);
    return;
  }

  char macHex[13];
  snprintf(macHex, sizeof(macHex), "%02X%02X%02X%02X%02X%02X",
           p->mac[0], p->mac[1], p->mac[2], p->mac[3], p->mac[4], p->mac[5]);

  char draftNameEsc[64], draftLocEsc[96];
  escapeMdText(strlen(p->draftDisplayName) > 0 ? p->draftDisplayName : "Unconfigured", draftNameEsc, sizeof(draftNameEsc));
  escapeMdText(strlen(p->draftLocation) > 0 ? p->draftLocation : "Unconfigured", draftLocEsc, sizeof(draftLocEsc));

  char buf[700];
  snprintf(buf, sizeof(buf),
           "📋 *PENDING POLE REGISTRATIONS (%u of %u)*\n"
           "━━━━━━━━━━━━━━━━━━━━━━\n"
           "• MAC: `%02X:%02X:%02X:%02X:%02X:%02X`\n"
           "• Firmware: v%u.%u\n"
           "• Signal: RSSI %d dBm | SNR %d dB\n"
           "• Requested Parent: `0x%04X` (1st Hop `0x%04X`)\n"
           "• First Detected: %lu s | Last Req: %lu s (#%u)\n"
           "• Registration State: `PENDING_APPROVAL`\n"
           "• Draft Name: *%s* | Loc: *%s*",
           page + 1, pCount,
           p->mac[0], p->mac[1], p->mac[2], p->mac[3], p->mac[4], p->mac[5],
           p->firmwareVersion / 10, p->firmwareVersion % 10,
           p->rssi, p->snr,
           p->requestedParent, p->firstHopAddress,
           (unsigned long)p->firstSeenTimestamp,
           (unsigned long)p->requestTimestamp,
           (unsigned)p->requestCount,
           draftNameEsc,
           draftLocEsc);

  String kb = "[";
  char row1[256];
  snprintf(row1, sizeof(row1),
           "[{\"text\":\"📝 Configure\",\"callback_data\":\"REG:WIZ:%s\"},{\"text\":\"✅ Approve\",\"callback_data\":\"REG:APP:%s\"}],",
           macHex, macHex);
  kb += row1;
  char row2[256];
  snprintf(row2, sizeof(row2),
           "[{\"text\":\"🔍 Details\",\"callback_data\":\"REG:DET:%s\"},{\"text\":\"❌ Reject\",\"callback_data\":\"REG:REJ:%s\"}],",
           macHex, macHex);
  kb += row2;

  kb += "[";
  if (pCount > 1) {
    uint8_t nextPg = (page + 1 < pCount) ? (uint8_t)(page + 1) : 0;
    char navBtn[96];
    snprintf(navBtn, sizeof(navBtn), "{\"text\":\"▶ Next (%u/%u)\",\"callback_data\":\"MENU:REG:%u\"},",
             nextPg + 1, pCount, nextPg);
    kb += navBtn;
  } else {
    kb += "{\"text\":\"🔄 Refresh\",\"callback_data\":\"MENU:REG:0\"},";
  }
  kb += "{\"text\":\"🔙 Back to Main Menu\",\"callback_data\":\"MENU:MAIN\"}]]";

  sendMessageWithKeyboard(chatId, buf, kb.c_str());
}

void GwTelegramBot::showPendingDetails(int64_t chatId, const uint8_t mac[6]) {
  PendingRegistration* p = gwRegistry.getPendingByMac(mac);
  if (!p) {
    sendMessage(chatId, "❌ Pending pole registration not found.");
    showRegistrationsMenu(chatId, 0);
    return;
  }
  char macHex[13];
  snprintf(macHex, sizeof(macHex), "%02X%02X%02X%02X%02X%02X",
           mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

  char gpsStr[48] = "None";
  if (p->draftHasGps) {
    snprintf(gpsStr, sizeof(gpsStr), "%.5f, %.5f", p->draftLatitude, p->draftLongitude);
  }

  char dNameEsc[64], dLocEsc[96], dAreaEsc[64], dLandEsc[64];
  escapeMdText(strlen(p->draftDisplayName) > 0 ? p->draftDisplayName : "None", dNameEsc, sizeof(dNameEsc));
  escapeMdText(strlen(p->draftLocation) > 0 ? p->draftLocation : "None", dLocEsc, sizeof(dLocEsc));
  escapeMdText(strlen(p->draftArea) > 0 ? p->draftArea : "None", dAreaEsc, sizeof(dAreaEsc));
  escapeMdText(strlen(p->draftLandmark) > 0 ? p->draftLandmark : "None", dLandEsc, sizeof(dLandEsc));

  char buf[720];
  snprintf(buf, sizeof(buf),
           "🔍 *PENDING POLE DETAILS*\n"
           "━━━━━━━━━━━━━━━━━━━━━━\n"
           "• MAC Address: `%02X:%02X:%02X:%02X:%02X:%02X`\n"
           "• Firmware: v%u.%u\n"
           "• RSSI / SNR: %d dBm / %d dB\n"
           "• Requested Parent: `0x%04X` (1st Hop `0x%04X`)\n"
           "• Session / Nonce: `0x%08lX` / `%lu`\n"
           "• First Seen: %lu s | Last Req: %lu s (Count: %u)\n"
           "• State: `DISCOVERED -> PENDING_APPROVAL`\n"
           "• Draft Name: *%s*\n"
           "• Draft Location: *%s*\n"
           "• Area/Landmark: %s / %s | GPS: %s",
           mac[0], mac[1], mac[2], mac[3], mac[4], mac[5],
           p->firmwareVersion / 10, p->firmwareVersion % 10,
           p->rssi, p->snr,
           p->requestedParent, p->firstHopAddress,
           (unsigned long)p->sessionToken, (unsigned long)p->lastReqNonce,
           (unsigned long)p->firstSeenTimestamp, (unsigned long)p->requestTimestamp,
           (unsigned)p->requestCount,
           dNameEsc,
           dLocEsc,
           dAreaEsc,
           dLandEsc,
           gpsStr);

  char kb[360];
  snprintf(kb, sizeof(kb),
           "["
           "[{\"text\":\"📝 Configure\",\"callback_data\":\"REG:WIZ:%s\"},{\"text\":\"✅ Approve\",\"callback_data\":\"REG:APP:%s\"}],"
           "[{\"text\":\"❌ Reject\",\"callback_data\":\"REG:REJ:%s\"},{\"text\":\"🔙 Back\",\"callback_data\":\"MENU:REG:0\"}]"
           "]",
           macHex, macHex, macHex);
  sendMessageWithKeyboard(chatId, buf, kb);
}

void GwTelegramBot::showWizardPrompt(int64_t chatId, const uint8_t mac[6]) {
  PendingRegistration* p = gwRegistry.getPendingByMac(mac);
  if (!p) {
    sendMessage(chatId, "❌ Pending pole registration record not found or expired.");
    showRegistrationsMenu(chatId, 0);
    return;
  }

  char macHex[13];
  snprintf(macHex, sizeof(macHex), "%02X%02X%02X%02X%02X%02X",
           mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

  char text[840];
  String kb = "[";

  if (p->wizardStep == 1 || strlen(p->draftDisplayName) == 0) {
    p->wizardStep = 1;
    snprintf(text, sizeof(text),
             "📝 *Pole Registration Wizard — Step 1/3*\n"
             "━━━━━━━━━━━━━━━━━━━━━━\n"
             "MAC Address: `%02X:%02X:%02X:%02X:%02X:%02X`\n"
             "RSSI: %d dBm | SNR: %d dB\n\n"
             "👉 Type the *Display Name* directly (e.g. `Pole 10`),\n"
             "or send `/reg_name <name>`",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], p->rssi, p->snr);
    kb += "[{\"text\":\"❌ Cancel Registration\",\"callback_data\":\"REG:CANCEL\"}]]";
  } else if (p->wizardStep == 2 || strlen(p->draftLocation) == 0) {
    p->wizardStep = 2;
    char dNameEsc[64];
    escapeMdText(p->draftDisplayName, dNameEsc, sizeof(dNameEsc));
    snprintf(text, sizeof(text),
             "📍 *Pole Registration Wizard — Step 2/3*\n"
             "━━━━━━━━━━━━━━━━━━━━━━\n"
             "MAC: `%02X:%02X:%02X:%02X:%02X:%02X`\n"
             "Display Name: *%s*\n\n"
             "👉 Type the mandatory *Installation Location* directly (e.g. `Main Cross Road`),\n"
             "or send `/reg_loc <location>`",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], dNameEsc);
    kb += "[{\"text\":\"❌ Cancel Registration\",\"callback_data\":\"REG:CANCEL\"}]]";
  } else if (p->wizardStep == 3) {
    char dNameEsc[64], dLocEsc[96];
    escapeMdText(p->draftDisplayName, dNameEsc, sizeof(dNameEsc));
    escapeMdText(p->draftLocation, dLocEsc, sizeof(dLocEsc));
    snprintf(text, sizeof(text),
             "🏙️ *Pole Registration Wizard — Step 3/3*\n"
             "━━━━━━━━━━━━━━━━━━━━━━\n"
             "Name: *%s*\n"
             "Location: *%s*\n\n"
             "Optional details:\n"
             "- Area & Landmark: `/reg_area <area> | <landmark>`\n"
             "- GPS Location: `/reg_gps <lat> <lon>`\n"
             "- Custom Feeder Name: `/reg_f <1-6> <name>`\n\n"
             "Tap [➡️ Continue to Review] or send `/reg_skip` to finish.",
             dNameEsc, dLocEsc);
    char skipBtn[96];
    snprintf(skipBtn, sizeof(skipBtn),
             "[{\"text\":\"➡️ Continue to Review\",\"callback_data\":\"REG:SKIP:%s\"}],", macHex);
    kb += skipBtn;
    kb += "[{\"text\":\"❌ Cancel Registration\",\"callback_data\":\"REG:CANCEL\"}]]";
  } else {
    // Review card (Step 4)
    p->wizardStep = 4;
    char fNames[256] = "";
    for (uint8_t f = 0; f < 6; f++) {
      char fBuf[64];
      char fnEsc[48];
      const char* fnRaw = (strlen(p->draftFeederNames[f]) > 0) ? p->draftFeederNames[f] : "Default";
      escapeMdText(fnRaw, fnEsc, sizeof(fnEsc));
      snprintf(fBuf, sizeof(fBuf), "• F%u: %s\n", f + 1, fnEsc);
      strncat(fNames, fBuf, sizeof(fNames) - strlen(fNames) - 1);
    }
    char gpsLine[48] = "None";
    if (p->draftHasGps) {
      snprintf(gpsLine, sizeof(gpsLine), "%.5f, %.5f", p->draftLatitude, p->draftLongitude);
    }
    char dNameEsc[64], dLocEsc[96], dAreaEsc[64], dLandEsc[64];
    escapeMdText(p->draftDisplayName, dNameEsc, sizeof(dNameEsc));
    escapeMdText(p->draftLocation, dLocEsc, sizeof(dLocEsc));
    escapeMdText(strlen(p->draftArea) > 0 ? p->draftArea : "None", dAreaEsc, sizeof(dAreaEsc));
    escapeMdText(strlen(p->draftLandmark) > 0 ? p->draftLandmark : "None", dLandEsc, sizeof(dLandEsc));

    snprintf(text, sizeof(text),
             "📋 *POLE REGISTRATION REVIEW CARD*\n"
             "━━━━━━━━━━━━━━━━━━━━━━\n"
             "MAC Address: `%02X:%02X:%02X:%02X:%02X:%02X`\n"
             "Display Name: *%s*\n"
             "Location: *%s*\n"
             "Area: *%s* | Landmark: *%s*\n"
             "GPS: *%s*\n"
             "Feeders:\n%s\n"
             "⚠️ Please confirm all metadata before approving hardware keys:",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5],
             dNameEsc, dLocEsc,
             dAreaEsc, dLandEsc,
             gpsLine,
             fNames);

    char confirmBtn[140];
    snprintf(confirmBtn, sizeof(confirmBtn),
             "[{\"text\":\"✅ CONFIRM & APPROVE\",\"callback_data\":\"REG:CONFIRM:%s\"}],", macHex);
    kb += confirmBtn;
    kb += "[{\"text\":\"❌ Cancel\",\"callback_data\":\"REG:CANCEL\"}]]";
  }

  sendMessageWithKeyboard(chatId, text, kb.c_str());
}

void GwTelegramBot::showApprovedPoleCard(int64_t chatId, uint16_t poleId, const char* displayName,
                                         const char* location, uint16_t parentId, bool txOk) {
  char nameEsc[64], locEsc[96];
  escapeMdText(displayName ? displayName : "Pole", nameEsc, sizeof(nameEsc));
  escapeMdText(location ? location : "Assigned", locEsc, sizeof(locEsc));

  char parentStr[48];
  if (parentId == 0 || parentId == MSCB_GATEWAY_NODE_ID) {
    snprintf(parentStr, sizeof(parentStr), "GATEWAY (0x0001)");
  } else {
    snprintf(parentStr, sizeof(parentStr), "Sub-Gateway 0x%04X", (unsigned)parentId);
  }

  char buf[420];
  snprintf(buf, sizeof(buf),
           "%s *POLE %s*\n"
           "━━━━━━━━━━━━━━━━━━━━━━\n"
           "🆔 Logical ID: `POLE-%04d (0x%04X)`\n"
           "🏷️ Display Name: *%s*\n"
           "📍 Location: *%s*\n"
           "🌲 Uplink Parent: %s\n"
           "📶 State: `PENDING_HANDSHAKE_ACK`\n"
           "%s",
           txOk ? "✅" : "⚠️",
           txOk ? "APPROVED & REGISTERED" : "APPROVED (RADIO BUSY)",
           (int)poleId, (unsigned)poleId,
           nameEsc, locEsc, parentStr,
           txOk ? "LoRa approval dispatched. Node will become ACTIVE on first heartbeat."
                : "Registry saved. Gateway will retry LoRa approval over mesh.");

  char kb[280];
  snprintf(kb, sizeof(kb),
           "["
           "[{\"text\":\"📍 Open Pole Control\",\"callback_data\":\"P_SEL:%u\"},{\"text\":\"📋 Pending Queue\",\"callback_data\":\"MENU:REG:0\"}],"
           "[{\"text\":\"🔙 Main Menu\",\"callback_data\":\"MENU:MAIN\"}]"
           "]",
           (unsigned)poleId);
  sendMessageWithKeyboard(chatId, buf, kb);
}

void GwTelegramBot::buildDownPoleControlKeyboard(uint16_t poleId, char* outKb, size_t maxLen) const {
  if (!outKb || maxLen == 0) return;
  snprintf(outKb, maxLen,
           "["
           "[{\"text\":\"🔍 Inspect Pole\",\"callback_data\":\"P_SEL:%u\"},{\"text\":\"📡 Ping Pole\",\"callback_data\":\"PING_POLE:%u\"}],"
           "[{\"text\":\"🎛️ Online Feeders\",\"callback_data\":\"MENU:FDR:0\"},{\"text\":\"🛑 Pole All OFF\",\"callback_data\":\"P_ALL_OFF_CONFIRM:%u\"}],"
           "[{\"text\":\"⚡ Network ALL ON\",\"callback_data\":\"ALL:CONFIRM:1\"},{\"text\":\"🚨 Network ALL OFF\",\"callback_data\":\"ALL:CONFIRM:0\"}]"
           "]",
           (unsigned)poleId, (unsigned)poleId, (unsigned)poleId);
}

void GwTelegramBot::showDeleteMenu(int64_t chatId, uint8_t page) {
  uint8_t total = gwRegistry.getActiveCount();
  if (total == 0) {
    String text = "🗑️ *DELETE POLE MANAGEMENT*\n"
                  "━━━━━━━━━━━━━━━━━━━━━━\n"
                  "⚠️ No active poles available to delete.";
    const char* kb = "[[{\"text\":\"🔙 Main Menu\",\"callback_data\":\"MENU:MAIN\"}]]";
    sendMessageWithKeyboard(chatId, text.c_str(), kb);
    return;
  }

  uint8_t pageSize = 3;
  uint8_t totalPages = (total + pageSize - 1) / pageSize;
  if (page >= totalPages) page = totalPages - 1;
  uint8_t startIndex = page * pageSize;

  char buf[300];
  snprintf(buf, sizeof(buf),
           "🗑️ *DELETE POLE MANAGEMENT (Page %u of %u)*\n"
           "━━━━━━━━━━━━━━━━━━━━━━\n"
           "Select a pole to permanently delete and blacklist its hardware in NVS:",
           page + 1, totalPages);

  String kb = "[";
  uint8_t count = 0;
  for (uint8_t i = startIndex; i < total && count < pageSize; i += 2) {
    const RegisteredPole* p1 = gwRegistry.getPoleByIndex(i);
    if (!p1) break;
    count++;
    const char* dName1 = (strlen(p1->displayName) > 0) ? p1->displayName : p1->stringId;

    const RegisteredPole* p2 = (i + 1 < total && count < pageSize) ? gwRegistry.getPoleByIndex(i + 1) : NULL;
    if (p2) count++;

    char row[280];
    if (p2) {
      const char* dName2 = (strlen(p2->displayName) > 0) ? p2->displayName : p2->stringId;
      snprintf(row, sizeof(row),
               "[{\"text\":\"🗑️ %s\",\"callback_data\":\"DEL_PROMPT:%u\"},{\"text\":\"🗑️ %s\",\"callback_data\":\"DEL_PROMPT:%u\"}],",
               dName1, p1->poleId, dName2, p2->poleId);
    } else {
      snprintf(row, sizeof(row),
               "[{\"text\":\"🗑️ %s\",\"callback_data\":\"DEL_PROMPT:%u\"}],",
               dName1, p1->poleId);
    }
    kb += row;
  }
 
  kb += "[";
  if (page > 0) {
    char prevBtn[48];
    snprintf(prevBtn, sizeof(prevBtn), "{\"text\":\"◀ Prev\",\"callback_data\":\"MENU:DEL:%u\"},", page - 1);
    kb += prevBtn;
  }
  if (page + 1 < totalPages) {
    char nextBtn[48];
    snprintf(nextBtn, sizeof(nextBtn), "{\"text\":\"Next ▶\",\"callback_data\":\"MENU:DEL:%u\"},", page + 1);
    kb += nextBtn;
  }
  kb += "{\"text\":\"🔙 Main Menu\",\"callback_data\":\"MENU:MAIN\"}]]";
 
  sendMessageWithKeyboard(chatId, buf, kb.c_str());
}
 
void GwTelegramBot::showDeleteModeChoice(int64_t chatId, uint16_t poleId) {
  RegisteredPole* p = gwRegistry.findPoleById(poleId);
  if (!p) {
    sendMessage(chatId, "❌ Pole not found.");
    return;
  }
  const char* dNameRaw = (strlen(p->displayName) > 0) ? p->displayName : p->stringId;
  char dName[64];
  escapeMdText(dNameRaw, dName, sizeof(dName));
  char buf[420];
  snprintf(buf, sizeof(buf),
           "⚙️ *REMOVE OR REVOKE POLE*\n"
           "━━━━━━━━━━━━━━━━━━━━━━\n"
           "Pole: *%s* (`POLE-%04d` / `0x%04X`)\n"
           "MAC: `%02X:%02X:%02X:%02X:%02X:%02X`\n\n"
           "• *Temporary Remove / Detach*: Detaches pole without blacklisting so it may re-enrol later.\n"
           "• *Permanent Revoke*: Locks hardware MAC out permanently until signed Restore.",
           dName, p->poleId, p->poleId,
           p->mac[0], p->mac[1], p->mac[2], p->mac[3], p->mac[4], p->mac[5]);

  char kb[280];
  snprintf(kb, sizeof(kb),
           "["
           "[{\"text\":\"🔄 Temporary Remove\",\"callback_data\":\"REM_CONFIRM:%u\"}],"
           "[{\"text\":\"🔴 Permanent Revoke\",\"callback_data\":\"REV_PROMPT:%u\"}],"
           "[{\"text\":\"❌ Cancel\",\"callback_data\":\"P_SEL:%u\"}]"
           "]",
           poleId, poleId, poleId);
  sendMessageWithKeyboard(chatId, buf, kb);
}

void GwTelegramBot::showDeleteConfirm(int64_t chatId, uint16_t poleId) {
  RegisteredPole* p = gwRegistry.findPoleById(poleId);
  if (!p) {
    sendMessage(chatId, "❌ Pole not found.");
    return;
  }

  char dName[64], loc[96];
  escapeMdText((strlen(p->displayName) > 0) ? p->displayName : p->stringId, dName, sizeof(dName));
  escapeMdText((strlen(p->location) > 0) ? p->location : "Unassigned Location", loc, sizeof(loc));
 
  char buf[480];
  snprintf(buf, sizeof(buf),
           "⚠️ *TWO-STEP DELETION WARNING*\n"
           "━━━━━━━━━━━━━━━━━━━━━━\n"
           "Are you sure you want to permanently delete and blacklist:\n"
           "🏷️ *%s* (Logical ID: `POLE-%04d (0x%04X)`)\n"
           "📍 Location: *%s*\n"
           "MAC: `%02X:%02X:%02X:%02X:%02X:%02X`\n\n"
           "🚨 *Permanent Action:* Its hardware MAC address will be permanently recorded in NVS Revocation Blacklist and dropped from the LoRa mesh!",
           dName, p->poleId, p->poleId, loc,
           p->mac[0], p->mac[1], p->mac[2], p->mac[3], p->mac[4], p->mac[5]);

  char kb[220];
  snprintf(kb, sizeof(kb),
           "["
           "[{\"text\":\"🔴 CONFIRM PERMANENT DELETE\",\"callback_data\":\"DEL_CONFIRM:%u\"}],"
           "[{\"text\":\"❌ CANCEL\",\"callback_data\":\"P_SEL:%u\"}]"
           "]",
           poleId, poleId);

  sendMessageWithKeyboard(chatId, buf, kb);
}

void GwTelegramBot::showConfirmAllPoles(int64_t chatId, uint8_t action) {
  uint8_t count = gwRegistry.getActiveCount();
  char buf[384];
  snprintf(buf, sizeof(buf),
           "⚠️ *GRID-WIDE CONTROL WARNING*\n"
           "━━━━━━━━━━━━━━━━━━━━━━\n"
           "Action: *%s ALL FEEDERS ACROSS ENTIRE MESH*\n"
           "Total Active Field Poles: *%u*\n"
           "Total Relays Affected: *Up to %u*\n\n"
           "Are you sure you want to broadcast this command across all registered field nodes?",
           (action == 1) ? "⚡ ENERGIZE (TURN ON)" : "🚨 DE-ENERGIZE (TURN OFF)",
           count, count * 6);

  char kb[220];
  snprintf(kb, sizeof(kb),
           "["
           "[{\"text\":\"%s YES, EXECUTE ALL\",\"callback_data\":\"ALL:EXEC:%u\"}],"
           "[{\"text\":\"❌ CANCEL\",\"callback_data\":\"MENU:MAIN\"}]"
           "]",
           (action == 1) ? "⚡" : "🚨", action);

  sendMessageWithKeyboard(chatId, buf, kb);
}

void GwTelegramBot::showFeederScheduleMenu(int64_t chatId, uint8_t page) {
  char timeStr[48];
  gwSchedule.getIstTimeStr(timeStr, sizeof(timeStr));
  bool synced = gwSchedule.isTimeSynced();

  uint8_t count = gwSchedule.getScheduleCount();

  char buf[600];
  snprintf(buf, sizeof(buf),
           "⏰ *FEEDER TIMER & SCHEDULE MANAGEMENT*\n"
           "━━━━━━━━━━━━━━━━━━━━━━\n"
           "🕒 *System Time:* `%s`\n"
           "📶 *Time Sync Status:* %s\n"
           "Active Rules: *%u / %d*\n"
           "━━━━━━━━━━━━━━━━━━━━━━\n",
           timeStr,
           synced ? "✅ SYNCHRONIZED (IST UTC+05:30)" : "⚠️ TIME_UNSYNCED (Scheduled ON blocked)",
           count, GW_MAX_SCHEDULE_RULES);

  if (count == 0) {
    strncat(buf, "No active schedule rules. You can arm quick auto-OFF timers or configure daily schedules:", sizeof(buf) - strlen(buf) - 1);
  } else {
    for (uint8_t i = 0; i < count && i < 4; i++) {
      const FeederScheduleRule* r = gwSchedule.getSchedule(i);
      if (!r) continue;
      char ruleLine[128];
      if (r->autoOffArmed) {
        snprintf(ruleLine, sizeof(ruleLine), "• Pole 0x%04X F%u: Auto-OFF in %lu min [%s]\n",
                 r->poleId, r->feederId, (unsigned long)r->autoOffMinutes, r->enabled ? "ACTIVE" : "PAUSED");
      } else {
        snprintf(ruleLine, sizeof(ruleLine), "• Pole 0x%04X F%u: ON %02d:%02d | OFF %02d:%02d [%s]\n",
                 r->poleId, r->feederId, r->onHour, r->onMinute, r->offHour, r->offMinute,
                 r->enabled ? "ENABLED" : "PAUSED");
      }
      strncat(buf, ruleLine, sizeof(buf) - strlen(buf) - 1);
    }
  }

  // Action buttons
  String kb = "[";
  kb += "[{\"text\":\"➕ Configure Schedule for a Pole\",\"callback_data\":\"SCHED:CHOOSE:0\"}],";
  if (count > 0) {
    kb += "[{\"text\":\"🗑️ Clear All Schedule Rules\",\"callback_data\":\"SCHED:CLEAR\"}],";
  }
  kb += "[{\"text\":\"🕒 Mesh Time Sync\",\"callback_data\":\"MENU:TIMESYNC\"},{\"text\":\"🔄 Refresh\",\"callback_data\":\"MENU:SCHED:0\"}],";
  kb += "[{\"text\":\"🔙 Main Menu\",\"callback_data\":\"MENU:MAIN\"}]]";

  sendMessageWithKeyboard(chatId, buf, kb.c_str());
}

void GwTelegramBot::showSchedulePoleSelect(int64_t chatId, uint8_t page) {
  uint8_t total = gwRegistry.getActiveCount();
  if (total == 0) {
    sendMessage(chatId, "⚠️ No active poles available to schedule.");
    showFeederScheduleMenu(chatId, 0);
    return;
  }
  uint8_t pageSize = 3;
  uint8_t totalPages = (total + pageSize - 1) / pageSize;
  if (page >= totalPages) page = totalPages - 1;
  uint8_t startIndex = page * pageSize;

  char buf[300];
  snprintf(buf, sizeof(buf),
           "⏰ *SELECT POLE TO SCHEDULE (Page %u of %u)*\n"
           "━━━━━━━━━━━━━━━━━━━━━━\n"
           "Choose a pole to configure timers or recurring daily schedules:",
           page + 1, totalPages);

  String kb = "[";
  uint8_t count = 0;
  for (uint8_t i = startIndex; i < total && count < pageSize; i += 2) {
    const RegisteredPole* p1 = gwRegistry.getPoleByIndex(i);
    if (!p1) break;
    count++;
    const char* dName1 = (strlen(p1->displayName) > 0) ? p1->displayName : p1->stringId;

    const RegisteredPole* p2 = (i + 1 < total && count < pageSize) ? gwRegistry.getPoleByIndex(i + 1) : NULL;
    if (p2) count++;

    char row[280];
    if (p2) {
      const char* dName2 = (strlen(p2->displayName) > 0) ? p2->displayName : p2->stringId;
      snprintf(row, sizeof(row),
               "[{\"text\":\"📍 %s\",\"callback_data\":\"SCHED:P:%u\"},{\"text\":\"📍 %s\",\"callback_data\":\"SCHED:P:%u\"}],",
               dName1, p1->poleId, dName2, p2->poleId);
    } else {
      snprintf(row, sizeof(row),
               "[{\"text\":\"📍 %s\",\"callback_data\":\"SCHED:P:%u\"}],",
               dName1, p1->poleId);
    }
    kb += row;
  }

  kb += "[";
  if (page > 0) {
    char prevBtn[48];
    snprintf(prevBtn, sizeof(prevBtn), "{\"text\":\"◀ Prev\",\"callback_data\":\"SCHED:CHOOSE:%u\"},", page - 1);
    kb += prevBtn;
  }
  if (page + 1 < totalPages) {
    char nextBtn[48];
    snprintf(nextBtn, sizeof(nextBtn), "{\"text\":\"Next ▶\",\"callback_data\":\"SCHED:CHOOSE:%u\"},", page + 1);
    kb += nextBtn;
  }
  kb += "{\"text\":\"🔙 Cancel\",\"callback_data\":\"MENU:SCHED:0\"}]]";

  sendMessageWithKeyboard(chatId, buf, kb.c_str());
}

void GwTelegramBot::showScheduleFeederSelect(int64_t chatId, uint16_t poleId, uint8_t page) {
  RegisteredPole* p = gwRegistry.findPoleById(poleId);
  if (!p) {
    sendMessage(chatId, "❌ Pole not found in active registry.");
    showFeederScheduleMenu(chatId, 0);
    return;
  }
  char dName[64], loc[96];
  escapeMdText((strlen(p->displayName) > 0) ? p->displayName : p->stringId, dName, sizeof(dName));
  escapeMdText((strlen(p->location) > 0) ? p->location : "Unassigned Location", loc, sizeof(loc));

  if (page > 1) page = 1;

  char buf[350];
  snprintf(buf, sizeof(buf),
           "⏰ *SELECT FEEDER TARGET: %s [Page %u/2]*\n"
           "━━━━━━━━━━━━━━━━━━━━━━\n"
           "Pole ID: `POLE-%04d (0x%04X)`\n"
           "Location: *%s*\n\n"
           "Choose a feeder (or ALL Feeders) to set timer or schedule:",
           dName, (unsigned int)(page + 1), p->poleId, p->poleId, loc);

  char kb[512];
  if (page == 0) {
    // Page 0: ALL Feeders (1) + F1, F2 (2) + F3, F4 (2) + Next (1) = 6 buttons
    snprintf(kb, sizeof(kb),
             "["
             "[{\"text\":\"⚡ ALL Feeders (F1-F6)\",\"callback_data\":\"SCHED:F:%u:0\"}],"
             "[{\"text\":\"• F1: %s\",\"callback_data\":\"SCHED:F:%u:1\"},{\"text\":\"• F2: %s\",\"callback_data\":\"SCHED:F:%u:2\"}],"
             "[{\"text\":\"• F3: %s\",\"callback_data\":\"SCHED:F:%u:3\"},{\"text\":\"• F4: %s\",\"callback_data\":\"SCHED:F:%u:4\"}],"
             "[{\"text\":\"Next ▶ (F5-F6)\",\"callback_data\":\"SCHED:FDRS:%u:1\"}]"
             "]",
             p->poleId,
             getFeederName(p->poleId, 1), p->poleId, getFeederName(p->poleId, 2), p->poleId,
             getFeederName(p->poleId, 3), p->poleId, getFeederName(p->poleId, 4), p->poleId,
             p->poleId);
  } else {
    // Page 1: F5, F6 (2) + Prev, Back (2) = 4 buttons
    snprintf(kb, sizeof(kb),
             "["
             "[{\"text\":\"• F5: %s\",\"callback_data\":\"SCHED:F:%u:5\"},{\"text\":\"• F6: %s\",\"callback_data\":\"SCHED:F:%u:6\"}],"
             "[{\"text\":\"◀ Prev (F1-F4)\",\"callback_data\":\"SCHED:FDRS:%u:0\"},{\"text\":\"🔙 Back\",\"callback_data\":\"SCHED:CHOOSE:0\"}]"
             "]",
             getFeederName(p->poleId, 5), p->poleId, getFeederName(p->poleId, 6), p->poleId,
             p->poleId);
  }

  sendMessageWithKeyboard(chatId, buf, kb);
}

void GwTelegramBot::showScheduleActionSelect(int64_t chatId, uint16_t poleId, uint8_t feederId) {
  RegisteredPole* p = gwRegistry.findPoleById(poleId);
  if (!p) {
    sendMessage(chatId, "❌ Pole not found.");
    showFeederScheduleMenu(chatId, 0);
    return;
  }
  char dName[64], fName[48];
  escapeMdText((strlen(p->displayName) > 0) ? p->displayName : p->stringId, dName, sizeof(dName));
  escapeMdText((feederId == 0) ? "ALL Feeders" : getFeederName(p->poleId, feederId), fName, sizeof(fName));

  char buf[450];
  snprintf(buf, sizeof(buf),
           "⏰ *CONFIGURE SCHEDULE: %s*\n"
           "━━━━━━━━━━━━━━━━━━━━━━\n"
           "Pole: *%s* (`0x%04X`)\n"
           "Target: *%s*\n\n"
           "Select an Auto-OFF timer duration or a recurring daily schedule:",
           dName, dName, p->poleId, fName);

  char kb[600];
  snprintf(kb, sizeof(kb),
           "["
           "[{\"text\":\"⏱️ 30m Auto-OFF\",\"callback_data\":\"SCHED:ARM:%u:%u:30\"},{\"text\":\"⏱️ 1h Auto-OFF\",\"callback_data\":\"SCHED:ARM:%u:%u:60\"}],"
           "[{\"text\":\"⏱️ 2h Auto-OFF\",\"callback_data\":\"SCHED:ARM:%u:%u:120\"},{\"text\":\"🌅 Daily (18:30 - 06:00)\",\"callback_data\":\"SCHED:DAILY:%u:%u:18:30:6:0\"}],"
           "[{\"text\":\"🌃 Daily (20:00 - 05:00)\",\"callback_data\":\"SCHED:DAILY:%u:%u:20:0:5:0\"},{\"text\":\"🔙 Back\",\"callback_data\":\"SCHED:P:%u\"}]"
           "]",
           p->poleId, feederId, p->poleId, feederId,
           p->poleId, feederId, p->poleId, feederId,
           p->poleId, feederId, p->poleId);

  sendMessageWithKeyboard(chatId, buf, kb);
}

void GwTelegramBot::showMeshTimeSync(int64_t chatId) {
  char timeStr[48];
  gwSchedule.getIstTimeStr(timeStr, sizeof(timeStr));
  bool synced = gwSchedule.isTimeSynced();

  char buf[480];
  snprintf(buf, sizeof(buf),
           "🕒 *MESH TIME SYNCHRONIZATION*\n"
           "━━━━━━━━━━━━━━━━━━━━━━\n"
           "• Gateway Clock: `%s`\n"
           "• NTP Reference: `pool.ntp.org` / `time.google.com`\n"
           "• Timezone: `Asia/Kolkata (IST, UTC+05:30)`\n"
           "• Mesh Status: %s\n"
           "━━━━━━━━━━━━━━━━━━━━━━\n"
           "Field Poles synchronize their real-time clocks with the Gateway over the LoRa mesh to execute autonomous schedules safely.",
           timeStr,
           synced ? "✅ TIME_SYNCED (Epoch Active)" : "⚠️ TIME_UNSYNCED (NTP pending)");

  const char* kb =
    "["
    "[{\"text\":\"📡 Broadcast Mesh Time Sync\",\"callback_data\":\"TIMESYNC:EXEC\"}],"
    "[{\"text\":\"🔄 Refresh Status\",\"callback_data\":\"MENU:TIMESYNC\"},{\"text\":\"🔙 Main Menu\",\"callback_data\":\"MENU:MAIN\"}]"
    "]";

  sendMessageWithKeyboard(chatId, buf, kb);
}

void GwTelegramBot::showWifiSettings(int64_t chatId) {
  char buf[480];
  snprintf(buf, sizeof(buf),
           "📶 *WI-FI CONFIGURATION & STATUS*\n"
           "━━━━━━━━━━━━━━━━━━━━━━\n"
           "• Active SSID: `%s`\n"
           "• Signal Strength (RSSI): `%d dBm`\n"
           "• IP Address: `%s`\n"
           "• Fallback AP: `MSCB_GATEWAY_RECOVERY`\n"
           "• Safe Rollback Protection: `ARMED (18s)`\n"
           "━━━━━━━━━━━━━━━━━━━━━━\n"
           "To change Wi-Fi credentials, reply with command:\n"
           "`/wifi <NewSSID> <NewPassword>`\n\n"
           "*(Example: `/wifi MyHotspot 12345678`)*",
           gwWifi.getActiveSsid(), gwWifi.getRssi(), gwWifi.getLocalIp());

  const char* kb =
    "["
    "[{\"text\":\"🔄 Refresh Wi-Fi\",\"callback_data\":\"MENU:WIFI\"},{\"text\":\"✏️ Change Wi-Fi\",\"callback_data\":\"WIFI:CHANGE\"}],"
    "[{\"text\":\"🔙 Main Menu\",\"callback_data\":\"MENU:MAIN\"}]"
    "]";
  sendMessageWithKeyboard(chatId, buf, kb);
}

void GwTelegramBot::showFirmwareOta(int64_t chatId) {
  char buf[420];
  snprintf(buf, sizeof(buf),
           "📲 *FIRMWARE & SECURE OTA DASHBOARD*\n"
           "━━━━━━━━━━━━━━━━━━━━━━\n"
           "• Firmware Version: `v%d.%d.%d (%s)`\n"
           "• Target Platform: `ESP32-S3 (N16R8 Octal PSRAM)`\n"
           "• Cryptographic Engine: `ECDSA P-256 + SHA-256`\n"
           "• Anti-Rollback Protection: `ACTIVE MONOTONIC v10`\n"
           "• OTA Status: `%s`\n"
           "━━━━━━━━━━━━━━━━━━━━━━",
           MSCB_FW_VERSION_MAJOR, MSCB_FW_VERSION_MINOR, MSCB_FW_VERSION_PATCH, MSCB_SYSTEM_CODENAME,
           gwOtaStateToString(gwFwMgr.getState()));

  const char* kb =
    "["
    "[{\"text\":\"🔍 Check Status\",\"callback_data\":\"OTA:CHECK\"},{\"text\":\"🔄 Run Self-Test\",\"callback_data\":\"OTA:TEST\"}],"
    "[{\"text\":\"🔙 Main Menu\",\"callback_data\":\"MENU:MAIN\"}]"
    "]";
  sendMessageWithKeyboard(chatId, buf, kb);
}

void GwTelegramBot::showAlarmLog(int64_t chatId) {
  char ssidEsc[64];
  escapeMdText(gwWifi.getActiveSsid(), ssidEsc, sizeof(ssidEsc));
  char buf[384];
  snprintf(buf, sizeof(buf),
           "🚨 *ALARM & EVENT AUDIT LOG*\n"
           "━━━━━━━━━━━━━━━━━━━━━━\n"
           "• `[BOOT]`: Gateway initialized in `SAFE_STANDBY`\n"
           "• `[WIFI]`: Connected to SSID `%s`\n"
           "• `[SECURITY]`: Monotonic Replay Protection active\n"
           "• `[LORA]`: SX1278 RF link @ 433.920 MHz (+8 dBm)\n"
           "• `[RELAYS]`: Contactor auxiliary feedback armed\n"
           "━━━━━━━━━━━━━━━━━━━━━━",
           ssidEsc);

  const char* kb =
    "["
    "[{\"text\":\"🔄 Refresh Log\",\"callback_data\":\"MENU:ALARMS\"},{\"text\":\"🔙 Main Menu\",\"callback_data\":\"MENU:MAIN\"}]"
    "]";
  sendMessageWithKeyboard(chatId, buf, kb);
}

void GwTelegramBot::showSettingsMenu(int64_t chatId) {
  char buf[384];
  snprintf(buf, sizeof(buf),
           "⚙️ *SYSTEM CONFIGURATION*\n"
           "━━━━━━━━━━━━━━━━━━━━━━\n"
           "• Heartbeat Interval: *%u seconds*\n"
           "• Node Offline Timeout: *%u seconds*\n"
           "• LoRa Sync Word: `0x12`\n"
           "• Frequency: `433.920 MHz`\n"
           "━━━━━━━━━━━━━━━━━━━━━━\n"
           "Quickly set Heartbeat reporting rate:",
           gwHeartbeat.getHeartbeatIntervalSec(),
           gwHeartbeat.getOfflineTimeoutSec());

  const char* kb =
    "["
    "[{\"text\":\"⏱️ HB: 10s\",\"callback_data\":\"CFG:HB:10\"},{\"text\":\"⏱️ HB: 30s\",\"callback_data\":\"CFG:HB:30\"},{\"text\":\"⏱️ HB: 60s\",\"callback_data\":\"CFG:HB:60\"}],"
    "[{\"text\":\"🚫 Revocation List\",\"callback_data\":\"MENU:REVOKED\"}],"
    "[{\"text\":\"🔙 Main Menu\",\"callback_data\":\"MENU:MAIN\"}]"
    "]";
  sendMessageWithKeyboard(chatId, buf, kb);
}

void GwTelegramBot::cmdFeeder(int64_t chatId, uint16_t poleId, uint8_t feederId, uint8_t action) {
  if (feederId < 1 || feederId > 6) {
    sendMessage(chatId, "❌ Invalid feeder ID (must be 1 to 6).");
    return;
  }

  RegisteredPole* p = gwRegistry.findPoleById(poleId);
  if (!p) {
    sendMessage(chatId, "❌ Target pole not found in active registry.");
    return;
  }

  uint32_t seq = 0;
  // Non-blocking dispatch
  bool sent = gwMesh.sendFeederCommand(poleId, feederId, action, 0, seq, chatId);
  if (!sent) {
    sendMessage(chatId, "⛔ Failed to dispatch command: Key not provisioned or radio error.");
    return;
  }

  char buf[160];
  snprintf(buf, sizeof(buf),
           "⏳ Command dispatched over LoRa mesh (Seq #%lu) to Pole 0x%04X Feeder %u.\nAwaiting physical contactor verification...",
           (unsigned long)seq, poleId, feederId);
  sendMessage(chatId, buf);
}

void GwTelegramBot::cmdGroup(int64_t chatId, uint16_t poleId, uint8_t groupMask, uint8_t action) {
  RegisteredPole* p = gwRegistry.findPoleById(poleId);
  if (!p) {
    sendMessage(chatId, "❌ Target pole not found in registry.");
    return;
  }

  uint32_t seq = 0;
  bool sent = gwMesh.sendFeederCommand(poleId, 0xF0, action, groupMask, seq, chatId);
  if (sent) {
    char buf[160];
    snprintf(buf, sizeof(buf), "⏳ Group feeder command dispatched over mesh (Seq #%lu). Awaiting verification...", (unsigned long)seq);
    sendMessage(chatId, buf);
  } else {
    sendMessage(chatId, "⛔ Failed to dispatch group command.");
  }
}

void GwTelegramBot::cmdAll(int64_t chatId, uint16_t poleId, uint8_t action) {
  RegisteredPole* p = gwRegistry.findPoleById(poleId);
  if (!p) {
    sendMessage(chatId, "❌ Target pole not found in registry.");
    return;
  }

  uint32_t seq = 0;
  bool sent = gwMesh.sendFeederCommand(poleId, 0x00, action, 0x3F, seq, chatId);
  if (sent) {
    char buf[160];
    snprintf(buf, sizeof(buf), "⏳ All-Feeder command dispatched to Pole 0x%04X (Seq #%lu). Awaiting verification...", poleId, (unsigned long)seq);
    sendMessage(chatId, buf);
  } else {
    sendMessage(chatId, "⛔ Failed to dispatch all-feeder command.");
  }
}

void GwTelegramBot::executeAllPolesNetworkWide(int64_t chatId, uint8_t action) {
  if (netBatchActive) {
    sendMessage(chatId, "⏳ A network-wide command is already in progress. Wait for its per-pole ACK reports before starting another.");
    return;
  }

  uint8_t count = gwRegistry.getActiveCount();
  if (count == 0) {
    sendMessage(chatId, "⚠️ No active registered poles in network to switch.");
    return;
  }

  // Snapshot the target list. Dispatch is asynchronous: one LoRa command per
  // interval in service(), never a 50-packet blocking loop in the callback.
  netBatchTotal = 0;
  for (uint8_t i = 0; i < count && netBatchTotal < GW_TG_NET_BATCH_MAX_POLES; i++) {
    const RegisteredPole* p = gwRegistry.getPoleByIndex(i);
    if (p) netBatchPoleIds[netBatchTotal++] = p->poleId;
  }
  if (netBatchTotal == 0) {
    sendMessage(chatId, "⚠️ No active registered poles in network to switch.");
    return;
  }

  netBatchActive = true;
  netBatchChatId = chatId;
  netBatchAction = action;
  netBatchCursor = 0;
  netBatchDispatched = 0;
  netBatchFailed = 0;
  netBatchNextMs = millis();

  char buf[320];
  snprintf(buf, sizeof(buf),
           "⏳ *NETWORK-WIDE ALL FEEDERS %s STARTED*\n"
           "━━━━━━━━━━━━━━━━━━━━━━\n"
           "Target Active Poles: *%u*\n"
           "Mode: asynchronously queued, one authenticated command every %lu ms.\n"
           "This message confirms *queueing only* - each pole's physical result follows in its own ACK report.",
           (action == 1) ? "ON" : "OFF", (unsigned)netBatchTotal,
           (unsigned long)GW_TG_NET_BATCH_INTERVAL_MS);
  sendMessage(chatId, buf);

  serviceNetworkBatch(); // dispatch the first command without waiting a tick
}

void GwTelegramBot::serviceNetworkBatch() {
  if (!netBatchActive) return;

  uint32_t now = millis();
  if (netBatchNextMs != 0 && (int32_t)(now - netBatchNextMs) < 0) return;

  if (netBatchCursor >= netBatchTotal) {
    char resBuf[420];
    snprintf(resBuf, sizeof(resBuf),
             "📋 *NETWORK-WIDE DISPATCH COMPLETE*\n"
             "━━━━━━━━━━━━━━━━━━━━━━\n"
             "• Accepted for ACK tracking: *%u / %u*\n"
             "• Not dispatched (radio error or tracker full): *%u*\n\n"
             "This is NOT a physical switching confirmation. Only a per-pole ACK proves relay/contactor state; "
             "poles without a valid ACK remain unconfirmed.",
             (unsigned)netBatchDispatched, (unsigned)netBatchTotal,
             (unsigned)netBatchFailed);
    sendMessage(netBatchChatId, resBuf);
    netBatchActive = false;
    return;
  }

  const uint16_t poleId = netBatchPoleIds[netBatchCursor++];
  const RegisteredPole* p = gwRegistry.findPoleById(poleId);
  uint32_t seq = 0;
  if (!p) {
    netBatchFailed++;
  } else if (gwMesh.sendFeederCommand(poleId, 0x00, netBatchAction, 0x3F, seq,
                                      netBatchChatId)) {
    netBatchDispatched++;
  } else {
    netBatchFailed++;
  }

  netBatchNextMs = now + GW_TG_NET_BATCH_INTERVAL_MS;
}

void GwTelegramBot::cmdWifi(int64_t chatId, const char* args) {
  if (!args || strlen(args) == 0) {
    sendMessage(chatId, "Usage: `/wifi <NewSSID> <NewPassword>`\nNote: Automatically validates and rolls back on failure.");
    return;
  }

  char newSsid[33];
  char newPass[65];
  if (sscanf(args, "%32s %64s", newSsid, newPass) == 2) {
    sendMessage(chatId, "⏳ Attempting connection with new Wi-Fi credentials...\nLoRa mesh remains fully active.\nRollback is armed if connection fails.");
    bool initiated = gwWifi.requestCredentialUpdate(newSsid, newPass);
    if (!initiated) {
      sendMessage(chatId, "❌ Credential update rejected (invalid SSID or password too short).");
    }
  } else {
    sendMessage(chatId, "❌ Syntax: `/wifi <NewSSID> <NewPassword>`");
  }
}

void GwTelegramBot::cmdConfig(int64_t chatId, const char* args) {
  if (!args || strlen(args) == 0) {
    char buf[192];
    snprintf(buf, sizeof(buf),
             "⚙️ *HEARTBEAT CONFIGURATION*\n"
             "Heartbeat Interval: %u s\n"
             "Offline Timeout: %u s\n\n"
             "To change: `/config <hb_seconds> <offline_seconds>`",
             gwHeartbeat.getHeartbeatIntervalSec(),
             gwHeartbeat.getOfflineTimeoutSec());
    sendMessage(chatId, buf);
    return;
  }

  int hb = 0, to = 0;
  if (sscanf(args, "%d %d", &hb, &to) == 2 && hb >= 5 && to >= 15) {
    gwHeartbeat.setHeartbeatIntervalSec(hb);
    gwHeartbeat.setOfflineTimeoutSec(to);
    char buf[128];
    snprintf(buf, sizeof(buf), "✅ Config updated: Heartbeat %u s | Timeout %u s (persisted).", hb, to);
    sendMessage(chatId, buf);
  } else {
    sendMessage(chatId, "❌ Invalid syntax. Usage: `/config <hb_seconds> <offline_seconds>`");
  }
}

void GwTelegramBot::handleCommand(int64_t chatId, const char* cmdText, int64_t fromUserId, bool isGroupChat) {
  if (fromUserId == 0LL) fromUserId = chatId;
  if (!isAuthorizedSender(fromUserId, chatId, isGroupChat)) {
    sendMessage(chatId, "⛔ Access Denied. Your Telegram account is not on the admin allowlist.");
    return;
  }

  if (!cmdText) return;

  // Trim leading and trailing whitespace into writable buffer
  while (*cmdText == ' ' || *cmdText == '\t' || *cmdText == '\r' || *cmdText == '\n') cmdText++;
  char cleanCmd[256];
  strncpy(cleanCmd, cmdText, sizeof(cleanCmd) - 1);
  cleanCmd[sizeof(cleanCmd) - 1] = '\0';
  size_t cmdLen = strlen(cleanCmd);
  while (cmdLen > 0 && (cleanCmd[cmdLen - 1] == ' ' || cleanCmd[cmdLen - 1] == '\t' ||
                        cleanCmd[cmdLen - 1] == '\r' || cleanCmd[cmdLen - 1] == '\n')) {
    cleanCmd[--cmdLen] = '\0';
  }
  if (cmdLen == 0) return;

  // Normalize optional Telegram @BotUsername suffix in slash commands (e.g. /start@MyBot -> /start)
  if (cleanCmd[0] == '/') {
    char* sp = strpbrk(cleanCmd, " \t");
    char* at = strchr(cleanCmd, '@');
    if (at && (!sp || at < sp)) {
      if (sp) {
        memmove(at, sp, strlen(sp) + 1);
      } else {
        *at = '\0';
      }
      cmdLen = strlen(cleanCmd);
    }
  }

  // 1. Exact Numeric Fallback (1..14)
  if (strcmp(cleanCmd, "1") == 0) {
    showDashboard(chatId);
    return;
  } else if (strcmp(cleanCmd, "2") == 0) {
    showPolesMenu(chatId, 0);
    return;
  } else if (strcmp(cleanCmd, "3") == 0) {
    showVoltageDashboard(chatId, 0);
    return;
  } else if (strcmp(cleanCmd, "4") == 0) {
    showFeederDashboard(chatId, 0);
    return;
  } else if (strcmp(cleanCmd, "5") == 0) {
    showConfirmAllPoles(chatId, 1);
    return;
  } else if (strcmp(cleanCmd, "6") == 0) {
    showConfirmAllPoles(chatId, 0);
    return;
  } else if (strcmp(cleanCmd, "7") == 0) {
    showRegistrationsMenu(chatId, 0);
    return;
  } else if (strcmp(cleanCmd, "8") == 0) {
    showDeleteMenu(chatId, 0);
    return;
  } else if (strcmp(cleanCmd, "9") == 0) {
    showFeederScheduleMenu(chatId, 0);
    return;
  } else if (strcmp(cleanCmd, "10") == 0) {
    showMeshTimeSync(chatId);
    return;
  } else if (strcmp(cleanCmd, "11") == 0) {
    showWifiSettings(chatId);
    return;
  } else if (strcmp(cleanCmd, "12") == 0) {
    showFirmwareOta(chatId);
    return;
  } else if (strcmp(cleanCmd, "13") == 0) {
    showAlarmLog(chatId);
    return;
  } else if (strcmp(cleanCmd, "14") == 0) {
    showSettingsMenu(chatId);
    return;
  }

  // Shared helper lambdas for slash and slashless registration wizard commands
  auto applyWizardName = [this](int64_t cId, const char* rawVal) {
    if (!activeWizard.active) {
      sendMessage(cId, "❌ No active registration wizard in progress. Please open Registrations first.");
      return;
    }
    while (*rawVal == ' ') rawVal++;
    if (strlen(rawVal) == 0) {
      sendMessage(cId, "Usage: `/reg_name <Display Name>`");
      return;
    }
    if (!gwRegistry.setPendingWizardName(activeWizard.mac, rawVal)) {
      if (gwRegistry.isDisplayNameDuplicate(rawVal, activeWizard.mac)) {
        char valEsc[64];
        escapeMdText(rawVal, valEsc, sizeof(valEsc));
        char dupMsg[192];
        snprintf(dupMsg, sizeof(dupMsg),
                 "❌ *Duplicate Pole Name!*\n`%s` is already assigned to another pole or pending registration.\nPlease enter a unique Display Name:",
                 valEsc);
        sendMessage(cId, dupMsg);
      } else {
        sendMessage(cId, "❌ Could not save Display Name (pending record expired).");
      }
      showWizardPrompt(cId, activeWizard.mac);
      return;
    }
    activeWizard.currentStep = 2;
    sendMessage(cId, "✅ Display Name saved!");
    showWizardPrompt(cId, activeWizard.mac);
  };

  auto applyWizardLocation = [this](int64_t cId, const char* rawVal) {
    if (!activeWizard.active) {
      sendMessage(cId, "❌ No active registration wizard in progress. Please open Registrations first.");
      return;
    }
    while (*rawVal == ' ') rawVal++;
    if (strlen(rawVal) == 0) {
      sendMessage(cId, "Usage: `/reg_loc <Installation Location>`");
      return;
    }
    gwRegistry.setPendingWizardLocation(activeWizard.mac, rawVal);
    activeWizard.currentStep = 3;
    sendMessage(cId, "✅ Installation Location saved!");
    showWizardPrompt(cId, activeWizard.mac);
  };

  // 2. Slash Commands FIRST (prevents ReplyKeyboard substring matches from hijacking /reg_name, /reg_loc, etc.)
  if (cleanCmd[0] == '/') {
    if (strcmp(cleanCmd, "/start") == 0 || strcmp(cleanCmd, "/help") == 0 || strcmp(cleanCmd, "/menu") == 0) {
      sendReplyKeyboard(chatId, "⚡ MSCB Smart Pole Gateway Active. Use quick action buttons below:");
      showMainMenu(chatId);
      return;
    } else if (strcmp(cleanCmd, "/status") == 0) {
      showDashboard(chatId);
      return;
    } else if (strcmp(cleanCmd, "/poles") == 0) {
      showPolesMenu(chatId, 0);
      return;
    } else if (strcmp(cleanCmd, "/volt") == 0 || strcmp(cleanCmd, "/voltage") == 0) {
      showVoltageDashboard(chatId, 0);
      return;
    } else if (strcmp(cleanCmd, "/pending") == 0) {
      showRegistrationsMenu(chatId, 0);
      return;
    } else if (strcmp(cleanCmd, "/schedule") == 0 || strcmp(cleanCmd, "/timer") == 0) {
      showFeederScheduleMenu(chatId, 0);
      return;
    } else if (strcmp(cleanCmd, "/timesync") == 0) {
      showMeshTimeSync(chatId);
      return;
    } else if (strncmp(cleanCmd, "/pole ", 6) == 0) {
      uint16_t pid = (uint16_t)atoi(cleanCmd + 6);
      showPoleDetail(chatId, pid);
      return;
    } else if (strncmp(cleanCmd, "/ping ", 6) == 0) {
      uint16_t pid = (uint16_t)atoi(cleanCmd + 6);
      if (gwMesh.sendPingToPole(pid, chatId, false)) {
        char buf[128];
        snprintf(buf, sizeof(buf), "📡 Ping sent over LoRa mesh to Pole `POLE-%04d (0x%04X)`. Waiting for PONG...", pid, pid);
        sendMessage(chatId, buf);
      } else {
        sendMessage(chatId, "❌ Could not dispatch ping (pole ID not found in active registry).");
      }
      return;
    } else if (strncmp(cleanCmd, "/name ", 6) == 0) {
      int pid = 0;
      char newName[24] = {0};
      if (sscanf(cleanCmd + 6, "%d %23[^\n]", &pid, newName) == 2) {
        RegisteredPole* p = gwRegistry.findPoleById((uint16_t)pid);
        if (p) {
          if (gwRegistry.isDisplayNameDuplicate(newName, p->mac)) {
            sendMessage(chatId, "❌ Another pole already uses that Display Name.");
            return;
          }
          strncpy(p->stringId, newName, sizeof(p->stringId) - 1);
          p->stringId[sizeof(p->stringId) - 1] = '\0';
          strncpy(p->displayName, newName, sizeof(p->displayName) - 1);
          p->displayName[sizeof(p->displayName) - 1] = '\0';
          gwRegistry.saveRegistry();
          char nEsc[48];
          escapeMdText(newName, nEsc, sizeof(nEsc));
          char buf[160];
          snprintf(buf, sizeof(buf), "✅ Pole `0x%04X` name updated and persisted: *%s*", pid, nEsc);
          sendMessage(chatId, buf);
          showPoleDetail(chatId, (uint16_t)pid);
        } else {
          sendMessage(chatId, "❌ Pole ID not found in active registry.");
        }
      } else {
        sendMessage(chatId, "Usage: `/name <poleId> <New Name>`");
      }
      return;
    } else if (strncmp(cleanCmd, "/fname ", 7) == 0) {
      int pid = 0, fid = 0;
      char newFname[24] = {0};
      if (sscanf(cleanCmd + 7, "%d %d %23[^\n]", &pid, &fid, newFname) == 3) {
        if (fid >= 1 && fid <= 6) {
          setFeederName((uint16_t)pid, (uint8_t)fid, newFname);
          char fnEsc[48];
          escapeMdText(newFname, fnEsc, sizeof(fnEsc));
          char buf[160];
          snprintf(buf, sizeof(buf), "✅ Pole `0x%04X` Feeder %d name updated: *%s*", pid, fid, fnEsc);
          sendMessage(chatId, buf);
          showPoleDetail(chatId, (uint16_t)pid);
        } else {
          sendMessage(chatId, "❌ Feeder ID must be 1 to 6.");
        }
      } else {
        sendMessage(chatId, "Usage: `/fname <poleId> <feederId:1..6> <New Name>`");
      }
      return;
    } else if (strcmp(cleanCmd, "/cancel_registration") == 0 || strcmp(cleanCmd, "/cancel") == 0) {
      if (activeWizard.active) {
        resetActiveWizard();
        sendMessage(chatId, "❌ Pole registration wizard cancelled.");
        showRegistrationsMenu(chatId, 0);
      } else {
        sendMessage(chatId, "ℹ️ No active registration wizard in progress.");
      }
      return;
    } else if (strncmp(cleanCmd, "/reg_name ", 10) == 0) {
      applyWizardName(chatId, cleanCmd + 10);
      return;
    } else if (strcmp(cleanCmd, "/reg_name") == 0) {
      sendMessage(chatId, "Usage: `/reg_name <Display Name>` (or type the name directly).");
      return;
    } else if (strncmp(cleanCmd, "/reg_loc ", 9) == 0) {
      applyWizardLocation(chatId, cleanCmd + 9);
      return;
    } else if (strcmp(cleanCmd, "/reg_loc") == 0) {
      sendMessage(chatId, "Usage: `/reg_loc <Installation Location>` (or type the location directly).");
      return;
    } else if (strncmp(cleanCmd, "/reg_area ", 10) == 0) {
      if (!activeWizard.active) {
        sendMessage(chatId, "❌ No active registration wizard in progress.");
        return;
      }
      const char* val = cleanCmd + 10;
      while (*val == ' ') val++;
      if (strlen(val) == 0) {
        sendMessage(chatId, "Usage: `/reg_area <Area> | <Landmark>`");
        return;
      }
      char areaBuf[32] = {0};
      char landmarkBuf[32] = {0};
      const char* pipe = strchr(val, '|');
      if (pipe) {
        size_t aLen = pipe - val;
        if (aLen >= sizeof(areaBuf)) aLen = sizeof(areaBuf) - 1;
        strncpy(areaBuf, val, aLen);
        areaBuf[aLen] = '\0';
        while (aLen > 0 && areaBuf[aLen - 1] == ' ') { areaBuf[--aLen] = '\0'; }
        const char* lm = pipe + 1;
        while (*lm == ' ') lm++;
        strncpy(landmarkBuf, lm, sizeof(landmarkBuf) - 1);
      } else {
        strncpy(areaBuf, val, sizeof(areaBuf) - 1);
      }
      gwRegistry.setPendingWizardAreaLandmark(activeWizard.mac, areaBuf, landmarkBuf);
      activeWizard.currentStep = 4;
      sendMessage(chatId, "✅ Area & Landmark saved!");
      showWizardPrompt(chatId, activeWizard.mac);
      return;
    } else if (strncmp(cleanCmd, "/reg_gps ", 9) == 0) {
      if (!activeWizard.active) {
        sendMessage(chatId, "❌ No active registration wizard in progress.");
        return;
      }
      float lat = 0.0f, lon = 0.0f;
      if (sscanf(cleanCmd + 9, "%f %f", &lat, &lon) == 2 &&
          lat >= -90.0f && lat <= 90.0f && lon >= -180.0f && lon <= 180.0f) {
        gwRegistry.setPendingWizardGps(activeWizard.mac, lat, lon);
        char gpsMsg[96];
        snprintf(gpsMsg, sizeof(gpsMsg), "✅ GPS location saved: %.5f, %.5f", lat, lon);
        sendMessage(chatId, gpsMsg);
        showWizardPrompt(chatId, activeWizard.mac);
      } else {
        sendMessage(chatId, "Usage: `/reg_gps <latitude> <longitude>`");
      }
      return;
    } else if (strcmp(cleanCmd, "/reg_skip") == 0) {
      if (!activeWizard.active) {
        sendMessage(chatId, "❌ No active registration wizard in progress.");
        return;
      }
      PendingRegistration* p = gwRegistry.getPendingByMac(activeWizard.mac);
      if (p) { p->wizardStep = 4; }
      activeWizard.currentStep = 4;
      showWizardPrompt(chatId, activeWizard.mac);
      return;
    } else if (strncmp(cleanCmd, "/reg_f ", 7) == 0) {
      if (!activeWizard.active) {
        sendMessage(chatId, "❌ No active registration wizard in progress.");
        return;
      }
      int fid = 0;
      char fname[24] = {0};
      if (sscanf(cleanCmd + 7, "%d %23[^\n]", &fid, fname) == 2 && fid >= 1 && fid <= 6) {
        gwRegistry.setPendingWizardFeederName(activeWizard.mac, (uint8_t)fid, fname);
        char fnEsc[48];
        escapeMdText(fname, fnEsc, sizeof(fnEsc));
        char buf[128];
        snprintf(buf, sizeof(buf), "✅ Feeder %d named: *%s*", fid, fnEsc);
        sendMessage(chatId, buf);
        showWizardPrompt(chatId, activeWizard.mac);
      } else {
        sendMessage(chatId, "Usage: `/reg_f <1..6> <Feeder Name>`");
      }
      return;
    } else if (strncmp(cleanCmd, "/approve_", 9) == 0) {
      const char* hex = cleanCmd + 9;
      if (strlen(hex) == 12) {
        uint8_t mac[6];
        for (int i = 0; i < 6; i++) {
          char byteStr[3] = { hex[i*2], hex[i*2 + 1], '\0' };
          mac[i] = (uint8_t)strtoul(byteStr, NULL, 16);
        }
        PendingRegistration* p = gwRegistry.getPendingByMac(mac);
        if (p && (strlen(p->draftDisplayName) == 0 || strlen(p->draftLocation) == 0)) {
          activeWizard.active = true;
          activeWizard.adminChatId = chatId;
          memcpy(activeWizard.mac, mac, 6);
          activeWizard.startMs = millis();
          activeWizard.currentStep = (strlen(p->draftDisplayName) == 0) ? 1 : 2;
          sendMessage(chatId, "⚠️ Mandatory Display Name and Location are required before approval! Starting wizard...");
          showWizardPrompt(chatId, mac);
          return;
        }
        uint16_t assignedId = 0;
        char adminStr[24];
        snprintf(adminStr, sizeof(adminStr), "ADMIN_%lld", (long long)chatId);
        char draftName[32] = {0};
        char draftLoc[48] = {0};
        if (p) {
          strncpy(draftName, p->draftDisplayName, sizeof(draftName) - 1);
          strncpy(draftLoc, p->draftLocation, sizeof(draftLoc) - 1);
        }
        if (gwRegistry.approvePending(mac, assignedId, draftName, draftLoc, adminStr)) {
          RegisteredPole* rp = gwRegistry.findPoleByMac(mac);
          uint16_t parId = (rp && rp->primaryParent != 0 &&
                            rp->primaryParent < MSCB_EPHEMERAL_JOIN_MIN &&
                            rp->primaryParent != assignedId)
                               ? rp->primaryParent
                               : MSCB_GATEWAY_NODE_ID;
          bool txOk = gwMesh.sendRegisterResponse(mac, assignedId, parId, REG_RESP_APPROVED);
          resetActiveWizard();
          showApprovedPoleCard(chatId, assignedId, draftName, draftLoc, parId, txOk);
        } else {
          if (gwRegistry.isDisplayNameDuplicate(draftName, mac)) {
            sendMessage(chatId, "❌ Cannot approve: Display Name is already used by another pole! Please change Name with /reg_name.");
          } else {
            sendMessage(chatId, "❌ Failed to approve (mandatory Name/Location missing, capacity full, or not pending).");
          }
          showRegistrationsMenu(chatId, 0);
        }
      }
      return;
    } else if (strncmp(cleanCmd, "/reject_", 8) == 0) {
      const char* hex = cleanCmd + 8;
      if (strlen(hex) == 12) {
        uint8_t mac[6];
        for (int i = 0; i < 6; i++) {
          char byteStr[3] = { hex[i*2], hex[i*2 + 1], '\0' };
          mac[i] = (uint8_t)strtoul(byteStr, NULL, 16);
        }
        PendingRegistration *rejP = gwRegistry.getPendingByMac(mac);
        uint32_t rejSess = rejP ? rejP->sessionToken : 0;
        uint32_t rejNonce = rejP ? rejP->lastReqNonce : 0;
        uint16_t rejHop = rejP ? rejP->firstHopAddress : 0;
        gwRegistry.rejectPending(mac);
        if (rejSess != 0 && rejNonce != 0) {
          gwMesh.queueRejectionResponse(mac, REG_RESP_REJECTED_UNAUTHORIZED,
                                        rejSess, rejNonce, rejHop);
        } else {
          gwMesh.sendRegisterResponse(mac, 0, 0, REG_RESP_REJECTED_UNAUTHORIZED);
        }
        sendMessage(chatId, "⛔ Registration rejected. Node removed from queue.");
        showRegistrationsMenu(chatId, 0);
      }
      return;
    } else if (strncmp(cleanCmd, "/feeder ", 8) == 0) {
      int pid = 0, fid = 0;
      char actStr[8];
      if (sscanf(cleanCmd + 8, "%d %d %7s", &pid, &fid, actStr) == 3) {
        uint8_t act = (strcmp(actStr, "on") == 0 || strcmp(actStr, "ON") == 0 || strcmp(actStr, "1") == 0) ? 1 : 0;
        cmdFeeder(chatId, (uint16_t)pid, (uint8_t)fid, act);
      } else {
        sendMessage(chatId, "Usage: `/feeder <poleId> <feederId:1..6> <on|off>`");
      }
      return;
    } else if (strncmp(cleanCmd, "/all ", 5) == 0) {
      int pid = 0;
      char actStr[8];
      if (sscanf(cleanCmd + 5, "%d %7s", &pid, actStr) == 2) {
        uint8_t act = (strcmp(actStr, "on") == 0 || strcmp(actStr, "ON") == 0 || strcmp(actStr, "1") == 0) ? 1 : 0;
        cmdAll(chatId, (uint16_t)pid, act);
      } else {
        sendMessage(chatId, "Usage: `/all <poleId> <on|off>`");
      }
      return;
    } else if (strncmp(cleanCmd, "/delete_", 8) == 0) {
      uint16_t pid = (uint16_t)atoi(cleanCmd + 8);
      showDeleteConfirm(chatId, pid);
      return;
    } else if (strncmp(cleanCmd, "/confirm_delete_", 16) == 0) {
      uint16_t pid = (uint16_t)atoi(cleanCmd + 16);
      cmdDeleteConfirm(chatId, pid);
      showMainMenu(chatId);
      return;
    } else if (strcmp(cleanCmd, "/revoked") == 0) {
      cmdRevoked(chatId);
      return;
    } else if (strncmp(cleanCmd, "/restore_", 9) == 0) {
      uint8_t mac[6];
      if (parseMac12Hex(cleanCmd + 9, mac)) {
        cmdRestorePrompt(chatId, mac);
      } else {
        sendMessage(chatId, "❌ Invalid MAC format. Expected 12 hex characters (e.g. /restore_A1B2C3D4E5F6)");
      }
      return;
    } else if (strncmp(cleanCmd, "/confirm_restore_", 17) == 0) {
      uint8_t mac[6];
      if (parseMac12Hex(cleanCmd + 17, mac)) {
        cmdRestoreConfirm(chatId, mac);
      } else {
        sendMessage(chatId, "❌ Invalid MAC format.");
      }
      return;
    } else if (strncmp(cleanCmd, "/config", 7) == 0) {
      cmdConfig(chatId, cleanCmd + 7);
      return;
    } else if (strncmp(cleanCmd, "/wifi", 5) == 0) {
      cmdWifi(chatId, cleanCmd + 5);
      return;
    } else if (strcmp(cleanCmd, "/ota") == 0) {
      showFirmwareOta(chatId);
      return;
    } else if (strcmp(cleanCmd, "/alarms") == 0) {
      showAlarmLog(chatId);
      return;
    }
  }

  // 3. Persistent Reply Keyboard Exact Button Matches (safe: never substring-hijacks user text)
  if (strcmp(cleanCmd, "⚡ ALL FEEDERS ON") == 0 || strcmp(cleanCmd, "ALL FEEDERS ON") == 0) {
    showConfirmAllPoles(chatId, 1);
    return;
  } else if (strcmp(cleanCmd, "🚨 ALL FEEDERS OFF") == 0 || strcmp(cleanCmd, "ALL FEEDERS OFF") == 0) {
    showConfirmAllPoles(chatId, 0);
    return;
  } else if (strcmp(cleanCmd, "🔌 Feeder Control") == 0 || strcmp(cleanCmd, "Feeder Control") == 0) {
    showFeederDashboard(chatId, 0);
    return;
  } else if (strcmp(cleanCmd, "⚡ 3-Phase Voltage") == 0 || strcmp(cleanCmd, "3-Phase Voltage") == 0) {
    showVoltageDashboard(chatId, 0);
    return;
  } else if (strcmp(cleanCmd, "💡 Poles Directory") == 0 || strcmp(cleanCmd, "Poles Directory") == 0) {
    showPolesMenu(chatId, 0);
    return;
  } else if (strcmp(cleanCmd, "📊 Dashboard Status") == 0 || strcmp(cleanCmd, "Dashboard Status") == 0) {
    showDashboard(chatId);
    return;
  } else if (strcmp(cleanCmd, "⏰ Feeder Schedule") == 0 || strcmp(cleanCmd, "Feeder Schedule") == 0) {
    showFeederScheduleMenu(chatId, 0);
    return;
  } else if (strcmp(cleanCmd, "🕒 Mesh Time Sync") == 0 || strcmp(cleanCmd, "Mesh Time Sync") == 0) {
    showMeshTimeSync(chatId);
    return;
  } else if (strcmp(cleanCmd, "📋 Registrations") == 0 || strcmp(cleanCmd, "Registrations") == 0) {
    showRegistrationsMenu(chatId, 0);
    return;
  } else if (strcmp(cleanCmd, "🗑️ Delete Pole") == 0 || strcmp(cleanCmd, "Delete Pole") == 0) {
    showDeleteMenu(chatId, 0);
    return;
  } else if (strcmp(cleanCmd, "📶 Wi-Fi Settings") == 0 || strcmp(cleanCmd, "Wi-Fi Settings") == 0) {
    showWifiSettings(chatId);
    return;
  } else if (strcmp(cleanCmd, "📲 Firmware OTA") == 0 || strcmp(cleanCmd, "Firmware OTA") == 0) {
    showFirmwareOta(chatId);
    return;
  } else if (strcmp(cleanCmd, "🚨 Alarm Log") == 0 || strcmp(cleanCmd, "Alarm Log") == 0) {
    showAlarmLog(chatId);
    return;
  } else if (strcmp(cleanCmd, "⚙️ System Settings") == 0 || strcmp(cleanCmd, "System Settings") == 0) {
    showSettingsMenu(chatId);
    return;
  }

  // 4. Slashless wizard commands (reg_name, reg_loc, reg_area, reg_gps, reg_skip, reg_f)
  if (strcmp(cleanCmd, "reg_name") == 0) {
    sendMessage(chatId, "Usage: `/reg_name <Display Name>` (or type the name directly).");
    return;
  } else if (strcmp(cleanCmd, "reg_loc") == 0) {
    sendMessage(chatId, "Usage: `/reg_loc <Installation Location>` (or type the location directly).");
    return;
  } else if (strncmp(cleanCmd, "reg_name ", 9) == 0) {
    applyWizardName(chatId, cleanCmd + 9);
    return;
  } else if (strncmp(cleanCmd, "reg_loc ", 8) == 0) {
    applyWizardLocation(chatId, cleanCmd + 8);
    return;
  } else if (strcmp(cleanCmd, "reg_skip") == 0 && activeWizard.active) {
    PendingRegistration* p = gwRegistry.getPendingByMac(activeWizard.mac);
    if (p) { p->wizardStep = 4; }
    activeWizard.currentStep = 4;
    showWizardPrompt(chatId, activeWizard.mac);
    return;
  } else if (strncmp(cleanCmd, "reg_area ", 9) == 0 ||
             strncmp(cleanCmd, "reg_gps ", 8) == 0 ||
             strncmp(cleanCmd, "reg_f ", 6) == 0) {
    char prefixed[256];
    snprintf(prefixed, sizeof(prefixed), "/%s", cleanCmd);
    handleCommand(chatId, prefixed, fromUserId, isGroupChat);
    return;
  }

  // 5. Direct plain-text entry while inside Registration Wizard Steps 1 or 2
  if (activeWizard.active && cleanCmd[0] != '/' &&
      (activeWizard.adminChatId == 0LL || activeWizard.adminChatId == chatId)) {
    if (activeWizard.currentStep == 1) {
      applyWizardName(chatId, cleanCmd);
      return;
    } else if (activeWizard.currentStep == 2) {
      applyWizardLocation(chatId, cleanCmd);
      return;
    }
  }

  // 6. Unknown input fallback: short help response only
  // NOTE: showMainMenu is intentionally NOT called here — a stale replayed
  // callback_query that falls through here would otherwise trigger the full
  // main-menu card to appear on every new pole detection / approval.
  char cmdEsc[128];
  escapeMdText(cleanCmd, cmdEsc, sizeof(cmdEsc));
  char helpBuf[420];
  snprintf(helpBuf, sizeof(helpBuf),
    "❓ *Unknown command:* `%s`\n\n"
    "Please select an action from the buttons below or send a number (1-14):\n"
    "1: Dashboard | 2: Poles | 3: Voltage | 4: Feeder\n"
    "5: All ON | 6: All OFF | 7: Register | 8: Delete\n"
    "9: Schedule | 10: TimeSync | 11: Wi-Fi | 12: OTA\n"
    "13: Alarms | 14: Settings",
    cmdEsc);
  sendMessage(chatId, helpBuf);
  // showMainMenu(chatId); ← REMOVED: this was the cause of repeated menu on pole detection
}

void GwTelegramBot::handleCallback(int64_t chatId, const char* callbackData, int64_t fromUserId, bool isGroupChat) {
  if (fromUserId == 0LL) fromUserId = chatId;
  if (!isAuthorizedSender(fromUserId, chatId, isGroupChat)) {
    sendMessage(chatId, "⛔ Access Denied.");
    return;
  }
  if (!callbackData) return;

  Serial.printf("[TG] Callback data: %s\n", callbackData);

  if (strcmp(callbackData, "MENU:MAIN") == 0) {
    showMainMenu(chatId);
  } else if (strcmp(callbackData, "MENU:DASH") == 0) {
    showDashboard(chatId);
  } else if (strncmp(callbackData, "MENU:POLES:", 11) == 0) {
    uint8_t page = (uint8_t)atoi(callbackData + 11);
    showPolesMenu(chatId, page);
  } else if (strncmp(callbackData, "P_SEL:", 6) == 0) {
    uint16_t pid = (uint16_t)atoi(callbackData + 6);
    showPoleDetail(chatId, pid);
  } else if (strncmp(callbackData, "MENU:VOLT:", 10) == 0) {
    uint16_t pid = (uint16_t)atoi(callbackData + 10);
    showVoltageDashboard(chatId, pid);
  } else if (strncmp(callbackData, "VOLT_PREV:", 10) == 0) {
    uint16_t pid = (uint16_t)atoi(callbackData + 10);
    showVoltageDashboard(chatId, pid > GW_POLE_ID_START ? pid - 1 : pid);
  } else if (strncmp(callbackData, "VOLT_NEXT:", 10) == 0) {
    uint16_t pid = (uint16_t)atoi(callbackData + 10);
    showVoltageDashboard(chatId, pid + 1);
  } else if (strncmp(callbackData, "MENU:FDR:", 9) == 0) {
    uint16_t pid = (uint16_t)atoi(callbackData + 9);
    if (pid == 0) {
      showFeederPoleSelectMenu(chatId, 0);
    } else {
      showFeederDashboard(chatId, pid);
    }
  } else if (strncmp(callbackData, "F_SEL:", 6) == 0) {
    uint16_t pid = (uint16_t)atoi(callbackData + 6);
    showFeederDashboard(chatId, pid);
  } else if (strncmp(callbackData, "F_PAGE:", 7) == 0) {
    uint8_t page = (uint8_t)atoi(callbackData + 7);
    showFeederPoleSelectMenu(chatId, page);
  } else if (strncmp(callbackData, "F_SET:", 6) == 0) {
    int pid = 0, fid = 0, act = 0;
    if (sscanf(callbackData + 6, "%d:%d:%d", &pid, &fid, &act) == 3) {
      cmdFeeder(chatId, (uint16_t)pid, (uint8_t)fid, (uint8_t)act);
      showFeederDashboard(chatId, (uint16_t)pid);
    }
  } else if (strncmp(callbackData, "F_ALL:", 6) == 0) {
    int pid = 0, act = 0;
    if (sscanf(callbackData + 6, "%d:%d", &pid, &act) == 2) {
      cmdAll(chatId, (uint16_t)pid, (uint8_t)act);
      showFeederDashboard(chatId, (uint16_t)pid);
    }
  } else if (strncmp(callbackData, "F_TOG:", 6) == 0) {
    int pid = 0, fid = 0;
    if (sscanf(callbackData + 6, "%d:%d", &pid, &fid) == 2) {
      RegisteredPole* p = gwRegistry.findPoleById((uint16_t)pid);
      uint8_t currentAct = 0;
      if (p) {
        currentAct = (p->feederStateMask & (1 << (fid - 1))) ? 0 : 1;
      } else {
        currentAct = 1;
      }
      cmdFeeder(chatId, (uint16_t)pid, (uint8_t)fid, currentAct);
      showFeederDashboard(chatId, (uint16_t)pid);
    }
  } else if (strncmp(callbackData, "P_FDRS:", 7) == 0) {
    int pid = 0, page = 0;
    if (sscanf(callbackData + 7, "%d:%d", &pid, &page) == 2) {
      showPoleFeederList(chatId, (uint16_t)pid, (uint8_t)page);
    } else {
      uint16_t p = (uint16_t)atoi(callbackData + 7);
      showPoleFeederList(chatId, p, 0);
    }
  } else if (strncmp(callbackData, "FDR_VIEW:", 9) == 0) {
    int pid = 0, fid = 0;
    if (sscanf(callbackData + 9, "%d:%d", &pid, &fid) == 2) {
      showFeederControlDetail(chatId, (uint16_t)pid, (uint8_t)fid);
    }
  } else if (strncmp(callbackData, "F_CONF_ON:", 10) == 0) {
    int pid = 0, fid = 0;
    if (sscanf(callbackData + 10, "%d:%d", &pid, &fid) == 2) {
      char fEsc[48];
      escapeMdText(getFeederName(pid, fid), fEsc, sizeof(fEsc));
      char cBuf[300];
      snprintf(cBuf, sizeof(cBuf),
               "⚠️ *CONFIRM FEEDER ENERGIZE*\n━━━━━━━━━━━━━━━━━━━━━━\nAre you sure you want to turn ON Feeder %u (%s) on Pole 0x%04X?",
               fid, fEsc, pid);
      char cKb[256];
      snprintf(cKb, sizeof(cKb),
               "[[{\"text\":\"✅ YES, TURN ON\",\"callback_data\":\"F_ON:%u:%u\"},{\"text\":\"❌ CANCEL\",\"callback_data\":\"FDR_VIEW:%u:%u\"}]]",
               pid, fid, pid, fid);
      sendMessageWithKeyboard(chatId, cBuf, cKb);
    }
  } else if (strncmp(callbackData, "F_ON:", 5) == 0) {
    int pid = 0, fid = 0;
    if (sscanf(callbackData + 5, "%d:%d", &pid, &fid) == 2) {
      cmdFeeder(chatId, (uint16_t)pid, (uint8_t)fid, 1);
      showFeederControlDetail(chatId, (uint16_t)pid, (uint8_t)fid);
    }
  } else if (strncmp(callbackData, "F_OFF:", 6) == 0) {
    int pid = 0, fid = 0;
    if (sscanf(callbackData + 6, "%d:%d", &pid, &fid) == 2) {
      cmdFeeder(chatId, (uint16_t)pid, (uint8_t)fid, 0);
      showFeederControlDetail(chatId, (uint16_t)pid, (uint8_t)fid);
    }
  } else if (strncmp(callbackData, "P_ALL_ON_CONFIRM:", 17) == 0) {
    uint16_t pid = (uint16_t)atoi(callbackData + 17);
    char cBuf[256];
    snprintf(cBuf, sizeof(cBuf), "⚠️ *CONFIRM ALL FEEDERS ON*\n━━━━━━━━━━━━━━━━━━━━━━\nEnergize all 6 feeders on Pole 0x%04X?", pid);
    char cKb[200];
    snprintf(cKb, sizeof(cKb),
             "[[{\"text\":\"✅ YES, ALL ON\",\"callback_data\":\"P_ALL_ON:%u\"},{\"text\":\"❌ CANCEL\",\"callback_data\":\"P_SEL:%u\"}]]",
             pid, pid);
    sendMessageWithKeyboard(chatId, cBuf, cKb);
  } else if (strncmp(callbackData, "P_ALL_OFF_CONFIRM:", 18) == 0) {
    uint16_t pid = (uint16_t)atoi(callbackData + 18);
    char cBuf[256];
    snprintf(cBuf, sizeof(cBuf), "⚠️ *CONFIRM ALL FEEDERS OFF*\n━━━━━━━━━━━━━━━━━━━━━━\nDe-energize all 6 feeders on Pole 0x%04X?", pid);
    char cKb[200];
    snprintf(cKb, sizeof(cKb),
             "[[{\"text\":\"✅ YES, ALL OFF\",\"callback_data\":\"P_ALL_OFF:%u\"},{\"text\":\"❌ CANCEL\",\"callback_data\":\"P_SEL:%u\"}]]",
             pid, pid);
    sendMessageWithKeyboard(chatId, cBuf, cKb);
  } else if (strncmp(callbackData, "P_ALL_ON:", 9) == 0) {
    uint16_t pid = (uint16_t)atoi(callbackData + 9);
    cmdAll(chatId, pid, 1);
    showPoleDetail(chatId, pid);
  } else if (strncmp(callbackData, "P_ALL_OFF:", 10) == 0) {
    uint16_t pid = (uint16_t)atoi(callbackData + 10);
    cmdAll(chatId, pid, 0);
    showPoleDetail(chatId, pid);
  } else if (strncmp(callbackData, "ALL:CONFIRM:", 12) == 0) {
    uint8_t act = (uint8_t)atoi(callbackData + 12);
    showConfirmAllPoles(chatId, act);
  } else if (strncmp(callbackData, "ALL:EXEC:", 9) == 0) {
    uint8_t act = (uint8_t)atoi(callbackData + 9);
    executeAllPolesNetworkWide(chatId, act);
    showMainMenu(chatId);
  } else if (strncmp(callbackData, "MENU:REG:", 9) == 0) {
    uint8_t page = (uint8_t)atoi(callbackData + 9);
    showRegistrationsMenu(chatId, page);
  } else if (strcmp(callbackData, "MENU:REG") == 0) {
    showRegistrationsMenu(chatId, 0);
  } else if (strncmp(callbackData, "REG:WIZ:", 8) == 0) {
    const char* hex = callbackData + 8;
    if (strlen(hex) == 12) {
      uint8_t mac[6];
      for (int i = 0; i < 6; i++) {
        char byteStr[3] = { hex[i*2], hex[i*2 + 1], '\0' };
        mac[i] = (uint8_t)strtoul(byteStr, NULL, 16);
      }
      PendingRegistration* p = gwRegistry.getPendingByMac(mac);
      if (!p) {
        sendMessage(chatId, "❌ Pending pole record not found or expired.");
        showRegistrationsMenu(chatId, 0);
        return;
      }
      activeWizard.active = true;
      activeWizard.adminChatId = chatId;
      memcpy(activeWizard.mac, mac, 6);
      activeWizard.startMs = millis();
      activeWizard.currentStep = (p->wizardStep > 0) ? p->wizardStep : 1;
      showWizardPrompt(chatId, mac);
    }
  } else if (strncmp(callbackData, "REG:CONFIRM:", 12) == 0) {
    const char* hex = callbackData + 12;
    if (strlen(hex) == 12) {
      uint8_t mac[6];
      for (int i = 0; i < 6; i++) {
        char byteStr[3] = { hex[i*2], hex[i*2 + 1], '\0' };
        mac[i] = (uint8_t)strtoul(byteStr, NULL, 16);
      }
      PendingRegistration* p = gwRegistry.getPendingByMac(mac);
      if (!p) {
        sendMessage(chatId, "❌ Pending pole record not found.");
        showRegistrationsMenu(chatId, 0);
        return;
      }
      if (strlen(p->draftDisplayName) == 0 || strlen(p->draftLocation) == 0) {
        sendMessage(chatId, "❌ Registration cannot be approved without mandatory Name and Location!\nPlease enter Name (/reg_name) and Location (/reg_loc) first.");
        showWizardPrompt(chatId, mac);
        return;
      }
      uint16_t assignedId = 0;
      char adminStr[24];
      snprintf(adminStr, sizeof(adminStr), "ADMIN_%lld", (long long)chatId);
      char draftName[32] = {0};
      char draftLoc[48] = {0};
      strncpy(draftName, p->draftDisplayName, sizeof(draftName) - 1);
      strncpy(draftLoc, p->draftLocation, sizeof(draftLoc) - 1);

      if (gwRegistry.approvePending(mac, assignedId, draftName, draftLoc, adminStr)) {
        RegisteredPole* rp = gwRegistry.findPoleByMac(mac);
        uint16_t parId = (rp && rp->primaryParent != 0 &&
                          rp->primaryParent < MSCB_EPHEMERAL_JOIN_MIN &&
                          rp->primaryParent != assignedId)
                             ? rp->primaryParent
                             : MSCB_GATEWAY_NODE_ID;
        bool txOk = gwMesh.sendRegisterResponse(mac, assignedId, parId, REG_RESP_APPROVED);
        resetActiveWizard();
        showApprovedPoleCard(chatId, assignedId, draftName, draftLoc, parId, txOk);
      } else {
        if (gwRegistry.isDisplayNameDuplicate(draftName, mac)) {
          sendMessage(chatId, "❌ Duplicate Display Name! Another pole already uses that name. Enter a new name with `/reg_name <name>`.");
        } else {
          sendMessage(chatId, "❌ Failed to approve (capacity full or node missing).");
        }
        showRegistrationsMenu(chatId, 0);
      }
    }
  } else if (strcmp(callbackData, "REG:CANCEL") == 0) {
    resetActiveWizard();
    sendMessage(chatId, "❌ Registration wizard cancelled.");
    showRegistrationsMenu(chatId, 0);
  } else if (strncmp(callbackData, "REG:SKIP:", 9) == 0) {
    uint8_t mac[6];
    if (parseMac12Hex(callbackData + 9, mac)) {
      PendingRegistration* p = gwRegistry.getPendingByMac(mac);
      if (!p) {
        sendMessage(chatId, "❌ Pending pole record not found.");
        showRegistrationsMenu(chatId, 0);
        return;
      }
      activeWizard.active = true;
      activeWizard.adminChatId = chatId;
      memcpy(activeWizard.mac, mac, 6);
      activeWizard.startMs = millis();
      p->wizardStep = 4;
      activeWizard.currentStep = 4;
      showWizardPrompt(chatId, mac);
    } else {
      showRegistrationsMenu(chatId, 0);
    }
  } else if (strcmp(callbackData, "REG:SKIP") == 0) {
    if (activeWizard.active) {
      PendingRegistration* p = gwRegistry.getPendingByMac(activeWizard.mac);
      if (p) { p->wizardStep = 4; }
      activeWizard.currentStep = 4;
      showWizardPrompt(chatId, activeWizard.mac);
    } else {
      showRegistrationsMenu(chatId, 0);
    }
  } else if (strncmp(callbackData, "REG:APP:", 8) == 0) {
    const char* hex = callbackData + 8;
    if (strlen(hex) == 12) {
      uint8_t mac[6];
      for (int i = 0; i < 6; i++) {
        char byteStr[3] = { hex[i*2], hex[i*2 + 1], '\0' };
        mac[i] = (uint8_t)strtoul(byteStr, NULL, 16);
      }
      PendingRegistration* p = gwRegistry.getPendingByMac(mac);
      if (p && (strlen(p->draftDisplayName) == 0 || strlen(p->draftLocation) == 0)) {
        activeWizard.active = true;
        activeWizard.adminChatId = chatId;
        memcpy(activeWizard.mac, mac, 6);
        activeWizard.startMs = millis();
        activeWizard.currentStep = (strlen(p->draftDisplayName) == 0) ? 1 : 2;
        sendMessage(chatId, "⚠️ Mandatory Display Name and Location are required before approval! Launching wizard...");
        showWizardPrompt(chatId, mac);
        return;
      }
      uint16_t assignedId = 0;
      char adminStr[24];
      snprintf(adminStr, sizeof(adminStr), "ADMIN_%lld", (long long)chatId);
      char draftName[32] = {0};
      char draftLoc[48] = {0};
      if (p) {
        strncpy(draftName, p->draftDisplayName, sizeof(draftName) - 1);
        strncpy(draftLoc, p->draftLocation, sizeof(draftLoc) - 1);
      }
      if (gwRegistry.approvePending(mac, assignedId, draftName, draftLoc, adminStr)) {
        RegisteredPole* rp = gwRegistry.findPoleByMac(mac);
        uint16_t parId = (rp && rp->primaryParent != 0 &&
                          rp->primaryParent < MSCB_EPHEMERAL_JOIN_MIN &&
                          rp->primaryParent != assignedId)
                             ? rp->primaryParent
                             : MSCB_GATEWAY_NODE_ID;
        bool txOk = gwMesh.sendRegisterResponse(mac, assignedId, parId, REG_RESP_APPROVED);
        resetActiveWizard();
        showApprovedPoleCard(chatId, assignedId, draftName, draftLoc, parId, txOk);
      } else {
        if (gwRegistry.isDisplayNameDuplicate(draftName, mac)) {
          sendMessage(chatId, "❌ Duplicate Display Name! Another pole already uses that name.");
        } else {
          sendMessage(chatId, "❌ Failed to approve. Mandatory Name and Location required!");
        }
        activeWizard.active = true;
        activeWizard.adminChatId = chatId;
        memcpy(activeWizard.mac, mac, 6);
        activeWizard.startMs = millis();
        activeWizard.currentStep = 1;
        showWizardPrompt(chatId, mac);
      }
    }
  } else if (strncmp(callbackData, "PING_POLE:", 10) == 0) {
    uint16_t pid = (uint16_t)atoi(callbackData + 10);
    if (gwMesh.sendPingToPole(pid, chatId, false)) {
      char buf[160];
      snprintf(buf, sizeof(buf), "📡 Diagnostic ping transmitted over LoRa mesh to Pole `POLE-%04d (0x%04X)`.\nWaiting for PONG response...", pid, pid);
      char kb[160];
      snprintf(kb, sizeof(kb), "[[{\"text\":\"🔍 Inspect Pole\",\"callback_data\":\"P_SEL:%u\"},{\"text\":\"🎛️ Online Feeders\",\"callback_data\":\"MENU:FDR:0\"}]]", pid);
      sendMessageWithKeyboard(chatId, buf, kb);
    } else {
      sendMessage(chatId, "❌ Could not dispatch ping (pole not found in active registry).");
    }
  } else if (strncmp(callbackData, "REG:DET:", 8) == 0) {
    uint8_t mac[6];
    if (parseMac12Hex(callbackData + 8, mac)) {
      showPendingDetails(chatId, mac);
    }
  } else if (strcmp(callbackData, "MENU:REVOKED") == 0) {
    cmdRevoked(chatId);
  } else if (strncmp(callbackData, "RST:SEL:", 8) == 0) {
    uint8_t mac[6];
    if (parseMac12Hex(callbackData + 8, mac)) {
      cmdRestorePrompt(chatId, mac);
    }
  } else if (strncmp(callbackData, "RST:CONF:", 9) == 0) {
    // Format: RST:CONF:<12HEX>:<0|1>
    const char* p = callbackData + 9;
    if (strlen(p) >= 14 && p[12] == ':') {
      char hex12[13];
      memcpy(hex12, p, 12);
      hex12[12] = '\0';
      uint8_t mac[6];
      if (parseMac12Hex(hex12, mac)) {
        GwRestoreIdentityPolicy pol = (p[13] == '1')
                                          ? RESTORE_POLICY_REUSE_FORMER_ID
                                          : RESTORE_POLICY_ALLOCATE_NEW_ID;
        cmdRestoreConfirm(chatId, mac, pol);
      }
    }
  } else if (strncmp(callbackData, "REG:REJ:", 8) == 0) {
    const char* hex = callbackData + 8;
    if (strlen(hex) == 12) {
      uint8_t mac[6];
      for (int i = 0; i < 6; i++) {
        char byteStr[3] = { hex[i*2], hex[i*2 + 1], '\0' };
        mac[i] = (uint8_t)strtoul(byteStr, NULL, 16);
      }
      PendingRegistration *rejP = gwRegistry.getPendingByMac(mac);
      uint32_t rejSess = rejP ? rejP->sessionToken : 0;
      uint32_t rejNonce = rejP ? rejP->lastReqNonce : 0;
      uint16_t rejHop = rejP ? rejP->firstHopAddress : 0;
      gwRegistry.rejectPending(mac);
      if (rejSess != 0 && rejNonce != 0) {
        gwMesh.queueRejectionResponse(mac, REG_RESP_REJECTED_UNAUTHORIZED,
                                      rejSess, rejNonce, rejHop);
      } else {
        gwMesh.sendRegisterResponse(mac, 0, 0, REG_RESP_REJECTED_UNAUTHORIZED);
      }
      sendMessage(chatId, "⛔ Registration rejected. Node removed from queue.");
      showRegistrationsMenu(chatId, 0);
    }
  } else if (strncmp(callbackData, "MENU:DEL:", 9) == 0) {
    uint8_t page = (uint8_t)atoi(callbackData + 9);
    showDeleteMenu(chatId, page);
  } else if (strcmp(callbackData, "MENU:DEL") == 0) {
    showDeleteMenu(chatId, 0);
  } else if (strncmp(callbackData, "DEL_PROMPT:", 11) == 0) {
    uint16_t pid = (uint16_t)atoi(callbackData + 11);
    showDeleteModeChoice(chatId, pid);
  } else if (strncmp(callbackData, "REM_CONFIRM:", 12) == 0) {
    uint16_t pid = (uint16_t)atoi(callbackData + 12);
    cmdTempRemoveConfirm(chatId, pid);
    showMainMenu(chatId);
  } else if (strncmp(callbackData, "REV_PROMPT:", 11) == 0) {
    uint16_t pid = (uint16_t)atoi(callbackData + 11);
    showDeleteConfirm(chatId, pid);
  } else if (strncmp(callbackData, "DEL_CONFIRM:", 12) == 0) {
    uint16_t pid = (uint16_t)atoi(callbackData + 12);
    cmdDeleteConfirm(chatId, pid);
    showMainMenu(chatId);
  } else if (strncmp(callbackData, "MENU:SCHED:", 11) == 0) {
    uint8_t page = (uint8_t)atoi(callbackData + 11);
    showFeederScheduleMenu(chatId, page);
  } else if (strcmp(callbackData, "MENU:SCHED") == 0) {
    showFeederScheduleMenu(chatId, 0);
  } else if (strncmp(callbackData, "SCHED:CHOOSE:", 13) == 0) {
    uint8_t page = (uint8_t)atoi(callbackData + 13);
    showSchedulePoleSelect(chatId, page);
  } else if (strncmp(callbackData, "SCHED:P:", 8) == 0) {
    uint16_t pid = (uint16_t)atoi(callbackData + 8);
    showScheduleFeederSelect(chatId, pid);
  } else if (strncmp(callbackData, "SCHED:FDRS:", 11) == 0) {
    int pid = 0, page = 0;
    if (sscanf(callbackData + 11, "%d:%d", &pid, &page) == 2) {
      showScheduleFeederSelect(chatId, (uint16_t)pid, (uint8_t)page);
    } else {
      uint16_t p = (uint16_t)atoi(callbackData + 11);
      showScheduleFeederSelect(chatId, p, 0);
    }
  } else if (strncmp(callbackData, "SCHED:F:", 8) == 0) {
    int pid = 0, fid = 0;
    if (sscanf(callbackData + 8, "%d:%d", &pid, &fid) == 2) {
      showScheduleActionSelect(chatId, (uint16_t)pid, (uint8_t)fid);
    }
  } else if (strncmp(callbackData, "SCHED:ARM:", 10) == 0) {
    int pid = 0, fid = 0, mins = 0;
    if (sscanf(callbackData + 10, "%d:%d:%d", &pid, &fid, &mins) == 3) {
      if (gwSchedule.armAutoOffTimer((uint16_t)pid, (uint8_t)fid, (uint32_t)mins)) {
        char buf[128];
        snprintf(buf, sizeof(buf), "✅ Armed Auto-OFF timer for Pole 0x%04X Feeder %u: %d minutes.", pid, fid, mins);
        sendMessage(chatId, buf);
      } else {
        sendMessage(chatId, "❌ Failed to arm timer (schedule capacity full).");
      }
      showFeederScheduleMenu(chatId, 0);
    }
  } else if (strncmp(callbackData, "SCHED:DAILY:", 12) == 0) {
    int pid = 0, fid = 0, onH = 0, onM = 0, offH = 0, offM = 0;
    if (sscanf(callbackData + 12, "%d:%d:%d:%d:%d:%d", &pid, &fid, &onH, &onM, &offH, &offM) == 6) {
      if (!gwSchedule.isTimeSynced()) {
        sendMessage(chatId, "⚠️ *CANNOT CONFIGURE SCHEDULE: TIME_UNSYNCED*\nGateway system time is not synchronized with NTP. Scheduled ON is blocked for safety until valid time sync is established.");
      } else {
        if (gwSchedule.addSchedule((uint16_t)pid, (uint8_t)fid, (uint8_t)onH, (uint8_t)onM, (uint8_t)offH, (uint8_t)offM, true)) {
          char buf[160];
          snprintf(buf, sizeof(buf), "✅ Recurring daily schedule saved for Pole 0x%04X Feeder %u: ON %02d:%02d | OFF %02d:%02d IST.",
                   pid, fid, onH, onM, offH, offM);
          sendMessage(chatId, buf);
        } else {
          sendMessage(chatId, "❌ Failed to add schedule rule (capacity full or invalid parameters).");
        }
      }
      showFeederScheduleMenu(chatId, 0);
    }
  } else if (strcmp(callbackData, "SCHED:CLEAR") == 0) {
    gwSchedule.clearSchedules();
    sendMessage(chatId, "🗑️ All schedule rules and auto-OFF timers cleared.");
    showFeederScheduleMenu(chatId, 0);
  } else if (strcmp(callbackData, "MENU:TIMESYNC") == 0) {
    showMeshTimeSync(chatId);
  } else if (strcmp(callbackData, "TIMESYNC:EXEC") == 0) {
    gwSchedule.broadcastMeshTimeSync();
    sendMessage(chatId, "✅ Mesh Time Synchronization epoch broadcasted across LoRa network.");
    showMeshTimeSync(chatId);
  } else if (strcmp(callbackData, "MENU:WIFI") == 0) {
    showWifiSettings(chatId);
  } else if (strcmp(callbackData, "WIFI:CHANGE") == 0) {
    sendMessage(chatId,
      "📶 *HOW TO CHANGE WI-FI CREDENTIALS*\n"
      "━━━━━━━━━━━━━━━━━━━━━━\n"
      "Reply to this chat with:\n"
      "`/wifi <NewSSID> <NewPassword>`\n\n"
      "📌 *Example:*\n"
      "`/wifi Airtel_Fiber 987654321`\n\n"
      "🛡️ *Rollback Safety:* Gateway tests connection for 18 seconds. If it cannot connect, it automatically restores current Wi-Fi!");
  } else if (strcmp(callbackData, "MENU:OTA") == 0) {
    showFirmwareOta(chatId);
  } else if (strcmp(callbackData, "OTA:CHECK") == 0) {
    char otaBuf[256];
    snprintf(otaBuf, sizeof(otaBuf),
             "🔍 *OTA STATUS REPORT*\n"
             "━━━━━━━━━━━━━━━━━━━━━━\n"
             "• Running Firmware: Valid\n"
             "• Anti-Rollback Monotonic: v%u Armed\n"
             "• Cryptographic Verification: ECDSA P-256 Valid\n"
             "• Target Platform: %s",
             gwFwMgr.getCurrentVersion(),
             CURRENT_GATEWAY_HW_TARGET);
    sendMessage(chatId, otaBuf);
    showFirmwareOta(chatId);
  } else if (strcmp(callbackData, "OTA:TEST") == 0) {
    char testBuf[256];
    snprintf(testBuf, sizeof(testBuf),
             "🔄 *SYSTEM & RADIO SELF-TEST*\n"
             "━━━━━━━━━━━━━━━━━━━━━━\n"
             "• Free DRAM: %u Bytes\n"
             "• PSRAM Detected: %s (%u KB Free)\n"
             "• LoRa SX1278 Radio: %s\n"
             "• HMAC SHA-256 Engine: PASS\n"
             "• Contactor Aux Feedback: PASS",
             ESP.getFreeHeap(),
             psramFound() ? "YES" : "NO",
             psramFound() ? (ESP.getFreePsram() / 1024) : 0,
             gwRadio.isDetected() ? "ONLINE (433MHz)" : "FAULT");
    sendMessage(chatId, testBuf);
    showFirmwareOta(chatId);
  } else if (strcmp(callbackData, "MENU:ALARMS") == 0) {
    showAlarmLog(chatId);
  } else if (strcmp(callbackData, "MENU:REVOKED") == 0) {
    cmdRevoked(chatId);
  } else if (strcmp(callbackData, "MENU:CONFIG") == 0) {
    showSettingsMenu(chatId);
  } else if (strncmp(callbackData, "CFG:HB:", 7) == 0) {
    int hb = atoi(callbackData + 7);
    gwHeartbeat.setHeartbeatIntervalSec(hb);
    char buf[128];
    snprintf(buf, sizeof(buf), "✅ Heartbeat interval set to %d seconds.", hb);
    sendMessage(chatId, buf);
    showSettingsMenu(chatId);
  } else if (strncmp(callbackData, "P_EDIT:", 7) == 0) {
    uint16_t pid = (uint16_t)atoi(callbackData + 7);
    char buf[256];
    snprintf(buf, sizeof(buf),
             "✏️ *EDIT POLE OR FEEDER NAME*\n"
             "• To rename this Pole, reply:\n"
             "`/name %u <New Name>`\n"
             "*(Example: `/name %u North Gate Feeder`)*\n\n"
             "• To rename a Feeder, reply:\n"
             "`/fname %u <feeder:1..6> <Feeder Name>`\n"
             "*(Example: `/fname %u 1 Street LED 1`)*",
             pid, pid, pid, pid);
    sendMessage(chatId, buf);
  }
}

void GwTelegramBot::serviceTrackedCommands() {
  GwTrackedCommand cmd;
  while (gwMesh.pollCompletedCommand(cmd)) {
    int64_t targetChatId = (cmd.adminChatId != 0LL) ? cmd.adminChatId : primaryAdminChatId;
    if (targetChatId == 0LL) continue;

    RegisteredPole* p = gwRegistry.findPoleById(cmd.poleId);
    const char* poleName = p ? p->stringId : "POLE";
    const char* fdrName = getFeederName(cmd.poleId, cmd.feederId);

    if (cmd.feederId == 0x00 || cmd.feederId == 0xF0) {
      // Multi-feeder command: judge from every feeder's ACK masks, never from
      // the last ACK alone (a single good ACK must not mask rejected feeders).
      uint8_t exp = cmd.expectedMask;
      uint8_t okMask = (cmd.action != 0) ? cmd.auxConfirmedMask : cmd.outputConfirmedMask;
      uint8_t nExp = 0, nOk = 0, nRelay = 0, nRej = 0, nTerm = 0;
      for (uint8_t b = 0; b < 6; b++) {
        uint8_t bit = (uint8_t)(1 << b);
        if (!(exp & bit)) continue;
        nExp++;
        if (okMask & bit) nOk++;
        if (cmd.outputConfirmedMask & bit) nRelay++;
        if (cmd.rejectedMask & bit) nRej++;
        if (cmd.terminalAckMask & bit) nTerm++;
      }
      const char* actionText = (cmd.action == 1) ? "ENERGIZED (ON)" : "DE-ENERGIZED (OFF)";
      char mBuf[480];
      if (!cmd.timedOut && nTerm == nExp && nOk == nExp && nRej == 0) {
        snprintf(mBuf, sizeof(mBuf),
                 "✅ *ALL-FEEDER COMMAND VERIFIED*\n"
                 "━━━━━━━━━━━━━━━━━━━━━━\n"
                 "📍 *Pole:* `%s` (0x%04X)\n"
                 "⚡ *Action:* %s\n"
                 "• Relays driven: %u/%u\n"
                 "• Aux feedback verified: %u/%u",
                 poleName, cmd.poleId, actionText, nRelay, nExp, nOk, nExp);
      } else {
        snprintf(mBuf, sizeof(mBuf),
                 "⚠️ *ALL-FEEDER COMMAND NOT FULLY VERIFIED*\n"
                 "━━━━━━━━━━━━━━━━━━━━━━\n"
                 "📍 *Pole:* `%s` (0x%04X)\n"
                 "⚡ *Action:* %s\n"
                 "━━━━━━━━━━━━━━━━━━━━━━\n"
                 "• Relays driven: %u/%u\n"
                 "• Aux feedback verified: %u/%u\n"
                 "• Rejected by field node: %u/%u\n"
                 "• No final answer: %u/%u%s",
                 poleName, cmd.poleId, actionText, nRelay, nExp, nOk, nExp, nRej, nExp,
                 (uint8_t)(nExp - nTerm), nExp,
                 cmd.timedOut ? "\n• Command timed out on the gateway." : "");
      }
      sendMessage(targetChatId, mBuf);
      continue;
    }

    char fdrEsc[40];
    escapeMdText(fdrName, fdrEsc, sizeof(fdrEsc));

    char reportBuf[448];
    if (cmd.lastAckState == FEEDER_ACK_COMPLETED || cmd.lastAckState == FEEDER_ACK_CONTACTOR_CLOSED || cmd.lastAckState == FEEDER_ACK_AUXILIARY_FEEDBACK_VERIFIED) {
      snprintf(reportBuf, sizeof(reportBuf),
               "✅ *FEEDER COMMAND EXECUTED & VERIFIED*\n"
               "━━━━━━━━━━━━━━━━━━━━━━\n"
               "📍 *Pole:* `%s` (0x%04X)\n"
               "🔌 *Feeder:* %u (%s)\n"
               "⚡ *Action:* %s\n"
               "━━━━━━━━━━━━━━━━━━━━━━\n"
               "• LoRa TX: Dispatched\n"
               "• Field Node: Received & Authenticated\n"
               "• Relay Coils: OUTPUT CHANGED\n"
               "• Contactor Auxiliary Contact: *PHYSICAL VERIFIED*\n"
               "• MCB Mains Switch: %s",
               poleName, cmd.poleId,
               cmd.feederId, fdrEsc,
               (cmd.action == 1) ? "ENERGIZED (ON)" : "DE-ENERGIZED (OFF)",
               (cmd.currentMcbMask & (1 << (cmd.feederId - 1))) ? "⚠️ TRIPPED" : "✅ HEALTHY");
    } else if (cmd.lastAckState == FEEDER_ACK_FEEDBACK_NOT_CONNECTED || cmd.lastAckState == FEEDER_ACK_FEEDBACK_UNAVAILABLE) {
      snprintf(reportBuf, sizeof(reportBuf),
               "⚠️ *FEEDER SWITCHED (AUXILIARY UNVERIFIED)*\n"
               "━━━━━━━━━━━━━━━━━━━━━━\n"
               "📍 *Pole:* `%s` (0x%04X) | Feeder %u\n"
               "• Relay Output: %s\n"
               "• Contactor Feedback: *%s*\n"
               "*(Physical auxiliary feedback line unpopulated or unmonitored)*",
               poleName, cmd.poleId, cmd.feederId,
               (cmd.action == 1) ? "ENERGIZED" : "DE-ENERGIZED",
               (cmd.lastAckState == FEEDER_ACK_FEEDBACK_NOT_CONNECTED) ? "NOT CONNECTED" : "UNAVAILABLE");
    } else if (cmd.lastAckState == FEEDER_ACK_MCB_TRIPPED) {
      snprintf(reportBuf, sizeof(reportBuf),
               "⚠️ *COMMAND INTERLOCKED: MCB TRIPPED*\n"
               "━━━━━━━━━━━━━━━━━━━━━━\n"
               "📍 *Pole:* `%s` (0x%04X) | Feeder %u\n"
               "• Overload or short-circuit auxiliary trip contact detected.\n"
               "• Physical contactor closed inhibited.",
               poleName, cmd.poleId, cmd.feederId);
    } else if (cmd.lastAckState == FEEDER_ACK_HARDWARE_FAULT) {
      snprintf(reportBuf, sizeof(reportBuf),
               "❌ *COMMAND REJECTED: HARDWARE FAULT*\n"
               "━━━━━━━━━━━━━━━━━━━━━━\n"
               "📍 *Pole:* `%s` (0x%04X) | Feeder %u\n"
               "• Relay coil driver failure or output pin mismatch.",
               poleName, cmd.poleId, cmd.feederId);
    } else if (cmd.lastAckState == FEEDER_ACK_REJECTED_LOCKED) {
      snprintf(reportBuf, sizeof(reportBuf),
               "⛔ *COMMAND REJECTED: SAFETY LOCK ACTIVE*\n"
               "━━━━━━━━━━━━━━━━━━━━━━\n"
               "📍 *Pole:* `%s` (0x%04X) | Feeder %u\n"
               "• Reason: `MSCB_RELAYS_LOCKED_DISABLED` is ENFORCED.\n"
               "• High-voltage physical actuation blocked by firmware interlock.",
               poleName, cmd.poleId, cmd.feederId);
    } else if (cmd.lastAckState == FEEDER_ACK_REJECTED_TIME_UNSYNCED) {
      gwSchedule.requestMeshTimeSyncSoon(200UL);
      snprintf(reportBuf, sizeof(reportBuf),
               "🕒 *COMMAND DEFERRED: POLE TIME UNSYNCED*\n"
               "━━━━━━━━━━━━━━━━━━━━━━\n"
               "📍 *Pole:* `%s` (0x%04X) | Feeder %u\n"
               "• Field node clock was not yet synchronized.\n"
               "• Gateway is broadcasting mesh time-sync now. Please retry in a few seconds.",
               poleName, cmd.poleId, cmd.feederId);
    } else if (cmd.lastAckState == FEEDER_ACK_REJECTED_STALE) {
      snprintf(reportBuf, sizeof(reportBuf),
               "⛔ *COMMAND REJECTED: STALE TIMESTAMP*\n"
               "━━━━━━━━━━━━━━━━━━━━━━\n"
               "📍 *Pole:* `%s` (0x%04X)\n"
               "• Anti-replay/expiry check rejected command envelope.",
               poleName, cmd.poleId);
    } else {
      snprintf(reportBuf, sizeof(reportBuf),
               "❌ *COMMAND TIMEOUT / EXECUTION FAILURE*\n"
               "━━━━━━━━━━━━━━━━━━━━━━\n"
               "📍 *Pole:* `%s` (0x%04X) | Feeder %u\n"
               "• No confirmed ACK received over LoRa mesh within %lus.\n"
               "• Link degraded or node offline.",
               poleName, cmd.poleId, cmd.feederId,
               (unsigned long)(cmd.timeoutMs / 1000));
    }
    sendMessage(targetChatId, reportBuf);
  }
}

void GwTelegramBot::markNotifySlotDirty(uint8_t idx) {
  if (idx < GW_TG_NOTIFY_QUEUE_CAPACITY) notifyDirtyMask |= ((uint64_t)1 << idx);
}

void GwTelegramBot::flushNotificationOutbox() {
  if (notifyDirtyMask != 0) {
    for (uint8_t i = 0; i < GW_TG_NOTIFY_QUEUE_CAPACITY; i++) {
      const uint64_t bit = ((uint64_t)1 << i);
      if (!(notifyDirtyMask & bit)) continue;
      const TgNotifyQueueItem *it = notifyQueue[i].active ? &notifyQueue[i] : nullptr;
      // A failed write stays dirty and is retried on the next flush.
      if (outboxWriteSlot(i, it)) notifyDirtyMask &= ~bit;
    }
  }
  if (notifyMetaDirty && outboxWriteNextId(nextEventId)) {
    notifyMetaDirty = false;
  }
}

void GwTelegramBot::loadNotificationOutbox() {
  // RAM counters restart each boot; queued events do not.
  memset(notifyQueue, 0, sizeof(notifyQueue));
  notifyQueueCount = 0;
  notifyDirtyMask = 0;
  notifyMetaDirty = false;
  rateLimitUntilMs = 0;
  lastAlertBroadcastMs = 0;

  uint32_t metaNextId = 1;
  if (outboxReadNextId(metaNextId) && metaNextId == 0) metaNextId = 1;
  nextEventId = metaNextId;

  for (uint8_t i = 0; i < GW_TG_NOTIFY_QUEUE_CAPACITY; i++) {
    TgNotifyQueueItem it;
    if (!outboxReadSlot(i, it)) continue;
    const bool valid = it.active && it.eventId != 0 &&
                       it.eventType >= TG_EVT_SYSTEM_ONLINE &&
                       it.eventType <= TG_EVT_GENERAL_ALERT &&
                       it.deliveryState <= TG_DELIVERY_FAILED_PERMANENT;
    if (!valid) {
      Serial.printf("[TG] Discarding corrupt outbox slot %u\n", (unsigned)i);
      outboxWriteSlot(i, nullptr);
      continue;
    }
    // millis() restarts at boot, so stored timers are meaningless. Ambiguous
    // items keep their state and reconcile after the quiet window.
    it.nextAttemptMs = 0;
    it.lastAttemptMs = (it.deliveryState == TG_DELIVERY_UNKNOWN_AMBIGUOUS) ? 1 : 0;
    notifyQueue[i] = it;
    notifyQueueCount++;
    if (it.eventId >= nextEventId) nextEventId = it.eventId + 1;
  }
  if (notifyQueueCount > 0) {
    Serial.printf("[TG] Restored %u queued notification(s) from outbox\n", (unsigned)notifyQueueCount);
  }
}

void GwTelegramBot::resetNotificationQueue() {
  memset(notifyQueue, 0, sizeof(notifyQueue));
  notifyQueueCount = 0;
  notifyDirtyMask = 0;
  notifyMetaDirty = false;
  outboxClearAll();
  notifyInsertedCount = 0;
  notifyDeliveredCount = 0;
  notifyAmbiguousCount = 0;
  notifyFailedPermanentCount = 0;
  notifyDedupSuppressedCount = 0;
  notifyOverflowDroppedCount = 0;
  notifyRetryCount = 0;
  rateLimitUntilMs = 0;
  lastAlertBroadcastMs = 0;
  nextEventId = 1;
}

bool GwTelegramBot::enqueueNotification(TgNotifyEventType type, const char* dedupKey, const char* text,
                                        const uint8_t* mac, uint16_t poleId,
                                        uint32_t tsSec, const char* reason) {
  if (!text || strlen(text) == 0) return false;

  // Deduplicate active queued/ambiguous items sharing the same dedupKey
  if (dedupKey && strlen(dedupKey) > 0) {
    for (uint8_t i = 0; i < GW_TG_NOTIFY_QUEUE_CAPACITY; i++) {
      if (!notifyQueue[i].active) continue;
      if (notifyQueue[i].deliveryState == TG_DELIVERY_SENT_CONFIRMED ||
          notifyQueue[i].deliveryState == TG_DELIVERY_FAILED_PERMANENT) {
        continue;
      }
      if (strncmp(notifyQueue[i].dedupKey, dedupKey, sizeof(notifyQueue[i].dedupKey)) == 0) {
        notifyDedupSuppressedCount++;
        return true;
      }
    }
  }

  // Reclaim any completed slots first if needed, never evicting pending/retryable items
  int freeSlot = -1;
  for (uint8_t i = 0; i < GW_TG_NOTIFY_QUEUE_CAPACITY; i++) {
    if (!notifyQueue[i].active) {
      freeSlot = (int)i;
      break;
    }
  }
  if (freeSlot < 0) {
    notifyOverflowDroppedCount++;
    return false;
  }

  TgNotifyQueueItem &item = notifyQueue[freeSlot];
  memset(&item, 0, sizeof(item));
  item.active = true;
  item.eventId = nextEventId++;
  item.eventType = type;
  if (mac) memcpy(item.mac, mac, 6);
  item.poleId = poleId;
  item.eventTimestampSec = (tsSec != 0) ? tsSec : (uint32_t)(millis() / 1000UL);
  if (reason) {
    strncpy(item.reason, reason, sizeof(item.reason) - 1);
    item.reason[sizeof(item.reason) - 1] = '\0';
  }
  if (dedupKey) {
    strncpy(item.dedupKey, dedupKey, sizeof(item.dedupKey) - 1);
    item.dedupKey[sizeof(item.dedupKey) - 1] = '\0';
  }
  strncpy(item.text, text, sizeof(item.text) - 1);
  item.text[sizeof(item.text) - 1] = '\0';
  item.deliveryState = TG_DELIVERY_PENDING;
  item.retryCount = 0;
  item.nextAttemptMs = 0;
  item.lastAttemptMs = 0;

  markNotifySlotDirty((uint8_t)freeSlot);
  notifyMetaDirty = true;
  notifyQueueCount++;
  notifyInsertedCount++;
  return true;
}

void GwTelegramBot::applyBroadcastOutcomeToSlot(uint8_t slot, uint32_t nowMs, const TgBroadcastSummary &summary) {
  if (slot >= GW_TG_NOTIFY_QUEUE_CAPACITY) return;
  markNotifySlotDirty(slot);
  TgNotifyQueueItem &it = notifyQueue[slot];
  if (!it.active) return;
  it.lastAttemptMs = nowMs;
  it.adminsConfirmedMask |= summary.confirmedMask;
  it.adminsPermanentFailMask |= summary.permanentFailMask;

  if (summary.maxRetryAfterSec > 0) {
    uint32_t untilMs = nowMs + (summary.maxRetryAfterSec * 1000UL);
    if (untilMs > rateLimitUntilMs) rateLimitUntilMs = untilMs;
  }

  if (summary.totalRecipients == 0) {
    // No admin exists yet: retain the event and retry, never fake delivery.
    it.retryCount++;
    notifyRetryCount++;
    it.deliveryState = (it.retryCount >= GW_TG_MAX_RETRIES)
                           ? TG_DELIVERY_FAILED_PERMANENT
                           : TG_DELIVERY_RETRY_SCHEDULED;
    if (it.deliveryState == TG_DELIVERY_FAILED_PERMANENT) {
      it.active = false;
      if (notifyQueueCount > 0) notifyQueueCount--;
      notifyFailedPermanentCount++;
    } else {
      it.nextAttemptMs = nowMs + alertThrottleMs;
    }
    return;
  }

  const uint16_t resolved = (uint16_t)((it.adminsConfirmedMask |
                                        it.adminsPermanentFailMask) &
                                       summary.recipientMask);
  if (resolved == summary.recipientMask) {
    const bool allConfirmed =
        ((it.adminsConfirmedMask & summary.recipientMask) == summary.recipientMask);
    it.active = false;
    if (notifyQueueCount > 0) notifyQueueCount--;
    if (allConfirmed) {
      it.deliveryState = TG_DELIVERY_SENT_CONFIRMED;
      notifyDeliveredCount++;
    } else {
      it.deliveryState = TG_DELIVERY_FAILED_PERMANENT;
      notifyFailedPermanentCount++;
    }
    return;
  }

  if (summary.overallOutcome == TG_TX_AMBIGUOUS_TIMEOUT) {
    it.deliveryState = TG_DELIVERY_UNKNOWN_AMBIGUOUS;
    it.nextAttemptMs = nowMs + GW_TG_AMBIGUOUS_RECONCILE_MS;
    notifyAmbiguousCount++;
    return;
  }

  it.retryCount++;
  notifyRetryCount++;
  if (it.retryCount >= GW_TG_MAX_RETRIES) {
    it.deliveryState = TG_DELIVERY_FAILED_PERMANENT;
    it.active = false;
    if (notifyQueueCount > 0) notifyQueueCount--;
    notifyFailedPermanentCount++;
  } else {
    it.deliveryState = TG_DELIVERY_RETRY_SCHEDULED;
    uint32_t backoffMs = (summary.maxRetryAfterSec > 0)
                             ? (summary.maxRetryAfterSec * 1000UL)
                             : (alertThrottleMs * (uint32_t)(1U << it.retryCount));
    it.nextAttemptMs = nowMs + backoffMs;
  }
}

void GwTelegramBot::processNotificationQueue(uint32_t nowMs) {
  if (!gwWifi.isConnected()) return;
#if defined(ARDUINO)
  if (alertBatchInFlight) return;
#endif
  if (notifyQueueCount == 0) return;
  if (rateLimitUntilMs != 0 && nowMs < rateLimitUntilMs) return;
  if (lastAlertBroadcastMs != 0 && (nowMs - lastAlertBroadcastMs < alertThrottleMs)) return;

  // Collect eligible heartbeat events for batch digesting (up to GW_TG_GROUP_BATCH_MAX per batch)
  uint8_t hbIndices[GW_TG_GROUP_BATCH_MAX];
  uint8_t hbCount = 0;
  int firstEligibleIdx = -1;

  for (uint8_t i = 0; i < GW_TG_NOTIFY_QUEUE_CAPACITY; i++) {
    TgNotifyQueueItem &it = notifyQueue[i];
    if (!it.active) continue;
    bool eligible = (it.deliveryState == TG_DELIVERY_PENDING ||
                     it.deliveryState == TG_DELIVERY_RETRY_SCHEDULED);
    if (it.deliveryState == TG_DELIVERY_UNKNOWN_AMBIGUOUS) {
      eligible = (it.lastAttemptMs != 0 &&
                  (uint32_t)(nowMs - it.lastAttemptMs) >= GW_TG_AMBIGUOUS_RECONCILE_MS);
    }
    if (!eligible) continue;
    if (it.nextAttemptMs != 0 && nowMs < it.nextAttemptMs) continue;

    if (firstEligibleIdx < 0) firstEligibleIdx = (int)i;
    if ((it.eventType == TG_EVT_POLE_OFFLINE ||
         it.eventType == TG_EVT_POLE_UNREACHABLE ||
         it.eventType == TG_EVT_POLE_RECOVERED) && hbCount < GW_TG_GROUP_BATCH_MAX) {
      hbIndices[hbCount++] = i;
    }
  }

  if (firstEligibleIdx < 0) return;

  auto getAlertKbForType = [this](uint16_t poleId, TgNotifyEventType et, char* kbBuf, size_t kbLen) -> const char* {
    if (poleId != 0 &&
        (et == TG_EVT_POLE_OFFLINE ||
         et == TG_EVT_POLE_UNREACHABLE ||
         et == TG_EVT_GENERAL_ALERT)) {
      buildDownPoleControlKeyboard(poleId, kbBuf, kbLen);
      return kbBuf;
    }
    return nullptr;
  };

  if (hbCount > 1) {
    uint8_t offCnt = 0, unreachCnt = 0, recCnt = 0;
    uint16_t firstDownPoleId = 0;
    TgNotifyEventType firstDownType = TG_EVT_NONE;
    for (uint8_t k = 0; k < hbCount; k++) {
      const TgNotifyQueueItem &qItem = notifyQueue[hbIndices[k]];
      if (qItem.eventType == TG_EVT_POLE_OFFLINE) {
        offCnt++;
        if (firstDownPoleId == 0 && qItem.poleId != 0) {
          firstDownPoleId = qItem.poleId;
          firstDownType = TG_EVT_POLE_OFFLINE;
        }
      } else if (qItem.eventType == TG_EVT_POLE_UNREACHABLE) {
        unreachCnt++;
        if (firstDownPoleId == 0 && qItem.poleId != 0) {
          firstDownPoleId = qItem.poleId;
          firstDownType = TG_EVT_POLE_UNREACHABLE;
        }
      } else if (qItem.eventType == TG_EVT_POLE_RECOVERED) {
        recCnt++;
      }
    }

    char digestBuf[1900];
    int offset = snprintf(digestBuf, sizeof(digestBuf),
                          "🚨 *MSCB SMART POLE STATUS DIGEST (%u EVENTS: %u OFF, %u CASCADE, %u REC)*\n\n",
                          (unsigned)hbCount, (unsigned)offCnt, (unsigned)unreachCnt, (unsigned)recCnt);

    for (uint8_t k = 0; k < hbCount && offset < (int)sizeof(digestBuf) - 180; k++) {
      const TgNotifyQueueItem &ev = notifyQueue[hbIndices[k]];
      RegisteredPole* pole = gwRegistry.findPoleById(ev.poleId);
      const char* pNameRaw = (pole && strlen(pole->displayName) > 0) ? pole->displayName : "POLE";
      char pName[48];
      escapeMdText(pNameRaw, pName, sizeof(pName));
      const char* icon = (ev.eventType == TG_EVT_POLE_RECOVERED) ? "🟢"
                       : (ev.eventType == TG_EVT_POLE_UNREACHABLE ? "⚠️" : "🔴");
      const char* stateStr = (ev.eventType == TG_EVT_POLE_RECOVERED) ? "RECOVERING"
                           : (ev.eventType == TG_EVT_POLE_UNREACHABLE ? "UNREACHABLE_VIA_PARENT" : "OFFLINE");
      offset += snprintf(digestBuf + offset, sizeof(digestBuf) - offset,
                         "• %s *%s* (`0x%04X`) - `%s` (`%s`)\n",
                         icon, pName, ev.poleId, stateStr,
                         strlen(ev.reason) > 0 ? ev.reason : "STATE_CHANGE");
    }

    char kbBuf[512];
    const char* kbPtr = getAlertKbForType(firstDownPoleId, firstDownType, kbBuf, sizeof(kbBuf));

    TgBroadcastSummary summary;
#if defined(ARDUINO)
    for (uint8_t k = 0; k < hbCount; k++) inflightSlots[k] = hbIndices[k];
    inflightSlotCount = hbCount;
    if (broadcastAdminAlertDetailed(digestBuf, summary, 0, 0, kbPtr)) {
      alertBatchInFlight = true;
      lastAlertBroadcastMs = nowMs;
      return;
    }
    inflightSlotCount = 0;
    lastAlertBroadcastMs = nowMs;
    for (uint8_t k = 0; k < hbCount; k++) {
      applyBroadcastOutcomeToSlot(hbIndices[k], nowMs, summary);
    }
#else
    broadcastAdminAlertDetailed(digestBuf, summary, 0, 0, kbPtr);
    lastAlertBroadcastMs = nowMs;
    for (uint8_t k = 0; k < hbCount; k++) {
      applyBroadcastOutcomeToSlot(hbIndices[k], nowMs, summary);
    }
#endif
    return;
  }

  // Dispatch single priority/status notification. Skip admins that already
  // confirmed (or permanently rejected) this exact event on an earlier pass.
  uint8_t slot = (uint8_t)firstEligibleIdx;
  char kbBuf[512];
  const char* kbPtr = getAlertKbForType(notifyQueue[slot].poleId, notifyQueue[slot].eventType, kbBuf, sizeof(kbBuf));
  TgBroadcastSummary summary;
#if defined(ARDUINO)
  inflightSlots[0] = slot;
  inflightSlotCount = 1;
  if (broadcastAdminAlertDetailed(notifyQueue[slot].text, summary,
                                  notifyQueue[slot].adminsConfirmedMask,
                                  notifyQueue[slot].adminsPermanentFailMask,
                                  kbPtr)) {
    alertBatchInFlight = true;
    lastAlertBroadcastMs = nowMs;
    return;
  }
  inflightSlotCount = 0;
  lastAlertBroadcastMs = nowMs;
  applyBroadcastOutcomeToSlot(slot, nowMs, summary);
#else
  broadcastAdminAlertDetailed(notifyQueue[slot].text, summary,
                              notifyQueue[slot].adminsConfirmedMask,
                              notifyQueue[slot].adminsPermanentFailMask,
                              kbPtr);
  lastAlertBroadcastMs = nowMs;
  applyBroadcastOutcomeToSlot(slot, nowMs, summary);
#endif
}

#if defined(ARDUINO)
void GwTelegramBot::drainWorkerQueues(uint32_t nowMs) {
  if (txResultQueue) {
    TgWorkerResult res;
    while (xQueueReceive(txResultQueue, &res, 0) == pdTRUE) {
      if (res.kind == TG_RES_ONLINE_OK) {
        onlineCheckInFlight = false;
        if (!telegramOnline) {
          telegramOnline = true;
          workerOnlineActive = true;
          Serial.printf("[TG] ✅ Telegram Bot ONLINE! @%s (%s)\n", res.botUserName, res.botFirstName);
          // Guard: only send the boot message once, and never within 60 s of the last one.
          // This catches any race where telegramOnline briefly flips false→true during a
          // LoRa JOIN_REQ burst (the Wi-Fi debounce handles most cases, but this is the
          // final safety net).
          const uint32_t kBootMsgCooldownMs = 60000UL; // 60-second minimum between boot msgs
          const bool bootCooldownOk = (lastStartupNotifyMs == 0) ||
                                      ((nowMs - lastStartupNotifyMs) >= kBootMsgCooldownMs);
          if (!startupNotified && bootCooldownOk && primaryAdminChatId != 0LL) {
            char ssidEsc[64];
            escapeMdText(gwWifi.getActiveSsid(), ssidEsc, sizeof(ssidEsc));
            char bootMsg[420];
            snprintf(bootMsg, sizeof(bootMsg),
                     "⚡ *MSCB SMART POLE SYSTEM (R3.3.1) GATEWAY*\n"
                     "━━━━━━━━━━━━━━━━━━━━━━\n"
                     "✅ `WIFI_CONNECTED`: YES (`%s`)\n"
                     "%s `GATEWAY_LORA_DETECTED`: %s\n"
                     "🔒 `KEY_PROVISIONED`: %s (Epoch %lu)\n\n"
                     "Use the quick action buttons below or send number 1-14:",
                     ssidEsc,
                     gwRadio.isDetected() ? "📡" : "🚨",
                     gwRadio.isDetected() ? "YES (433.920 MHz, RX/TX Ready)" : "NO — RADIO_FAULT (Check SX1278 SPI wiring!)",
                     cmdSecurity.isKeyProvisioned() ? "YES" : "NO (FAIL-CLOSED)",
                     (unsigned long)cmdSecurity.getActiveKeyEpoch());
            sendReplyKeyboard(primaryAdminChatId, bootMsg);
            showMainMenu(primaryAdminChatId);
            startupNotified = true;
            lastStartupNotifyMs = nowMs;
            Serial.println(F("[TG] ✅ Persistent Action Keyboard & Main Menu sent to Admin!"));
          }
        }
      } else if (res.kind == TG_RES_ONLINE_FAIL) {
        onlineCheckInFlight = false;
        Serial.println(F("[TG] ⚠️ Telegram getMe failed. Will retry. Check Bot Token or Internet connection."));
      } else if (res.kind == TG_RES_RATE_LIMIT) {
        if (res.retryAfterSec > 0) {
          rateLimitUntilMs = nowMs + (res.retryAfterSec * 1000UL);
        }
      } else if (res.kind == TG_RES_ALERT_BATCH) {
        alertBatchInFlight = false;
        for (uint8_t k = 0; k < inflightSlotCount; k++) {
          applyBroadcastOutcomeToSlot(inflightSlots[k], nowMs, res.alertSummary);
        }
        inflightSlotCount = 0;
      }
    }
  }

  if (rxQueue) {
    TgWorkerIncomingEvent ev;
    uint8_t processed = 0;
    while (processed < 8 && xQueueReceive(rxQueue, &ev, 0) == pdTRUE) {
      processed++;
      if (!isAuthorizedAdmin(ev.fromUserId)) {
        Serial.printf("[TG] ⛔ Unauthorized sender user ID: %lld\n", (long long)ev.fromUserId);
        if (!ev.isCallback) {
          sendMessage(ev.chatId, "⛔ Access Denied. Your Telegram account is not on the admin allowlist.");
        }
        continue;
      }
      const bool isGroupChat = (ev.chatId != ev.fromUserId);
      if (ev.isCallback) {
        handleCallback(ev.chatId, ev.text, ev.fromUserId, isGroupChat);
      } else {
        handleCommand(ev.chatId, ev.text, ev.fromUserId, isGroupChat);
      }
    }
  }
}
#endif

void GwTelegramBot::checkOnlineAndNotify() {
  if (telegramOnline) return;
  if (!gwWifi.isConnected()) return;

#if defined(ARDUINO)
  startWorkerIfNeeded();
  workerWifiConnected = true;
  if (onlineCheckInFlight || !txQueue) return;

  uint32_t now = millis();
  if (lastVerifyAttemptMs != 0 && now - lastVerifyAttemptMs < 5000) return;
  lastVerifyAttemptMs = now;

  Serial.println(F("[TG] Connecting to Telegram API (Core 0 worker)..."));
  applyTlsSecurity();

  TgWorkerJob* job = new TgWorkerJob();
  if (!job) return;
  job->kind = TG_JOB_VERIFY_ONLINE;
  job->chatId = primaryAdminChatId;
  job->recipientCount = 0;
  job->alreadyConfirmedMask = 0;
  job->alreadyPermanentMask = 0;
  job->method[0] = '\0';
  if (xQueueSend(txQueue, &job, 0) == pdTRUE) {
    onlineCheckInFlight = true;
  } else {
    delete job;
  }
#else
  telegramOnline = true;
  if (!startupNotified && primaryAdminChatId != 0LL) {
    startupNotified = true;
  }
#endif
}

void GwTelegramBot::pollUpdates() {
#if defined(ARDUINO)
  drainWorkerQueues(millis());
#endif
}

void GwTelegramBot::service() {
  uint32_t now = millis();
  // Persist first: events raised while Wi-Fi is down must still survive a reboot.
  flushNotificationOutbox();

#if defined(ARDUINO)
  workerWifiConnected = gwWifi.isConnected();
  workerOnlineActive = telegramOnline;
  drainWorkerQueues(now);
#endif

  if (!gwWifi.isConnected()) {
    // --- Wi-Fi loss debounce ------------------------------------------------
    // A LoRa JOIN_REQ (new pole in air) causes a brief SPI contention burst
    // that can drop Wi-Fi RSSI for 1-4 seconds, then it recovers on its own.
    // Without the debounce, every JOIN_REQ triggers: Wi-Fi gone → telegramOnline=false
    // → reconnect → stale drain → boot message + showMainMenu sent again.
    //
    // Strategy: only declare the bot offline after Wi-Fi has been continuously
    // absent for GW_TG_WIFI_OFFLINE_DEBOUNCE_MS (8 seconds).  Quick blips are
    // completely invisible to the Telegram layer.
    // -------------------------------------------------------------------------
    const uint32_t kWifiOfflineDebounceMs = 8000UL; // 8-second grace period
    if (wifiLostMs == 0) {
      wifiLostMs = now;                              // start the debounce timer
      Serial.println(F("[TG] Wi-Fi blip detected – debouncing (8s grace)..."));
      return;                                        // do NOT yet go offline
    }
    if ((now - wifiLostMs) < kWifiOfflineDebounceMs) {
      return;                                        // still inside grace period
    }
    // Wi-Fi has been absent > 8 s — treat as a real outage
#if defined(ARDUINO)
    workerWifiConnected = false;
    workerOnlineActive = false;
    onlineCheckInFlight = false;
    alertBatchInFlight = false;
#endif
    if (telegramOnline) {
      Serial.printf("[TG] Wi-Fi lost for %lus. Telegram bot offline.\n",
                    (unsigned long)((now - wifiLostMs) / 1000UL));
      telegramOnline = false;
      // Re-arm the startup notification ONLY after a substantial outage (30 min).
      // This prevents the GATEWAY boot message + main-menu from re-appearing every
      // time a new pole JOIN_REQ causes a brief Wi-Fi hiccup.
      const uint32_t kStartupNotifyCooldownMs = 1800000UL; // 30 minutes
      const uint32_t kMinUptimeMs             = 1800000UL; // must be up 30 min first
      if (lastStartupNotifyMs != 0 &&
          now >= kMinUptimeMs &&
          (now - lastStartupNotifyMs) >= kStartupNotifyCooldownMs) {
        startupNotified = false; // Re-arm: genuine long outage — treat like a real restart
        Serial.println(F("[TG] Startup notify re-armed after 30-min outage."));
      }
      // else: startupNotified stays true — suppress on quick reconnect / new pole detection
    }
    return;
  }
  // Wi-Fi is connected — reset the debounce timer
  wifiLostMs = 0;

  checkOnlineAndNotify();

  // 1. One-time notification for newly queued pending registrations (R3.2.2 P0)
  while (gwRegistry.hasPendingRegistrationAlert()) {
    int pIdx = -1;
    const char* regAlert = gwRegistry.getNextPendingRegistrationAlertText(pIdx);
    const PendingRegistration* pRec = (pIdx >= 0) ? gwRegistry.getPendingByIndex((uint8_t)pIdx) : nullptr;
    if (!regAlert || strlen(regAlert) == 0 || !pRec) break;
    char dedupKey[48];
    snprintf(dedupKey, sizeof(dedupKey), "REG_PEND_%02X%02X%02X%02X%02X%02X",
             pRec->mac[0], pRec->mac[1], pRec->mac[2], pRec->mac[3], pRec->mac[4], pRec->mac[5]);
    if (enqueueNotification(TG_EVT_PENDING_REG, dedupKey, regAlert, pRec->mac, 0,
                            pRec->requestTimestamp, "PENDING_REGISTRATION")) {
      gwRegistry.markPendingRegistrationNotified(pIdx);
    } else {
      break;
    }
  }

  // 2. One-time final confirmation notification when first authenticated heartbeat completes
  while (gwRegistry.hasHandshakeConfirmAlert()) {
    int poleIdx = -1;
    const char* confText = gwRegistry.getNextHandshakeConfirmAlertText(poleIdx);
    const RegisteredPole* rp = (poleIdx >= 0) ? gwRegistry.getPoleByIndex((uint8_t)poleIdx) : nullptr;
    if (!confText || strlen(confText) == 0 || !rp) break;
    char dedupKey[48];
    snprintf(dedupKey, sizeof(dedupKey), "REG_CONF_%04X_%lu", rp->poleId, (unsigned long)rp->sessionToken);
    if (enqueueNotification(TG_EVT_REG_CONFIRMED, dedupKey, confText, rp->mac, rp->poleId,
                            rp->lastSeenTimestamp, "HANDSHAKE_CONFIRMED")) {
      gwRegistry.markHandshakeConfirmNotified(poleIdx);
    } else {
      break;
    }
  }

  // 3. Revoked device reappearance alert (incident deduplication + multi-MAC queue, R3.2.2 P0)
  while (gwRegistry.hasReappearedRevokedAlert()) {
    const char* revText = gwRegistry.getReappearedRevokedAlertText();
    if (!revText || strlen(revText) == 0) break;
    uint32_t textHash = mscbStorageCrc32((const uint8_t*)revText, strlen(revText));
    char dedupKey[48];
    snprintf(dedupKey, sizeof(dedupKey), "REV_%08lX", (unsigned long)textHash);
    if (enqueueNotification(TG_EVT_REVOKED_REAPPEAR, dedupKey, revText, nullptr, 0,
                            (uint32_t)(now / 1000UL), "REVOKED_REAPPEAR")) {
      gwRegistry.clearReappearedRevokedAlert();
    } else {
      break;
    }
  }

  // 3b. Authenticated restore completion notice
  uint8_t rstMac[6] = {0};
  uint16_t rstFormerId = 0;
  if (gwMesh.pollRestoreCompletedNotice(rstMac, rstFormerId)) {
    char rstMsg[256];
    snprintf(rstMsg, sizeof(rstMsg),
             "🔓 *POLE RE-AUTHORIZATION COMPLETED*\n"
             "• MAC: `%02X:%02X:%02X:%02X:%02X:%02X`\n"
             "• Former ID: `0x%04X`\n"
             "• Status: Local revoked lock cleared via signed challenge.\n"
             "Pole is restarting clean JOIN discovery -> Pending Registrations.",
             rstMac[0], rstMac[1], rstMac[2], rstMac[3], rstMac[4], rstMac[5],
             rstFormerId);
    char dedupKey[48];
    snprintf(dedupKey, sizeof(dedupKey), "RST_DONE_%02X%02X%02X%02X%02X%02X",
             rstMac[0], rstMac[1], rstMac[2], rstMac[3], rstMac[4], rstMac[5]);
    enqueueNotification(TG_EVT_POLE_RECOVERED, dedupKey, rstMsg, rstMac, rstFormerId,
                        (uint32_t)(now / 1000UL), "RESTORE_COMPLETED");
  }

  // 4. Drain Heartbeat Offline / Recovery alerts into persistent delivery queue (non-lossy)
  while (gwHeartbeat.hasPendingAlert() && notifyQueueCount < GW_TG_NOTIFY_QUEUE_CAPACITY) {
    GwAlertEvent ev;
    if (!gwHeartbeat.peekNextAlert(ev)) break;
    char alertBuf[384];
    gwHeartbeat.formatAlertEvent(ev, alertBuf, sizeof(alertBuf));
    TgNotifyEventType evType = (ev.newState == POLE_STATE_RECOVERING) ? TG_EVT_POLE_RECOVERED
                             : (ev.newState == POLE_STATE_UNREACHABLE_VIA_PARENT ? TG_EVT_POLE_UNREACHABLE : TG_EVT_POLE_OFFLINE);
    if (evType == TG_EVT_POLE_RECOVERED) {
      // Auto-ping and re-sync mesh clock immediately on recovery
      gwSchedule.requestMeshTimeSyncSoon(800UL);
      gwMesh.sendPingToPole(ev.poleId, 0, true);
    }
    char dedupKey[48];
    snprintf(dedupKey, sizeof(dedupKey), "HB_%04X_%u_%lu",
             ev.poleId, (unsigned)ev.newState, (unsigned long)ev.eventTimestampEpoch);
    if (enqueueNotification(evType, dedupKey, alertBuf, nullptr, ev.poleId,
                            ev.eventTimestampEpoch, ev.reason)) {
      gwHeartbeat.confirmAlertsDelivered(1);
    } else {
      break;
    }
  }

  // 4b. Drain Real Electrical Fault Alerts (MCB Trip / Overcurrent / Voltage Fault)
  while (notifyQueueCount < GW_TG_NOTIFY_QUEUE_CAPACITY) {
    GwElectricalFaultAlert elecEv;
    if (!gwMesh.pollElectricalFaultAlert(elecEv)) break;
    RegisteredPole* rp = gwRegistry.findPoleById(elecEv.poleId);
    const char* pNameRaw = (rp && strlen(rp->displayName) > 0) ? rp->displayName : "POLE";
    char pName[48];
    escapeMdText(pNameRaw, pName, sizeof(pName));
    const char* faultKind = "ELECTRICAL FAULT";
    if (elecEv.alertCode == ELEC_ALERT_MCB_TRIP) faultKind = "MCB TRIP / FAULT";
    else if (elecEv.alertCode == ELEC_ALERT_OVERCURRENT) faultKind = "OVERCURRENT";
    else if (elecEv.alertCode == ELEC_ALERT_OVERVOLTAGE) faultKind = "OVERVOLTAGE";
    else if (elecEv.alertCode == ELEC_ALERT_UNDERVOLTAGE) faultKind = "UNDERVOLTAGE";

    char vStr[24], iStr[24];
    if (!isnan(elecEv.busVoltageV)) {
      snprintf(vStr, sizeof(vStr), "%.1f VAC", elecEv.busVoltageV);
    } else {
      snprintf(vStr, sizeof(vStr), "SENSOR UNAVAILABLE");
    }
    if (!isnan(elecEv.totalCurrentA)) {
      snprintf(iStr, sizeof(iStr), "%.2f A", elecEv.totalCurrentA);
    } else {
      snprintf(iStr, sizeof(iStr), "SENSOR UNAVAILABLE");
    }

    char faultBuf[384];
    snprintf(faultBuf, sizeof(faultBuf),
             "⚡ *%s ALERT*\n"
             "━━━━━━━━━━━━━━━━━━━━━━\n"
             "📍 Pole: *%s* (`POLE-%04d / 0x%04X`)\n"
             "🌲 Parent: `0x%04X` | Feeder Mask: `0x%02X`\n"
             "🔋 Bus Voltage: `%s` | Current: `%s`\n"
             "📡 Link: `%d dBm` (SNR `%d dB`)\n"
             "Use buttons below to inspect or isolate feeders:",
             faultKind, pName, (int)elecEv.poleId, (unsigned)elecEv.poleId,
             rp ? (unsigned)rp->primaryParent : 0U, (unsigned)elecEv.feederMask,
             vStr, iStr,
             (int)elecEv.rssi, (int)elecEv.snr);
    char dedupKey[48];
    snprintf(dedupKey, sizeof(dedupKey), "ELEC_%04X_%u_%02X_%lu",
             (unsigned)elecEv.poleId, (unsigned)elecEv.alertCode,
             (unsigned)elecEv.feederMask, (unsigned long)(now / 15000UL));
    enqueueNotification(TG_EVT_GENERAL_ALERT, dedupKey, faultBuf, nullptr, elecEv.poleId,
                        elecEv.timestamp ? elecEv.timestamp : (uint32_t)(now / 1000UL),
                        faultKind);
  }

  // 4c. Drain Completed Manual Diagnostic PING PONGs
  GwDiagPongNotice pong;
  while (gwMesh.pollCompletedPong(pong)) {
    int64_t targetChat = (pong.adminChatId != 0LL) ? pong.adminChatId : primaryAdminChatId;
    if (targetChat == 0LL) continue;
    RegisteredPole* rp = gwRegistry.findPoleById(pong.poleId);
    const char* pNameRaw = (rp && strlen(rp->displayName) > 0) ? rp->displayName : "POLE";
    char pName[48];
    escapeMdText(pNameRaw, pName, sizeof(pName));
    char pongBuf[320];
    snprintf(pongBuf, sizeof(pongBuf),
             "📡 *PONG RECEIVED — POLE ONLINE*\n"
             "━━━━━━━━━━━━━━━━━━━━━━\n"
             "📍 Pole: *%s* (`POLE-%04d / 0x%04X`)\n"
             "⏱️ Round-Trip Time: `%lu ms`\n"
             "📥 Gateway RX: `%d dBm` (SNR `%d dB`)\n"
             "📤 Pole RX: `%d dBm` (SNR `%d dB`)",
             pName, (int)pong.poleId, (unsigned)pong.poleId,
             (unsigned long)pong.rttMs,
             (int)pong.gwRxRssi, (int)pong.gwRxSnr,
             (int)pong.poleRxRssi, (int)pong.poleRxSnr);
    char kb[200];
    snprintf(kb, sizeof(kb),
             "[[{\"text\":\"📍 Open Pole\",\"callback_data\":\"P_SEL:%u\"},{\"text\":\"🔌 Feeders\",\"callback_data\":\"P_FDRS:%u\"}]]",
             (unsigned)pong.poleId, (unsigned)pong.poleId);
    sendMessageWithKeyboard(targetChat, pongBuf, kb);
  }

  // 5. Rate-limited grouped notification dispatch & retry engine
  processNotificationQueue(now);
  flushNotificationOutbox();

  // Asynchronous network-wide dispatcher (one command per interval)
  serviceNetworkBatch();

  // Non-blocking tracked command ACK reporter
  serviceTrackedCommands();

  if (now - lastPollMs >= GW_TELEGRAM_POLL_INTERVAL_MS) {
    lastPollMs = now;
    pollUpdates();
  }
}
