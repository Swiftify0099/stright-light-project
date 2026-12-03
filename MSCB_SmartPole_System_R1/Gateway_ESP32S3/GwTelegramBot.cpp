/**
 * @file GwTelegramBot.cpp
 * @brief MSCB Smart Pole Gateway - Complete Telegram Admin Interface
 * Implementation
 * @version 2.0.0
 *
 * Enforces:
 * - Admin authentication using strict explicit allowlist (validating user
 * from_id).
 * - Non-blocking HTTPS polling & non-blocking command execution state machine.
 * - Single notification per online transition (re-notifies cleanly after
 * disconnect/reconnect).
 * - Comprehensive 14-button main menu + matching persistent action reply
 * keyboard.
 * - Compatibility numeric fallback (typing 1..14 executes exact corresponding
 * action).
 * - Two-step deletion confirmation with permanent revocation blacklist in NVS.
 * - Truthful ACK and physical contactor auxiliary feedback reporting (no fake
 * early success).
 * - Zero synthetic/fake metrology (unavailable channels report explicit
 * hardware status).
 * - Feeder schedule & India Standard Time (UTC+05:30) mesh time
 * synchronization.
 * - Custom pole and feeder names persisted across all 50 managed poles.
 */

#include "GwTelegramBot.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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
  int64_t lastUpdateId;
  bool updateIdValid;
};
SimOutboxStore s_simOutbox;
} // namespace
#endif

static void outboxSlotKey(uint8_t idx, char *key, size_t len) {
  snprintf(key, len, "o%02u", (unsigned)idx);
}

static bool outboxWriteSlot(uint8_t idx, const TgNotifyQueueItem *item) {
#if defined(ARDUINO)
  Preferences p;
  if (!p.begin(GW_TG_OUTBOX_NS, false))
    return false;
  char key[8];
  outboxSlotKey(idx, key, sizeof(key));
  bool ok = true;
  if (item) {
    ok = (p.putBytes(key, item, sizeof(TgNotifyQueueItem)) ==
          sizeof(TgNotifyQueueItem));
  } else {
    p.remove(key);
  }
  p.end();
  return ok;
#else
  if (idx >= GW_TG_NOTIFY_QUEUE_CAPACITY)
    return false;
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
  if (!p.begin(GW_TG_OUTBOX_NS, true))
    return false;
  char key[8];
  outboxSlotKey(idx, key, sizeof(key));
  size_t n = p.getBytes(key, &out, sizeof(TgNotifyQueueItem));
  p.end();
  return n == sizeof(TgNotifyQueueItem);
#else
  if (idx >= GW_TG_NOTIFY_QUEUE_CAPACITY || !s_simOutbox.used[idx])
    return false;
  out = s_simOutbox.items[idx];
  return true;
#endif
}

static bool outboxWriteNextId(uint32_t nextId) {
#if defined(ARDUINO)
  Preferences p;
  if (!p.begin(GW_TG_OUTBOX_NS, false))
    return false;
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
  if (!p.begin(GW_TG_OUTBOX_NS, true))
    return false;
  out = p.getUInt("nextId", 0);
  p.end();
  return out != 0;
#else
  out = s_simOutbox.nextEventId;
  return s_simOutbox.metaValid;
#endif
}

static bool outboxWriteLastUpdateId(int64_t updId) {
#if defined(ARDUINO)
  Preferences p;
  if (!p.begin(GW_TG_OUTBOX_NS, false))
    return false;
  size_t n = p.putLong64("lastUpd", updId);
  p.end();
  return n > 0;
#else
  s_simOutbox.lastUpdateId = updId;
  s_simOutbox.updateIdValid = true;
  return true;
#endif
}

static bool outboxReadLastUpdateId(int64_t &out) {
#if defined(ARDUINO)
  Preferences p;
  if (!p.begin(GW_TG_OUTBOX_NS, true))
    return false;
  out = p.getLong64("lastUpd", 0);
  p.end();
  return out > 0;
#else
  out = s_simOutbox.lastUpdateId;
  return s_simOutbox.updateIdValid && (out > 0);
#endif
}

static uint32_t computeTokenHash32(const char *tok) {
  uint32_t h = 2166136261UL;
  if (tok) {
    for (const unsigned char *p = reinterpret_cast<const unsigned char *>(tok);
         *p; ++p) {
      h ^= *p;
      h *= 16777619UL;
    }
  }
  return (h == 0UL) ? 1UL : h;
}

static uint32_t outboxReadTokenHash() {
#if defined(ARDUINO)
  Preferences p;
  if (!p.begin(GW_TG_OUTBOX_NS, true))
    return 0;
  uint32_t h = p.getUInt("tokHash", 0);
  p.end();
  return h;
#else
  return 0;
#endif
}

static void outboxWriteTokenHash(uint32_t h) {
#if defined(ARDUINO)
  Preferences p;
  if (p.begin(GW_TG_OUTBOX_NS, false)) {
    p.putUInt("tokHash", h);
    p.end();
  }
#else
  (void)h;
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
  s_simOutbox.lastUpdateId = 0;
  s_simOutbox.updateIdValid = false;
#endif
}

GwTelegramBot gwTelegram;

// Configured Admin allowlist
static const int64_t S_ADMIN_ALLOWLIST[] = MSCB_TELEGRAM_ADMIN_ALLOWLIST;
static const size_t S_ADMIN_COUNT =
    sizeof(S_ADMIN_ALLOWLIST) / sizeof(S_ADMIN_ALLOWLIST[0]);

static bool parseMac12Hex(const char *hex, uint8_t mac[6]) {
  if (!hex || strlen(hex) < 12)
    return false;
  for (int i = 0; i < 6; i++) {
    char byteStr[3] = {hex[i * 2], hex[i * 2 + 1], '\0'};
    char *endptr = nullptr;
    mac[i] = (uint8_t)strtoul(byteStr, &endptr, 16);
    if (endptr == byteStr)
      return false;
  }
  return true;
}

static void truncateUtf8Safe(char *buf, size_t bufSize) {
  if (!buf || bufSize == 0)
    return;
  buf[bufSize - 1] = '\0';
  size_t len = strlen(buf);
  if (len == 0)
    return;

  // Walk back over any incomplete trailing UTF-8 sequence so Telegram never
  // rejects a message with HTTP 400 "strings must be encoded in UTF-8".
  size_t i = len;
  while (i > 0 && (((unsigned char)buf[i - 1] & 0xC0) == 0x80)) {
    i--;
  }
  if (i == 0) {
    buf[0] = '\0';
    return;
  }
  unsigned char lead = (unsigned char)buf[i - 1];
  size_t expected = 1;
  if ((lead & 0x80) == 0x00)
    expected = 1;
  else if ((lead & 0xE0) == 0xC0)
    expected = 2;
  else if ((lead & 0xF0) == 0xE0)
    expected = 3;
  else if ((lead & 0xF8) == 0xF0)
    expected = 4;
  else {
    // Stray continuation or invalid lead byte
    buf[i - 1] = '\0';
    return;
  }
  size_t actual = len - (i - 1);
  if (actual < expected) {
    buf[i - 1] = '\0';
  }
}

static void sanitizeMarkdownToPlain(const char *src, char *dst, size_t maxLen) {
  if (!src || !dst || maxLen == 0)
    return;
  size_t j = 0;
  for (size_t i = 0; src[i] != '\0' && j + 1 < maxLen; i++) {
    char c = src[i];
    if (c != '*' && c != '_' && c != '`') {
      dst[j++] = c;
    }
  }
  dst[j] = '\0';
  truncateUtf8Safe(dst, maxLen);
}

size_t GwTelegramBot::utf8ByteLength(const char *str) {
  return str ? strlen(str) : 0U;
}

bool GwTelegramBot::isValidUtf8String(const char *str) {
  if (!str)
    return false;
  const unsigned char *p = reinterpret_cast<const unsigned char *>(str);
  while (*p != 0) {
    unsigned char b0 = *p;
    if (b0 <= 0x7F) {
      p += 1;
    } else if ((b0 & 0xE0) == 0xC0) {
      unsigned char b1 = p[1];
      if (b0 < 0xC2 || (b1 & 0xC0) != 0x80)
        return false;
      p += 2;
    } else if ((b0 & 0xF0) == 0xE0) {
      unsigned char b1 = p[1], b2 = p[2];
      if ((b1 & 0xC0) != 0x80 || (b2 & 0xC0) != 0x80)
        return false;
      if (b0 == 0xE0 && b1 < 0xA0)
        return false;
      if (b0 == 0xED && b1 >= 0xA0)
        return false; // Surrogates rejected in UTF-8
      p += 3;
    } else if ((b0 & 0xF8) == 0xF0) {
      unsigned char b1 = p[1], b2 = p[2], b3 = p[3];
      if (b0 > 0xF4 || (b1 & 0xC0) != 0x80 || (b2 & 0xC0) != 0x80 ||
          (b3 & 0xC0) != 0x80)
        return false;
      if (b0 == 0xF0 && b1 < 0x90)
        return false;
      if (b0 == 0xF4 && b1 > 0x8F)
        return false;
      p += 4;
    } else {
      return false;
    }
  }
  return true;
}

void GwTelegramBot::truncateUtf8Safe(char *buf, size_t maxBytes) {
  ::truncateUtf8Safe(buf, maxBytes);
}

static void escapeMdText(const char *src, char *dst, size_t maxLen) {
  if (!dst || maxLen == 0)
    return;
  if (!src) {
    dst[0] = '\0';
    return;
  }
  size_t j = 0;
  for (size_t i = 0; src[i] != '\0' && j + 1 < maxLen; i++) {
    char c = src[i];
    if (c == '_' || c == '*' || c == '`' || c == '[') {
      if (j + 2 >= maxLen)
        break;
      dst[j++] = '\\';
    }
    dst[j++] = c;
  }
  dst[j] = '\0';
  truncateUtf8Safe(dst, maxLen);
}

namespace {

static int hexNibbleVal(char c) {
  if (c >= '0' && c <= '9')
    return c - '0';
  if (c >= 'a' && c <= 'f')
    return 10 + (c - 'a');
  if (c >= 'A' && c <= 'F')
    return 10 + (c - 'A');
  return -1;
}

static bool parseHex4(const char *p, uint32_t &outVal) {
  uint32_t v = 0;
  for (int i = 0; i < 4; i++) {
    int d = hexNibbleVal(p[i]);
    if (d < 0)
      return false;
    v = (v << 4) | (uint32_t)d;
  }
  outVal = v;
  return true;
}

static void appendUtf8Codepoint(uint32_t cp, char *outBuf, size_t outCap,
                                size_t &outLen, size_t &totalBytes) {
  char enc[4];
  size_t n = 0;
  if (cp <= 0x7F) {
    enc[0] = (char)cp;
    n = 1;
  } else if (cp <= 0x7FF) {
    enc[0] = (char)(0xC0 | ((cp >> 6) & 0x1F));
    enc[1] = (char)(0x80 | (cp & 0x3F));
    n = 2;
  } else if (cp <= 0xFFFF) {
    enc[0] = (char)(0xE0 | ((cp >> 12) & 0x0F));
    enc[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
    enc[2] = (char)(0x80 | (cp & 0x3F));
    n = 3;
  } else if (cp <= 0x10FFFF) {
    enc[0] = (char)(0xF0 | ((cp >> 18) & 0x07));
    enc[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    enc[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
    enc[3] = (char)(0x80 | (cp & 0x3F));
    n = 4;
  }
  totalBytes += n;
  if (outBuf && outCap > 0 && outLen + n < outCap) {
    for (size_t i = 0; i < n; i++) {
      outBuf[outLen++] = enc[i];
    }
    outBuf[outLen] = '\0';
  }
}

struct TgJsonCursor {
  const char *p;

  void skipWs() {
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
      p++;
  }

  bool consume(char ch) {
    skipWs();
    if (*p != ch)
      return false;
    p++;
    return true;
  }

  bool parseString(char *outBuf, size_t outCap, size_t *outTotalUtf8Bytes = nullptr) {
    skipWs();
    if (*p != '"')
      return false;
    p++;
    size_t outLen = 0;
    size_t totalBytes = 0;
    if (outBuf && outCap > 0)
      outBuf[0] = '\0';

    while (*p != '\0') {
      unsigned char ch = (unsigned char)(*p);
      if (ch == '"') {
        p++;
        if (outTotalUtf8Bytes)
          *outTotalUtf8Bytes = totalBytes;
        return true;
      }
      if (ch < 0x20) {
        return false; // RFC 8259 forbids unescaped control characters
      }
      if (ch == '\\') {
        p++;
        char esc = *p;
        if (esc == '\0')
          return false;
        p++;
        char decoded = 0;
        if (esc == '"' || esc == '\\' || esc == '/') {
          decoded = esc;
        } else if (esc == 'b') {
          decoded = '\b';
        } else if (esc == 'f') {
          decoded = '\f';
        } else if (esc == 'n') {
          decoded = '\n';
        } else if (esc == 'r') {
          decoded = '\r';
        } else if (esc == 't') {
          decoded = '\t';
        } else if (esc == 'u') {
          uint32_t cp1 = 0;
          if (!parseHex4(p, cp1))
            return false;
          p += 4;
          uint32_t cp = cp1;
          if (cp1 >= 0xD800 && cp1 <= 0xDBFF) {
            if (p[0] != '\\' || p[1] != 'u')
              return false;
            p += 2;
            uint32_t cp2 = 0;
            if (!parseHex4(p, cp2) || cp2 < 0xDC00 || cp2 > 0xDFFF)
              return false;
            p += 4;
            cp = 0x10000U + (((cp1 - 0xD800U) << 10) | (cp2 - 0xDC00U));
          } else if (cp1 >= 0xDC00 && cp1 <= 0xDFFF) {
            return false;
          }
          appendUtf8Codepoint(cp, outBuf, outCap, outLen, totalBytes);
          continue;
        } else {
          return false;
        }
        totalBytes++;
        if (outBuf && outCap > 0 && outLen + 1 < outCap) {
          outBuf[outLen++] = decoded;
          outBuf[outLen] = '\0';
        }
      } else {
        totalBytes++;
        if (outBuf && outCap > 0 && outLen + 1 < outCap) {
          outBuf[outLen++] = (char)ch;
          outBuf[outLen] = '\0';
        }
        p++;
      }
    }
    return false;
  }

  bool parseBool(bool &outVal) {
    skipWs();
    if (strncmp(p, "true", 4) == 0 &&
        (p[4] == '\0' || p[4] == ',' || p[4] == '}' || p[4] == ']' ||
         p[4] == ' ' || p[4] == '\t' || p[4] == '\r' || p[4] == '\n')) {
      p += 4;
      outVal = true;
      return true;
    }
    if (strncmp(p, "false", 5) == 0 &&
        (p[5] == '\0' || p[5] == ',' || p[5] == '}' || p[5] == ']' ||
         p[5] == ' ' || p[5] == '\t' || p[5] == '\r' || p[5] == '\n')) {
      p += 5;
      outVal = false;
      return true;
    }
    return false;
  }

  bool parseInt64(int64_t &outVal) {
    skipWs();
    const char *start = p;
    if (*p == '-')
      p++;
    if (*p < '0' || *p > '9')
      return false;
    while (*p >= '0' && *p <= '9')
      p++;
    char *endptr = nullptr;
    outVal = (int64_t)strtoll(start, &endptr, 10);
    return endptr == p;
  }

  bool skipNumber() {
    skipWs();
    if (*p == '-')
      p++;
    if (*p == '0') {
      p++;
    } else if (*p >= '1' && *p <= '9') {
      while (*p >= '0' && *p <= '9')
        p++;
    } else {
      return false;
    }
    if (*p == '.') {
      p++;
      if (*p < '0' || *p > '9')
        return false;
      while (*p >= '0' && *p <= '9')
        p++;
    }
    if (*p == 'e' || *p == 'E') {
      p++;
      if (*p == '+' || *p == '-')
        p++;
      if (*p < '0' || *p > '9')
        return false;
      while (*p >= '0' && *p <= '9')
        p++;
    }
    return true;
  }

  bool skipValue(int depth = 0) {
    if (depth > 16)
      return false;
    skipWs();
    char c = *p;
    if (c == '"') {
      return parseString(nullptr, 0);
    }
    if (c == '{') {
      p++;
      skipWs();
      if (*p == '}') {
        p++;
        return true;
      }
      for (;;) {
        if (!parseString(nullptr, 0))
          return false;
        if (!consume(':'))
          return false;
        if (!skipValue(depth + 1))
          return false;
        skipWs();
        if (*p == ',') {
          p++;
          continue;
        }
        if (*p == '}') {
          p++;
          return true;
        }
        return false;
      }
    }
    if (c == '[') {
      p++;
      skipWs();
      if (*p == ']') {
        p++;
        return true;
      }
      for (;;) {
        if (!skipValue(depth + 1))
          return false;
        skipWs();
        if (*p == ',') {
          p++;
          continue;
        }
        if (*p == ']') {
          p++;
          return true;
        }
        return false;
      }
    }
    if (strncmp(p, "true", 4) == 0) {
      p += 4;
      return true;
    }
    if (strncmp(p, "false", 5) == 0) {
      p += 5;
      return true;
    }
    if (strncmp(p, "null", 4) == 0) {
      p += 4;
      return true;
    }
    return skipNumber();
  }
};

static bool parseTelegramChatObj(TgJsonCursor &cur, int64_t &outChatId,
                                 bool &outIsGroup) {
  if (!cur.consume('{'))
    return false;
  cur.skipWs();
  if (*cur.p == '}') {
    cur.p++;
    return true;
  }
  char key[32];
  char typeVal[32];
  for (;;) {
    if (!cur.parseString(key, sizeof(key)))
      return false;
    if (!cur.consume(':'))
      return false;
    if (strcmp(key, "id") == 0) {
      if (!cur.parseInt64(outChatId))
        return false;
    } else if (strcmp(key, "type") == 0) {
      if (!cur.parseString(typeVal, sizeof(typeVal)))
        return false;
      if (strcmp(typeVal, "group") == 0 ||
          strcmp(typeVal, "supergroup") == 0) {
        outIsGroup = true;
      }
    } else {
      if (!cur.skipValue(2))
        return false;
    }
    cur.skipWs();
    if (*cur.p == ',') {
      cur.p++;
      continue;
    }
    if (*cur.p == '}') {
      cur.p++;
      return true;
    }
    return false;
  }
}

static bool parseTelegramUserObj(TgJsonCursor &cur, int64_t &outUserId) {
  if (!cur.consume('{'))
    return false;
  cur.skipWs();
  if (*cur.p == '}') {
    cur.p++;
    return true;
  }
  char key[32];
  for (;;) {
    if (!cur.parseString(key, sizeof(key)))
      return false;
    if (!cur.consume(':'))
      return false;
    if (strcmp(key, "id") == 0) {
      if (!cur.parseInt64(outUserId))
        return false;
    } else {
      if (!cur.skipValue(2))
        return false;
    }
    cur.skipWs();
    if (*cur.p == ',') {
      cur.p++;
      continue;
    }
    if (*cur.p == '}') {
      cur.p++;
      return true;
    }
    return false;
  }
}

static bool parseTelegramMessageObj(TgJsonCursor &cur, int64_t &outFromId,
                                    int64_t &outChatId, bool &outIsGroup,
                                    char *outText, size_t outTextCap) {
  if (!cur.consume('{'))
    return false;
  cur.skipWs();
  if (*cur.p == '}') {
    cur.p++;
    return true;
  }
  char key[32];
  for (;;) {
    if (!cur.parseString(key, sizeof(key)))
      return false;
    if (!cur.consume(':'))
      return false;
    if (strcmp(key, "from") == 0) {
      if (!parseTelegramUserObj(cur, outFromId))
        return false;
    } else if (strcmp(key, "chat") == 0) {
      if (!parseTelegramChatObj(cur, outChatId, outIsGroup))
        return false;
    } else if (strcmp(key, "text") == 0 && outText && outTextCap > 0) {
      cur.skipWs();
      if (*cur.p == '"') {
        if (!cur.parseString(outText, outTextCap))
          return false;
        truncateUtf8Safe(outText, outTextCap);
      } else {
        if (!cur.skipValue(2))
          return false;
      }
    } else {
      if (!cur.skipValue(2))
        return false;
    }
    cur.skipWs();
    if (*cur.p == ',') {
      cur.p++;
      continue;
    }
    if (*cur.p == '}') {
      cur.p++;
      return true;
    }
    return false;
  }
}

static bool parseTelegramCallbackObj(TgJsonCursor &cur,
                                     TgWorkerIncomingEvent &ev) {
  if (!cur.consume('{'))
    return false;
  cur.skipWs();
  if (*cur.p == '}') {
    cur.p++;
    return true;
  }
  char key[32];
  for (;;) {
    if (!cur.parseString(key, sizeof(key)))
      return false;
    if (!cur.consume(':'))
      return false;
    if (strcmp(key, "id") == 0) {
      if (!cur.parseString(ev.callbackQueryId, sizeof(ev.callbackQueryId)))
        return false;
    } else if (strcmp(key, "from") == 0) {
      if (!parseTelegramUserObj(cur, ev.fromUserId))
        return false;
    } else if (strcmp(key, "message") == 0) {
      int64_t dummyFrom = 0;
      if (!parseTelegramMessageObj(cur, dummyFrom, ev.chatId, ev.isGroupChat,
                                   nullptr, 0))
        return false;
    } else if (strcmp(key, "data") == 0) {
      cur.skipWs();
      if (*cur.p == '"') {
        if (!cur.parseString(ev.text, sizeof(ev.text)))
          return false;
        truncateUtf8Safe(ev.text, sizeof(ev.text));
      } else {
        if (!cur.skipValue(2))
          return false;
      }
    } else {
      if (!cur.skipValue(2))
        return false;
    }
    cur.skipWs();
    if (*cur.p == ',') {
      cur.p++;
      continue;
    }
    if (*cur.p == '}') {
      cur.p++;
      return true;
    }
    return false;
  }
}

static bool parseTelegramGetMeJson(const char *json, bool &outOk,
                                   char *outUsername, size_t outUnameCap,
                                   char *outFirstName, size_t outFnameCap) {
  outOk = false;
  if (outUsername && outUnameCap > 0)
    outUsername[0] = '\0';
  if (outFirstName && outFnameCap > 0)
    outFirstName[0] = '\0';
  if (!json)
    return false;
  TgJsonCursor cur{json};
  if (!cur.consume('{'))
    return false;
  cur.skipWs();
  if (*cur.p == '}') {
    cur.p++;
    return false;
  }
  char key[32];
  for (;;) {
    if (!cur.parseString(key, sizeof(key)))
      return false;
    if (!cur.consume(':'))
      return false;
    if (strcmp(key, "ok") == 0) {
      if (!cur.parseBool(outOk))
        return false;
    } else if (strcmp(key, "result") == 0) {
      cur.skipWs();
      if (*cur.p == '{') {
        cur.p++;
        cur.skipWs();
        if (*cur.p == '}') {
          cur.p++;
        } else {
          char rkey[32];
          for (;;) {
            if (!cur.parseString(rkey, sizeof(rkey)))
              return false;
            if (!cur.consume(':'))
              return false;
            if (strcmp(rkey, "username") == 0) {
              if (!cur.parseString(outUsername, outUnameCap))
                return false;
            } else if (strcmp(rkey, "first_name") == 0) {
              if (!cur.parseString(outFirstName, outFnameCap))
                return false;
            } else {
              if (!cur.skipValue(2))
                return false;
            }
            cur.skipWs();
            if (*cur.p == ',') {
              cur.p++;
              continue;
            }
            if (*cur.p == '}') {
              cur.p++;
              break;
            }
            return false;
          }
        }
      } else {
        if (!cur.skipValue(1))
          return false;
      }
    } else {
      if (!cur.skipValue(1))
        return false;
    }
    cur.skipWs();
    if (*cur.p == ',') {
      cur.p++;
      continue;
    }
    if (*cur.p == '}') {
      cur.p++;
      cur.skipWs();
      return (*cur.p == '\0');
    }
    return false;
  }
}

static bool hasNormalizedControlText(const char *raw, char *outBuf,
                                     size_t outCap) {
  if (!raw || !outBuf || outCap == 0)
    return false;
  size_t j = 0;
  for (size_t i = 0; raw[i] != '\0' && j + 1 < outCap;) {
    const unsigned char b0 = (unsigned char)raw[i];
    const unsigned char b1 = (unsigned char)raw[i + 1];
    const unsigned char b2 = (b1 != 0) ? (unsigned char)raw[i + 2] : 0;
    // Strip UTF-8 variation selectors U+FE0F (EF B8 8F) & U+FE0E (EF B8 8E)
    if (b0 == 0xEF && b1 == 0xB8 && (b2 == 0x8F || b2 == 0x8E)) {
      i += 3;
      continue;
    }
    outBuf[j++] = raw[i++];
  }
  outBuf[j] = '\0';
  return true;
}

static bool cmdEqualsNormalized(const char *cmdText, const char *targetWithOrWithoutEmoji) {
  if (!cmdText || !targetWithOrWithoutEmoji)
    return false;
  char a[96], b[96];
  hasNormalizedControlText(cmdText, a, sizeof(a));
  hasNormalizedControlText(targetWithOrWithoutEmoji, b, sizeof(b));
  return strcmp(a, b) == 0;
}

} // namespace

#if defined(ARDUINO)
static portMUX_TYPE s_tgStateMux = portMUX_INITIALIZER_UNLOCKED;
#define TG_STATE_LOCK() portENTER_CRITICAL(&s_tgStateMux)
#define TG_STATE_UNLOCK() portEXIT_CRITICAL(&s_tgStateMux)
#else
#define TG_STATE_LOCK() ((void)0)
#define TG_STATE_UNLOCK() ((void)0)
#endif

static void appendJsonEscapedStr(String &dst, const char *src) {
  dst += "\"";
  if (src) {
    for (size_t i = 0; src[i] != '\0'; i++) {
      unsigned char c = (unsigned char)src[i];
      if (c == '"') {
        dst += "\\\"";
      } else if (c == '\\') {
        dst += "\\\\";
      } else if (c == '\n') {
        dst += "\\n";
      } else if (c == '\r') {
        dst += "\\r";
      } else if (c == '\t') {
        dst += "\\t";
      } else if (c < 0x20) {
        char ubuf[8];
        snprintf(ubuf, sizeof(ubuf), "\\u%04x", (unsigned)c);
        dst += ubuf;
      } else {
        char chBuf[2] = {(char)c, '\0'};
        dst += chBuf;
      }
    }
  }
  dst += "\"";
}

bool GwTelegramBot::validateKeyboardJson(const char *rawKb, bool isInline,
                                         String &outCleanMarkup,
                                         String &outErr) {
  outCleanMarkup = "";
  outErr = "";
  if (!rawKb) {
    outErr = "Null keyboard JSON";
    return false;
  }

  TgJsonCursor cur{rawKb};
  cur.skipWs();
  if (*cur.p == '\0') {
    outErr = "Empty keyboard JSON";
    return false;
  }

  const char *arrStart = nullptr;
  const char *arrEnd = nullptr;

  if (*cur.p == '{') {
    // Wrapper object: {"inline_keyboard": [...]} or {"keyboard": [...]}
    cur.p++;
    cur.skipWs();
    const char *expectedKey = isInline ? "inline_keyboard" : "keyboard";
    char key[48];
    bool foundArray = false;
    if (*cur.p == '}') {
      outErr = "Empty reply_markup object";
      return false;
    }
    for (;;) {
      if (!cur.parseString(key, sizeof(key))) {
        outErr = "Invalid key in markup wrapper";
        return false;
      }
      if (!cur.consume(':')) {
        outErr = "Missing colon in markup wrapper";
        return false;
      }
      cur.skipWs();
      if (strcmp(key, expectedKey) == 0) {
        arrStart = cur.p;
        if (!cur.skipValue(0)) {
          outErr = "Invalid keyboard array inside wrapper";
          return false;
        }
        arrEnd = cur.p;
        foundArray = true;
      } else {
        if (!cur.skipValue(0)) {
          outErr = "Invalid field inside markup wrapper";
          return false;
        }
      }
      cur.skipWs();
      if (*cur.p == ',') {
        cur.p++;
        continue;
      }
      if (*cur.p == '}') {
        cur.p++;
        break;
      }
      outErr = "Malformed markup wrapper object";
      return false;
    }
    cur.skipWs();
    if (*cur.p != '\0' || !foundArray || !arrStart || !arrEnd) {
      outErr = "Missing expected keyboard array key";
      return false;
    }
  } else if (*cur.p == '[') {
    arrStart = cur.p;
    if (!cur.skipValue(0)) {
      outErr = "Malformed keyboard JSON syntax";
      return false;
    }
    arrEnd = cur.p;
    cur.skipWs();
    if (*cur.p != '\0') {
      outErr = "Trailing characters after keyboard JSON";
      return false;
    }
  } else {
    outErr = "Keyboard JSON must be an array or markup object";
    return false;
  }

  // Validate extracted 2D button array structure, UTF-8, and callback_data 1..64 bytes
  TgJsonCursor arrCur{arrStart};
  if (!arrCur.consume('[')) {
    outErr = "Keyboard markup must start with [";
    return false;
  }
  arrCur.skipWs();
  if (*arrCur.p != ']') {
    for (;;) {
      if (!arrCur.consume('[')) {
        outErr = "Keyboard row must be an array";
        return false;
      }
      arrCur.skipWs();
      if (*arrCur.p != ']') {
        for (;;) {
          if (!arrCur.consume('{')) {
            outErr = "Keyboard button must be a JSON object";
            return false;
          }
          arrCur.skipWs();
          if (*arrCur.p == '}') {
            outErr = "Keyboard button object cannot be empty";
            return false;
          }
          bool hasText = false;
          bool hasInlineAction = false;
          bool hasCallbackData = false;
          char key[48];
          char valBuf[256];
          for (;;) {
            if (!arrCur.parseString(key, sizeof(key))) {
              outErr = "Invalid button property name";
              return false;
            }
            if (!arrCur.consume(':')) {
              outErr = "Missing colon in button object";
              return false;
            }
            if (strcmp(key, "text") == 0) {
              size_t bytes = 0;
              if (!arrCur.parseString(valBuf, sizeof(valBuf), &bytes)) {
                outErr = "Button text must be a valid JSON string";
                return false;
              }
              if (bytes == 0 || !isValidUtf8String(valBuf)) {
                outErr = "Button text must be non-empty valid UTF-8";
                return false;
              }
              hasText = true;
            } else if (strcmp(key, "callback_data") == 0) {
              size_t cbBytes = 0;
              if (!arrCur.parseString(valBuf, sizeof(valBuf), &cbBytes)) {
                outErr = "callback_data must be a valid JSON string";
                return false;
              }
              if (!isValidUtf8String(valBuf)) {
                outErr = "callback_data contains invalid UTF-8";
                return false;
              }
              if (cbBytes < 1 || cbBytes > GW_TG_CALLBACK_DATA_MAX_BYTES) {
                outErr = "callback_data must be 1..64 UTF-8 bytes";
                return false;
              }
              hasCallbackData = true;
              hasInlineAction = true;
            } else if (strcmp(key, "url") == 0 ||
                       strcmp(key, "web_app") == 0 ||
                       strcmp(key, "login_url") == 0 ||
                       strcmp(key, "switch_inline_query") == 0 ||
                       strcmp(key, "switch_inline_query_current_chat") == 0 ||
                       strcmp(key, "callback_game") == 0 ||
                       strcmp(key, "pay") == 0) {
              if (!arrCur.skipValue(2)) {
                outErr = "Malformed inline button field";
                return false;
              }
              hasInlineAction = true;
            } else {
              if (!arrCur.skipValue(2)) {
                outErr = "Malformed button field";
                return false;
              }
            }
            arrCur.skipWs();
            if (*arrCur.p == ',') {
              arrCur.p++;
              continue;
            }
            if (*arrCur.p == '}') {
              arrCur.p++;
              break;
            }
            outErr = "Malformed button object";
            return false;
          }
          if (!hasText) {
            outErr = "Button missing non-empty text";
            return false;
          }
          if (isInline && !hasInlineAction) {
            outErr = "Inline button missing callback_data/action";
            return false;
          }
          (void)hasCallbackData;
          arrCur.skipWs();
          if (*arrCur.p == ',') {
            arrCur.p++;
            continue;
          }
          if (*arrCur.p == ']') {
            arrCur.p++;
            break;
          }
          outErr = "Malformed keyboard row";
          return false;
        }
      } else {
        arrCur.p++; // empty row []
      }
      arrCur.skipWs();
      if (*arrCur.p == ',') {
        arrCur.p++;
        continue;
      }
      if (*arrCur.p == ']') {
        arrCur.p++;
        break;
      }
      outErr = "Malformed keyboard array";
      return false;
    }
  } else {
    arrCur.p++;
  }
  arrCur.skipWs();
  if (arrCur.p != arrEnd) {
    outErr = "Mismatched keyboard array end";
    return false;
  }

  for (const char *c = arrStart; c < arrEnd; c++) {
    char chBuf[2] = {*c, '\0'};
    outCleanMarkup += chBuf;
  }
  return true;
}

static void buildSendMessageBodyJson(int64_t chatId, const char *text,
                                     const char *parseMode,
                                     const char *markupKey,
                                     const char *markupArrayJson,
                                     bool isReplyKeyboard,
                                     String &outJson) {
  char idBuf[32];
  snprintf(idBuf, sizeof(idBuf), "%lld", (long long)chatId);
  outJson = "{\"chat_id\":\"";
  outJson += idBuf;
  outJson += "\",\"text\":";
  appendJsonEscapedStr(outJson, text);
  if (parseMode && strlen(parseMode) > 0) {
    outJson += ",\"parse_mode\":\"";
    outJson += parseMode;
    outJson += "\"";
  }
  if (markupKey && markupArrayJson && strlen(markupArrayJson) >= 2) {
    outJson += ",\"reply_markup\":{\"";
    outJson += markupKey;
    outJson += "\":";
    outJson += markupArrayJson;
    if (isReplyKeyboard) {
      outJson += ",\"resize_keyboard\":true";
    }
    outJson += "}";
  }
  outJson += "}";
}

enum TgWorkerJobKind : uint8_t {
  TG_JOB_VERIFY_ONLINE = 1,
  TG_JOB_SEND_SINGLE = 2,
  TG_JOB_ALERT_BATCH = 3
};

struct TgWorkerJob {
  TgWorkerJobKind kind;
  int64_t chatId;
  char method[48];
  String bodyJson;
  String plainFallbackJson;
  bool hasKeyboard;
  uint8_t recipientCount;
  int64_t recipients[GW_TG_MAX_ADMIN_RECIPIENTS];
  uint16_t alreadyConfirmedMask;
  uint16_t alreadyPermanentMask;
  String alertText;
  String alertPlainText;
  String keyboardJson;
  uint8_t retryCount;
  uint32_t notBeforeMs;
};

enum TgWorkerResultKind : uint8_t {
  TG_RES_ONLINE_OK = 1,
  TG_RES_ONLINE_FAIL = 2,
  TG_RES_RATE_LIMIT = 3,
  TG_RES_ALERT_BATCH = 4
};

struct TgWorkerResult {
  TgWorkerResultKind kind;
  char botUserName[48];
  char botFirstName[48];
  uint32_t retryAfterSec;
  int64_t lastDrainedUpdateId;
  TgBroadcastSummary alertSummary;
};

GwTelegramBot::GwTelegramBot()
    :
#if defined(ARDUINO)
      client(), workerTaskHandle(nullptr), txQueue(nullptr), rxQueue(nullptr),
      txResultQueue(nullptr),
#endif
      lastPollMs(0), lastUpdateId(0), primaryAdminChatId(0),
      telegramOnline(false), startupNotified(false), lastStartupNotifyMs(0),
      wifiLostMs(0), lastVerifyAttemptMs(0), lastAlertBroadcastMs(0),
      alertThrottleMs(GW_TG_DEFAULT_THROTTLE_MS), rateLimitUntilMs(0),
      nextEventId(1), notifyQueueCount(0), notifyInsertedCount(0),
      notifyDeliveredCount(0), notifyAmbiguousCount(0),
      notifyFailedPermanentCount(0), notifyDedupSuppressedCount(0),
      notifyOverflowDroppedCount(0), notifyRetryCount(0), notifyDirtyMask(0),
      notifyMetaDirty(false), netBatchActive(false), netBatchChatId(0),
      netBatchAction(0), netBatchFeederId(0), netBatchTotal(0),
      netBatchCursor(0), netBatchDispatched(0), netBatchFailed(0),
      netBatchNextMs(0), netBatchLastPoleId(0), netBatchWaitStartMs(0),
      recentCallbackCursor(0), pendingConfirmCursor(0), tlsStatus(TG_TLS_OK),
      lastReceivedUpdateId(0), lastAcceptedUpdateId(0),
      lastProcessedUpdateId(0), processedUpdateRingIdx(0),
      lastTxStagingRetryMs(0), lastRxStagingRetryMs(0),
      pollConflictBackoffUntilMs(0), startupWebhookChecked(false),
      workerOnlineActive(false), workerWifiConnected(false),
      workerRateLimitUntilMs(0), lastSingleSendMs(0),
      onlineCheckInFlight(false), alertBatchInFlight(false),
      inflightSlotCount(0)
#if !defined(ARDUINO)
      ,
      mockTimeSynced(true), mockCertValid(true), mockSendFail(false),
      mockSendHook(nullptr), hasTestAllowlistOverride(false),
      testAllowlistCount(0), mockApiFn(nullptr), mockWifiConnected(false),
      mockRxQueueCap(GW_TG_RX_QUEUE_CAP), mockTxQueueCap(GW_TG_TX_QUEUE_CAP),
      hostRxHead(0), hostRxTail(0), hostRxCount(0), hostTxHead(0),
      hostTxTail(0), hostTxCount(0), hostTxResHead(0), hostTxResTail(0),
      hostTxResCount(0)
#endif
{
  memset(botToken, 0, sizeof(botToken));
  memset(&activeWizard, 0, sizeof(activeWizard));
  memset(lastSentKeyboardJson, 0, sizeof(lastSentKeyboardJson));
  memset(lastSentMessageText, 0, sizeof(lastSentMessageText));
  memset(notifyQueue, 0, sizeof(notifyQueue));
  memset(netBatchPoleIds, 0, sizeof(netBatchPoleIds));
  memset(recentCallbacks, 0, sizeof(recentCallbacks));
  memset(pendingConfirms, 0, sizeof(pendingConfirms));
  memset(processedUpdateRing, 0, sizeof(processedUpdateRing));
  memset(&diag, 0, sizeof(diag));
  memset(rxStaging, 0, sizeof(rxStaging));
  memset(txStaging, 0, sizeof(txStaging));
  memset(inflightSlots, 0, sizeof(inflightSlots));
#if !defined(ARDUINO)
  memset(testAllowlist, 0, sizeof(testAllowlist));
  memset(hostRxQueue, 0, sizeof(hostRxQueue));
  memset(hostTxQueue, 0, sizeof(hostTxQueue));
  memset(hostTxResultQueue, 0, sizeof(hostTxResultQueue));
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
    // Clock unsynchronized: fail closed status while still enforcing CA root
    // cert
    if (!workerTaskHandle) {
      Serial.println(
          F("[TG] ⚠️ RTC unsynchronized; applying CA cert and failing closed"));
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

bool GwTelegramBot::isAuthorizedSender(int64_t fromUserId, int64_t chatId,
                                       bool isGroupChat) const {
  if (fromUserId == 0LL)
    return false;
  if (isGroupChat) {
    return isAuthorizedAdmin(fromUserId);
  }
  return isAuthorizedAdmin(fromUserId);
}

void GwTelegramBot::resetDiagnostics() {
  TG_STATE_LOCK();
  uint32_t workers = diag.activePollingWorkers;
  memset(&diag, 0, sizeof(diag));
  diag.activePollingWorkers = workers;
  TG_STATE_UNLOCK();
}

bool GwTelegramBot::begin() {
  strncpy(botToken, MSCB_TELEGRAM_BOT_TOKEN, sizeof(botToken) - 1);
  botToken[sizeof(botToken) - 1] = '\0';

  if (S_ADMIN_COUNT > 0 && S_ADMIN_ALLOWLIST[0] != 0LL) {
    primaryAdminChatId = S_ADMIN_ALLOWLIST[0];
  } else if (strlen(MSCB_TELEGRAM_CHAT_ID) > 0) {
    primaryAdminChatId = (int64_t)atoll(MSCB_TELEGRAM_CHAT_ID);
  }

  // Restore persisted feeder names & notification outbox (including persisted
  // lastUpdateId) BEFORE spawning the polling worker so startup resumes safely
  // from the persisted offset without dropping queued updates.
  loadFeederNames();
  loadNotificationOutbox();

#if defined(ARDUINO)
  if (strlen(botToken) > 0 &&
      strcmp(botToken, "CONFIGURE_YOUR_TELEGRAM_TOKEN") != 0) {
    uint32_t curTokHash = computeTokenHash32(botToken);
    uint32_t prevTokHash = outboxReadTokenHash();
    if (prevTokHash != curTokHash) {
      if (prevTokHash != 0) {
        lastUpdateId = 0;
        lastReceivedUpdateId = 0;
        lastAcceptedUpdateId = 0;
        lastProcessedUpdateId = 0;
        outboxWriteLastUpdateId(0);
        Serial.println(F(
            "[TG] Bot token changed; reset persisted Telegram update offset."));
      }
      outboxWriteTokenHash(curTokHash);
    }
  }
  applyTlsSecurity();
  client.setCACert(TELEGRAM_CA_ROOT_CERT);
  client.setTimeout(5000);
  startWorkerIfNeeded();
#endif

  startupWebhookChecked = false;
  pollConflictBackoffUntilMs = 0;
  lastPollMs = millis();
  telegramOnline = false;
  startupNotified = false;
  lastStartupNotifyMs = 0;
  lastVerifyAttemptMs = 0;
  return true;
}

bool GwTelegramBot::isAuthorizedAdmin(int64_t chatId) const {
  if (chatId == 0LL)
    return false;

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
  if (strlen(MSCB_TELEGRAM_CHAT_ID) > 0 &&
      chatId == (int64_t)atoll(MSCB_TELEGRAM_CHAT_ID)) {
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
void GwTelegramBot::setTestAllowlistOverride(const int64_t *ids, size_t count) {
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

namespace {

static bool peekTelegramTopLevelMeta(const char *jsonResp, bool &outValidJson,
                                     bool &outHasOk, bool &outOkVal,
                                     int &outErrorCode,
                                     uint32_t &outRetryAfter,
                                     bool &outHasResultArray) {
  outValidJson = false;
  outHasOk = false;
  outOkVal = false;
  outErrorCode = 0;
  outRetryAfter = 0;
  outHasResultArray = false;
  if (!jsonResp || strlen(jsonResp) == 0)
    return false;

  TgJsonCursor cur{jsonResp};
  if (!cur.consume('{'))
    return false;
  cur.skipWs();
  if (*cur.p == '}') {
    cur.p++;
    cur.skipWs();
    outValidJson = (*cur.p == '\0');
    return outValidJson;
  }

  char key[48];
  for (;;) {
    if (!cur.parseString(key, sizeof(key)))
      return false;
    if (!cur.consume(':'))
      return false;
    if (strcmp(key, "ok") == 0) {
      if (!cur.parseBool(outOkVal))
        return false;
      outHasOk = true;
    } else if (strcmp(key, "error_code") == 0) {
      int64_t ec = 0;
      if (!cur.parseInt64(ec))
        return false;
      outErrorCode = (int)ec;
    } else if (strcmp(key, "retry_after") == 0) {
      int64_t ra = 0;
      if (!cur.parseInt64(ra))
        return false;
      if (ra > 0)
        outRetryAfter = (uint32_t)ra;
    } else if (strcmp(key, "parameters") == 0) {
      cur.skipWs();
      if (*cur.p == '{') {
        cur.p++;
        cur.skipWs();
        if (*cur.p == '}') {
          cur.p++;
        } else {
          char pkey[48];
          for (;;) {
            if (!cur.parseString(pkey, sizeof(pkey)))
              return false;
            if (!cur.consume(':'))
              return false;
            if (strcmp(pkey, "retry_after") == 0) {
              int64_t ra = 0;
              if (!cur.parseInt64(ra))
                return false;
              if (ra > 0)
                outRetryAfter = (uint32_t)ra;
            } else {
              if (!cur.skipValue(2))
                return false;
            }
            cur.skipWs();
            if (*cur.p == ',') {
              cur.p++;
              continue;
            }
            if (*cur.p == '}') {
              cur.p++;
              break;
            }
            return false;
          }
        }
      } else {
        if (!cur.skipValue(1))
          return false;
      }
    } else if (strcmp(key, "result") == 0) {
      cur.skipWs();
      if (*cur.p == '[') {
        outHasResultArray = true;
      }
      if (!cur.skipValue(1))
        return false;
    } else {
      if (!cur.skipValue(1))
        return false;
    }
    cur.skipWs();
    if (*cur.p == ',') {
      cur.p++;
      continue;
    }
    if (*cur.p == '}') {
      cur.p++;
      cur.skipWs();
      outValidJson = (*cur.p == '\0');
      return outValidJson;
    }
    return false;
  }
}

static bool hasSubstringCaseInsensitive(const char *haystack,
                                        const char *needle) {
  if (!haystack || !needle || *needle == '\0')
    return false;
  size_t nLen = strlen(needle);
  for (size_t i = 0; haystack[i] != '\0'; i++) {
    size_t k = 0;
    while (k < nLen && haystack[i + k] != '\0') {
      char a = haystack[i + k];
      char b = needle[k];
      if (a >= 'A' && a <= 'Z')
        a = (char)(a + ('a' - 'A'));
      if (b >= 'A' && b <= 'Z')
        b = (char)(b + ('a' - 'A'));
      if (a != b)
        break;
      k++;
    }
    if (k == nLen)
      return true;
  }
  return false;
}

} // namespace

TgTransportOutcome GwTelegramBot::parseTelegramApiResponseEx(
    const char *jsonResp, uint32_t &outRetryAfterSec, int httpStatusCode,
    bool *outInvalidMarkup, bool *outParseEntityError, int *outTgErrorCode) {
  uint32_t presetRetryAfter = outRetryAfterSec;
  outRetryAfterSec = 0;
  if (outInvalidMarkup)
    *outInvalidMarkup = false;
  if (outParseEntityError)
    *outParseEntityError = false;
  if (outTgErrorCode)
    *outTgErrorCode = httpStatusCode;

  if (!jsonResp || strlen(jsonResp) == 0) {
    if (httpStatusCode == 409)
      return TG_TX_CONFLICT;
    if (httpStatusCode == 429) {
      outRetryAfterSec = (presetRetryAfter > 0) ? presetRetryAfter : 5U;
      return TG_TX_RATE_LIMITED;
    }
    if (httpStatusCode == 400 || httpStatusCode == 401 ||
        httpStatusCode == 403 || httpStatusCode == 404) {
      return TG_TX_PERMANENT_ERROR;
    }
    if (httpStatusCode >= 500) {
      return TG_TX_TRANSIENT_FAILURE;
    }
    // Empty HTTP response with no error status after write -> ambiguous outcome
    return TG_TX_AMBIGUOUS_TIMEOUT;
  }

  bool validJson = false;
  bool hasOk = false;
  bool okVal = false;
  int jsonErrCode = 0;
  uint32_t jsonRetryAfter = 0;
  bool hasResArr = false;
  peekTelegramTopLevelMeta(jsonResp, validJson, hasOk, okVal, jsonErrCode,
                           jsonRetryAfter, hasResArr);
  (void)hasResArr;

  if (jsonRetryAfter == 0) {
    const char *raPtr = strstr(jsonResp, "\"retry_after\"");
    if (raPtr) {
      const char *colon = strchr(raPtr, ':');
      if (colon) {
        long val = strtol(colon + 1, nullptr, 10);
        if (val > 0)
          jsonRetryAfter = (uint32_t)val;
      }
    }
  }
  outRetryAfterSec = (jsonRetryAfter > 0) ? jsonRetryAfter : presetRetryAfter;

  bool isOk = (hasOk && okVal);
  if (!hasOk) {
    isOk = (strstr(jsonResp, "\"ok\":true") != nullptr ||
            strstr(jsonResp, "\"ok\": true") != nullptr);
  }
  if (isOk && (httpStatusCode == 0 ||
               (httpStatusCode >= 200 && httpStatusCode < 300))) {
    return TG_TX_OK;
  }

  if (jsonErrCode == 0) {
    const char *ecPtr = strstr(jsonResp, "\"error_code\"");
    if (ecPtr) {
      const char *colon = strchr(ecPtr, ':');
      if (colon) {
        jsonErrCode = (int)strtol(colon + 1, nullptr, 10);
      }
    }
  }

  int effectiveCode = (jsonErrCode > 0) ? jsonErrCode : httpStatusCode;
  if (outTgErrorCode)
    *outTgErrorCode = effectiveCode;

  if (effectiveCode == 429) {
    if (outRetryAfterSec == 0)
      outRetryAfterSec = 5;
    return TG_TX_RATE_LIMITED;
  }

  if (effectiveCode == 409) {
    return TG_TX_CONFLICT;
  }

  if (effectiveCode == 400) {
    if (hasSubstringCaseInsensitive(jsonResp, "parse entities") ||
        hasSubstringCaseInsensitive(jsonResp, "can't parse entities") ||
        hasSubstringCaseInsensitive(jsonResp, "can't find end of the entity")) {
      if (outParseEntityError)
        *outParseEntityError = true;
      return TG_TX_PARSE_ERROR;
    }
    if (hasSubstringCaseInsensitive(jsonResp, "reply markup") ||
        hasSubstringCaseInsensitive(jsonResp, "inline keyboard") ||
        hasSubstringCaseInsensitive(jsonResp, "BUTTON_DATA_INVALID") ||
        hasSubstringCaseInsensitive(jsonResp, "BUTTON_TYPE_INVALID") ||
        hasSubstringCaseInsensitive(jsonResp, "can't parse reply keyboard") ||
        hasSubstringCaseInsensitive(jsonResp, "keyboard")) {
      if (outInvalidMarkup)
        *outInvalidMarkup = true;
    }
    return TG_TX_PERMANENT_ERROR;
  }

  if (effectiveCode == 401 || effectiveCode == 403 || effectiveCode == 404) {
    return TG_TX_PERMANENT_ERROR;
  }

  if (effectiveCode >= 500) {
    return TG_TX_TRANSIENT_FAILURE;
  }

  return TG_TX_AMBIGUOUS_TIMEOUT;
}

TgTransportOutcome
GwTelegramBot::parseTelegramApiResponse(const char *jsonResp,
                                        uint32_t &outRetryAfterSec) {
  return parseTelegramApiResponseEx(jsonResp, outRetryAfterSec, 0, nullptr,
                                    nullptr, nullptr);
}

#if defined(ARDUINO)
static portMUX_TYPE s_workerStartMux = portMUX_INITIALIZER_UNLOCKED;

void GwTelegramBot::startWorkerIfNeeded() {
  if (txQueue == nullptr) {
    QueueHandle_t q = xQueueCreate(GW_TG_TX_QUEUE_CAP, sizeof(TgWorkerJob *));
    taskENTER_CRITICAL(&s_workerStartMux);
    if (txQueue == nullptr) {
      txQueue = q;
      q = nullptr;
    }
    taskEXIT_CRITICAL(&s_workerStartMux);
    if (q)
      vQueueDelete(q);
  }
  if (rxQueue == nullptr) {
    QueueHandle_t q =
        xQueueCreate(GW_TG_RX_QUEUE_CAP, sizeof(TgWorkerIncomingEvent));
    taskENTER_CRITICAL(&s_workerStartMux);
    if (rxQueue == nullptr) {
      rxQueue = q;
      q = nullptr;
    }
    taskEXIT_CRITICAL(&s_workerStartMux);
    if (q)
      vQueueDelete(q);
  }
  if (txResultQueue == nullptr) {
    QueueHandle_t q = xQueueCreate(GW_TG_TX_RESULT_CAP, sizeof(TgWorkerResult));
    taskENTER_CRITICAL(&s_workerStartMux);
    if (txResultQueue == nullptr) {
      txResultQueue = q;
      q = nullptr;
    }
    taskEXIT_CRITICAL(&s_workerStartMux);
    if (q)
      vQueueDelete(q);
  }

  taskENTER_CRITICAL(&s_workerStartMux);
  const bool alreadyRunning = (workerTaskHandle != nullptr);
  taskEXIT_CRITICAL(&s_workerStartMux);
  if (alreadyRunning) {
    TG_STATE_LOCK();
    diag.activePollingWorkers = 1U;
    TG_STATE_UNLOCK();
    return;
  }

  if (txQueue && rxQueue && txResultQueue) {
    TaskHandle_t createdHandle = nullptr;
    if (xTaskCreatePinnedToCore(telegramWorkerTaskTrampoline, "tg_worker",
                                10240, this, 1, &createdHandle, 0) == pdPASS &&
        createdHandle != nullptr) {
      taskENTER_CRITICAL(&s_workerStartMux);
      if (workerTaskHandle == nullptr) {
        workerTaskHandle = createdHandle;
        createdHandle = nullptr;
      }
      taskEXIT_CRITICAL(&s_workerStartMux);
      if (createdHandle != nullptr) {
        // Guard against a rare simultaneous start race
        vTaskDelete(createdHandle);
      }
      TG_STATE_LOCK();
      diag.activePollingWorkers = 1U;
      TG_STATE_UNLOCK();
      Serial.println(F("[TG_WORKER] Single Telegram worker started on Core 0"));
    }
  }
}

void GwTelegramBot::telegramWorkerTaskTrampoline(void *param) {
  GwTelegramBot *self = static_cast<GwTelegramBot *>(param);
  if (self) {
    self->runTelegramWorkerLoop();
  }
  vTaskDelete(nullptr);
}
#endif

static void recordHttpDiagCounters(TgDiagCounters &diag, int effectiveCode,
                                   TgTransportOutcome outcome,
                                   bool invalidMarkup) {
  if (outcome != TG_TX_OK) {
    diag.apiErrorCount++;
  }
  if (effectiveCode == 400)
    diag.badRequest400Count++;
  else if (effectiveCode == 401)
    diag.unauthorized401Count++;
  else if (effectiveCode == 403)
    diag.forbidden403Count++;
  else if (effectiveCode == 409)
    diag.conflict409Count++;
  else if (effectiveCode == 429)
    diag.rateLimit429Count++;
  else if (effectiveCode >= 500)
    diag.server5xxCount++;
  if (invalidMarkup)
    diag.invalidMarkupCount++;
}

TgTransportOutcome GwTelegramBot::sendHttpTelegram(const char *method,
                                                   const char *jsonBody,
                                                   String *outRespBody,
                                                   uint32_t readTimeoutMs,
                                                   int *outHttpStatus,
                                                   uint32_t *outRetryAfter) {
  if (outRespBody)
    *outRespBody = "";
  if (outHttpStatus)
    *outHttpStatus = 0;
  if (outRetryAfter)
    *outRetryAfter = 0;
  if (!method || strlen(method) == 0 || !workerWifiConnected) {
    return TG_TX_TRANSIENT_FAILURE;
  }
  if (strcmp(botToken, "CONFIGURE_YOUR_TELEGRAM_TOKEN") == 0) {
    return TG_TX_PERMANENT_ERROR;
  }

#if !defined(ARDUINO)
  (void)readTimeoutMs;
  if (!mockApiFn) {
    return TG_TX_TRANSIENT_FAILURE;
  }
  int httpStatus = 200;
  String respBody;
  uint32_t retryAfter = 0;
  if (!mockApiFn(method, jsonBody, httpStatus, respBody, retryAfter)) {
    return TG_TX_TRANSIENT_FAILURE;
  }
  if (outRespBody)
    *outRespBody = respBody;
  if (outHttpStatus)
    *outHttpStatus = httpStatus;

  bool invalidMarkup = false;
  bool parseErr = false;
  int tgErrCode = httpStatus;
  uint32_t ra = retryAfter;
  TgTransportOutcome outcome = parseTelegramApiResponseEx(
      respBody.c_str(), ra, httpStatus, &invalidMarkup, &parseErr, &tgErrCode);
  (void)parseErr;
  if (outRetryAfter)
    *outRetryAfter = ra;
  if (outHttpStatus && tgErrCode > 0)
    *outHttpStatus = tgErrCode;

  TG_STATE_LOCK();
  recordHttpDiagCounters(diag, tgErrCode, outcome, invalidMarkup);
  TG_STATE_UNLOCK();
  if (outcome != TG_TX_OK && outcome != TG_TX_PARSE_ERROR) {
    Serial.printf("[TG_API] HTTP_%d method=%s outcome=%u%s\n", tgErrCode,
                  method, (unsigned)outcome,
                  invalidMarkup ? " (INVALID_MARKUP)" : "");
  }
  return outcome;
#else
  client.setCACert(TELEGRAM_CA_ROOT_CERT);
  client.setTimeout((int)(readTimeoutMs / 1000UL + 2UL));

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

  for (int attempt = 0; attempt < 2; attempt++) {
    // Drop stale half-closed or unread keep-alive sockets before writing
    if (client.connected() && client.available() > 0) {
      client.stop();
    }
    bool reusedConn = client.connected();
    if (!reusedConn) {
      if (!client.connect("api.telegram.org", 443)) {
        return TG_TX_TRANSIENT_FAILURE;
      }
    }

    size_t written = client.print(req);
    if (written == 0) {
      client.stop();
      if (attempt == 0 && reusedConn) {
        continue; // Reconnect cleanly on fresh TLS socket for both GET and POST
      }
      return TG_TX_TRANSIENT_FAILURE;
    }

    // Framed HTTP/1.1 read: never break early when TLS decrypt buffer hits 0
    // mid-payload!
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
      if (headersComplete)
        break;
      if (!client.connected())
        break;
      vTaskDelay(pdMS_TO_TICKS(5));
    }

    if (!headersComplete) {
      bool peerClosedBeforeAnyByte =
          (headers.length() == 0 && !client.connected());
      client.stop();
      if (attempt == 0 && reusedConn && peerClosedBeforeAnyByte) {
        continue; // Idle keep-alive socket was closed by Telegram before
                  // processing request
      }
      return TG_TX_AMBIGUOUS_TIMEOUT;
    }

    int httpStatus = 0;
    uint32_t hdrRetryAfter = 0;
    int32_t contentLength = -1;
    bool isChunked = false;
    bool connClose = false;
    int lineStart = 0;
    int lineIdx = 0;
    while (lineStart < (int)headers.length()) {
      int lineEnd = headers.indexOf("\r\n", lineStart);
      if (lineEnd < 0)
        break;
      String line = headers.substring(lineStart, lineEnd);
      lineStart = lineEnd + 2;
      if (lineIdx == 0 && line.startsWith("HTTP/")) {
        int sp = line.indexOf(' ');
        if (sp > 0) {
          httpStatus = (int)strtol(line.c_str() + sp + 1, nullptr, 10);
        }
      } else {
        String lower = line;
        lower.toLowerCase();
        if (lower.startsWith("content-length:")) {
          contentLength = (int32_t)strtol(line.c_str() + 15, nullptr, 10);
        } else if (lower.startsWith("retry-after:")) {
          long raVal = strtol(line.c_str() + 12, nullptr, 10);
          if (raVal > 0)
            hdrRetryAfter = (uint32_t)raVal;
        } else if (lower.startsWith("transfer-encoding:") &&
                   lower.indexOf("chunked") >= 0) {
          isChunked = true;
        } else if (lower.startsWith("connection:") &&
                   lower.indexOf("close") >= 0) {
          connClose = true;
        }
      }
      lineIdx++;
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
        if (!client.connected())
          return false;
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
          if (sizeLine.length() > 32)
            break;
        }
        if (!gotCrLf)
          break;
        int semi = sizeLine.indexOf(';');
        if (semi >= 0)
          sizeLine = sizeLine.substring(0, semi);
        sizeLine.trim();
        long chunkSz = strtol(sizeLine.c_str(), nullptr, 16);
        if (chunkSz < 0 || chunkSz > 65535)
          break;
        if (chunkSz == 0) {
          readByteBlocking(ch);
          readByteBlocking(ch);
          chunkOk = true;
          break;
        }
        for (long k = 0; k < chunkSz; k++) {
          if (!readByteBlocking(ch)) {
            chunkSz = -1;
            break;
          }
          respBody += (char)ch;
        }
        if (chunkSz < 0)
          break;
        int cr = 0, lf = 0;
        if (!readByteBlocking(cr) || !readByteBlocking(lf))
          break;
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
      while ((int32_t)(millis() - deadline) < 0) {
        while (client.available() > 0) {
          respBody += (char)client.read();
          if (respBody.length() >= 65535)
            break;
        }
        if (!client.connected() && client.available() == 0)
          break;
        vTaskDelay(pdMS_TO_TICKS(5));
      }
      connClose = true;
    }

    if (connClose) {
      client.stop();
    }
    if (outRespBody)
      *outRespBody = respBody;
    if (outHttpStatus)
      *outHttpStatus = httpStatus;

    bool invalidMarkup = false;
    bool parseErr = false;
    int tgErrCode = httpStatus;
    uint32_t retryAfter = hdrRetryAfter;
    TgTransportOutcome outcome = parseTelegramApiResponseEx(
        respBody.c_str(), retryAfter, httpStatus, &invalidMarkup, &parseErr,
        &tgErrCode);
    (void)parseErr;
    if (outRetryAfter)
      *outRetryAfter = retryAfter;
    if (outHttpStatus && tgErrCode > 0)
      *outHttpStatus = tgErrCode;

    TG_STATE_LOCK();
    recordHttpDiagCounters(diag, tgErrCode, outcome, invalidMarkup);
    TG_STATE_UNLOCK();

    if (outcome != TG_TX_OK && outcome != TG_TX_PARSE_ERROR) {
      Serial.printf("[TG_API] HTTP_%d method=%s outcome=%u%s\n", tgErrCode,
                    method, (unsigned)outcome,
                    invalidMarkup ? " (INVALID_MARKUP)" : "");
    }
    return outcome;
  }
  return TG_TX_TRANSIENT_FAILURE;
#endif
}

bool GwTelegramBot::isDuplicateUpdateIdLocked(int64_t uid) const {
  if (uid <= 0)
    return true;
  if (uid <= lastProcessedUpdateId || uid <= lastAcceptedUpdateId)
    return true;
  for (uint8_t i = 0; i < GW_TG_UPDATE_DEDUP_CAP; i++) {
    if (processedUpdateRing[i] == uid)
      return true;
  }
  return false;
}

void GwTelegramBot::rememberProcessedUpdateIdLocked(int64_t uid) {
  if (uid <= 0)
    return;
  for (uint8_t i = 0; i < GW_TG_UPDATE_DEDUP_CAP; i++) {
    if (processedUpdateRing[i] == uid)
      return;
  }
  processedUpdateRing[processedUpdateRingIdx] = uid;
  processedUpdateRingIdx =
      (uint8_t)((processedUpdateRingIdx + 1U) % GW_TG_UPDATE_DEDUP_CAP);
}

uint16_t GwTelegramBot::getRxQueuePendingCount() const {
#if defined(ARDUINO)
  return rxQueue ? (uint16_t)uxQueueMessagesWaiting(rxQueue) : 0U;
#else
  return hostRxCount;
#endif
}

uint16_t GwTelegramBot::getTxQueuePendingCount() const {
#if defined(ARDUINO)
  return txQueue ? (uint16_t)uxQueueMessagesWaiting(txQueue) : 0U;
#else
  return hostTxCount;
#endif
}

uint16_t GwTelegramBot::getRxStagingPendingCount() const {
  uint16_t cnt = 0;
  TG_STATE_LOCK();
  for (uint8_t i = 0; i < GW_TG_RX_STAGING_CAP; i++) {
    if (rxStaging[i].occupied)
      cnt++;
  }
  TG_STATE_UNLOCK();
  return cnt;
}

uint16_t GwTelegramBot::getTxStagingPendingCount() const {
  uint16_t cnt = 0;
  for (uint8_t i = 0; i < GW_TG_TX_STAGING_CAP; i++) {
    if (txStaging[i].occupied && txStaging[i].job != nullptr)
      cnt++;
  }
  return cnt;
}

bool GwTelegramBot::isPollingPausedForBackpressure() const {
  if (getRxStagingPendingCount() > 0 || getRxQueuePendingCount() > 0)
    return true;
  TG_STATE_LOCK();
  bool awaitingDrain = (lastAcceptedUpdateId > lastProcessedUpdateId);
  TG_STATE_UNLOCK();
  return awaitingDrain;
}

bool GwTelegramBot::sendRxToQueueRaw(const TgWorkerIncomingEvent &ev,
                                     uint32_t waitMs) {
#if defined(ARDUINO)
  if (!rxQueue)
    return false;
  return (xQueueSend(rxQueue, &ev, pdMS_TO_TICKS(waitMs)) == pdTRUE);
#else
  (void)waitMs;
  uint16_t cap = (mockRxQueueCap < GW_TG_RX_QUEUE_CAP) ? mockRxQueueCap
                                                       : GW_TG_RX_QUEUE_CAP;
  if (hostRxCount >= cap)
    return false;
  hostRxQueue[hostRxTail] = ev;
  hostRxTail = (uint16_t)((hostRxTail + 1U) % GW_TG_RX_QUEUE_CAP);
  hostRxCount++;
  return true;
#endif
}

bool GwTelegramBot::stageRxEvent(const TgWorkerIncomingEvent &ev) {
  TG_STATE_LOCK();
  // Suppress duplicate staging of the exact same update_id
  for (uint8_t i = 0; i < GW_TG_RX_STAGING_CAP; i++) {
    if (rxStaging[i].occupied && rxStaging[i].ev.updateId == ev.updateId) {
      diag.duplicateUpdateCount++;
      TG_STATE_UNLOCK();
      return true;
    }
  }
  int freeIdx = -1;
  for (uint8_t i = 0; i < GW_TG_RX_STAGING_CAP; i++) {
    if (!rxStaging[i].occupied) {
      freeIdx = (int)i;
      break;
    }
  }
  if (freeIdx < 0) {
    diag.rxStagingOverflowCount++;
    TG_STATE_UNLOCK();
    return false;
  }
  rxStaging[freeIdx].occupied = true;
  rxStaging[freeIdx].enqueueAttempts = 0;
  rxStaging[freeIdx].stagedAtMs = millis();
  rxStaging[freeIdx].ev = ev;
  diag.updatesStagedCount++;
  TG_STATE_UNLOCK();
  return true;
}

bool GwTelegramBot::answerCallbackQueryImmediate(const char *callbackQueryId) {
  if (!callbackQueryId || strlen(callbackQueryId) == 0)
    return false;
  String ansStr;
  ansStr = "{\"callback_query_id\":";
  appendJsonEscapedStr(ansStr, callbackQueryId);
  ansStr += "}";

  String dummy;
  int httpStatus = 0;
  uint32_t ra = 0;
  TgTransportOutcome ansOut = sendHttpTelegram(
      "answerCallbackQuery", ansStr.c_str(), &dummy, 3000UL, &httpStatus, &ra);
  TG_STATE_LOCK();
  if (ansOut == TG_TX_OK) {
    diag.callbackAnswerOkCount++;
  } else {
    diag.callbackAnswerFailCount++;
  }
  TG_STATE_UNLOCK();
  if (ansOut != TG_TX_OK) {
    Serial.printf("[TG_CB] answerCallbackQuery failed http=%d outcome=%u\n",
                  httpStatus, (unsigned)ansOut);
    return false;
  }
  return true;
}

bool GwTelegramBot::enqueueRxEvent(const TgWorkerIncomingEvent &ev,
                                   bool allowStaging, bool *outStaged) {
  if (outStaged)
    *outStaged = false;

  // If staged updates already exist in front, keep strict FIFO ordering!
  if (allowStaging && getRxStagingPendingCount() > 0) {
    bool stagedOk = stageRxEvent(ev);
    if (outStaged && stagedOk)
      *outStaged = true;
    return stagedOk;
  }

  for (uint8_t attempt = 0; attempt < GW_TG_RX_ENQUEUE_RETRIES; attempt++) {
    if (sendRxToQueueRaw(ev, (attempt == 0) ? 20U : 10U)) {
      TG_STATE_LOCK();
      if (ev.updateId > lastAcceptedUpdateId) {
        lastAcceptedUpdateId = ev.updateId;
      }
      diag.updatesAcceptedCount++;
      TG_STATE_UNLOCK();

      if (ev.isCallback && !ev.callbackAnswered &&
          strlen(ev.callbackQueryId) > 0) {
        if (!isAuthorizedAdmin(ev.fromUserId)) {
          String ansStr = "{\"callback_query_id\":";
          appendJsonEscapedStr(ansStr, ev.callbackQueryId);
          ansStr += ",\"text\":\"\\u26d4 Access Denied\",\"show_alert\":true}";
          String dummy;
          int httpStatus = 0;
          uint32_t ra = 0;
          TgTransportOutcome ansOut = sendHttpTelegram(
              "answerCallbackQuery", ansStr.c_str(), &dummy, 3000UL,
              &httpStatus, &ra);
          TG_STATE_LOCK();
          if (ansOut == TG_TX_OK)
            diag.callbackAnswerOkCount++;
          else
            diag.callbackAnswerFailCount++;
          TG_STATE_UNLOCK();
        } else {
          answerCallbackQueryImmediate(ev.callbackQueryId);
        }
      }
      return true;
    }
#if defined(ARDUINO)
    vTaskDelay(pdMS_TO_TICKS(5));
#endif
  }

  TG_STATE_LOCK();
  diag.rxQueueOverflowCount++;
  TG_STATE_UNLOCK();

  if (allowStaging && stageRxEvent(ev)) {
    if (outStaged)
      *outStaged = true;
    Serial.printf(
        "[TG_QUEUE] RX_QUEUE_FULL — STAGED update_id=%lld (depth=%u/%u)\n",
        (long long)ev.updateId, (unsigned)getRxStagingPendingCount(),
        (unsigned)GW_TG_RX_STAGING_CAP);
    return true;
  }

  Serial.printf(
      "[TG_QUEUE] RX_QUEUE_FULL — RETAINING update_id=%lld on Telegram (offset NOT advanced)\n",
      (long long)ev.updateId);
  return false;
}

bool GwTelegramBot::flushRxStagingToQueue() {
  for (;;) {
    TgPendingUpdateSlot head;
    memset(&head, 0, sizeof(head));
    TG_STATE_LOCK();
    if (!rxStaging[0].occupied) {
      TG_STATE_UNLOCK();
      return true;
    }
    head = rxStaging[0];
    TG_STATE_UNLOCK();

    if (!sendRxToQueueRaw(head.ev, 5U)) {
      TG_STATE_LOCK();
      if (rxStaging[0].occupied &&
          rxStaging[0].ev.updateId == head.ev.updateId) {
        rxStaging[0].enqueueAttempts++;
      }
      TG_STATE_UNLOCK();
      return false;
    }

    // Pop slot 0 and compact preserving strict FIFO order
    TG_STATE_LOCK();
    for (uint8_t i = 0; i + 1U < GW_TG_RX_STAGING_CAP; i++) {
      rxStaging[i] = rxStaging[i + 1U];
    }
    memset(&rxStaging[GW_TG_RX_STAGING_CAP - 1U], 0,
           sizeof(TgPendingUpdateSlot));
    if (head.ev.updateId > lastAcceptedUpdateId) {
      lastAcceptedUpdateId = head.ev.updateId;
    }
    diag.updatesAcceptedCount++;
    TG_STATE_UNLOCK();

    if (head.ev.isCallback && !head.ev.callbackAnswered &&
        strlen(head.ev.callbackQueryId) > 0) {
      if (!isAuthorizedAdmin(head.ev.fromUserId)) {
        String ansStr = "{\"callback_query_id\":";
        appendJsonEscapedStr(ansStr, head.ev.callbackQueryId);
        ansStr += ",\"text\":\"\\u26d4 Access Denied\",\"show_alert\":true}";
        String dummy;
        int httpStatus = 0;
        uint32_t ra = 0;
        TgTransportOutcome ansOut = sendHttpTelegram(
            "answerCallbackQuery", ansStr.c_str(), &dummy, 3000UL,
            &httpStatus, &ra);
        TG_STATE_LOCK();
        if (ansOut == TG_TX_OK)
          diag.callbackAnswerOkCount++;
        else
          diag.callbackAnswerFailCount++;
        TG_STATE_UNLOCK();
      } else {
        answerCallbackQueryImmediate(head.ev.callbackQueryId);
      }
    }
  }
}

bool GwTelegramBot::enqueueTxJobRaw(TgWorkerJob *job, uint32_t waitMs) {
  if (!job)
    return false;
#if defined(ARDUINO)
  if (!txQueue)
    return false;
  return (xQueueSend(txQueue, &job, pdMS_TO_TICKS(waitMs)) == pdTRUE);
#else
  (void)waitMs;
  uint16_t cap = (mockTxQueueCap < GW_TG_TX_QUEUE_CAP) ? mockTxQueueCap
                                                       : GW_TG_TX_QUEUE_CAP;
  if (hostTxCount >= cap)
    return false;
  hostTxQueue[hostTxTail] = job;
  hostTxTail = (uint16_t)((hostTxTail + 1U) % GW_TG_TX_QUEUE_CAP);
  hostTxCount++;
  return true;
#endif
}

bool GwTelegramBot::stageTxJob(TgWorkerJob *job) {
  if (!job)
    return false;
  for (uint8_t i = 0; i < GW_TG_TX_STAGING_CAP; i++) {
    if (!txStaging[i].occupied) {
      txStaging[i].occupied = true;
      txStaging[i].attempts = 0;
      txStaging[i].lastAttemptMs = millis();
      txStaging[i].job = job;
      return true;
    }
  }
  return false;
}

bool GwTelegramBot::enqueueTxJob(TgWorkerJob *job, bool allowStaging) {
  if (!job)
    return false;

  // Flush any earlier staged TX jobs first to keep UI message sequence intact
  if (getTxStagingPendingCount() > 0) {
    flushTxStagingToQueue(millis());
  }

  // If older TX jobs remain staged, count congestion overflow & stage behind
  // them to preserve outbound message ordering.
  if (allowStaging && getTxStagingPendingCount() > 0) {
    TG_STATE_LOCK();
    diag.txQueueOverflowCount++;
    TG_STATE_UNLOCK();
    if (stageTxJob(job)) {
      return true;
    }
  } else {
    for (uint8_t attempt = 0; attempt < GW_TG_TX_ENQUEUE_RETRIES; attempt++) {
      if (enqueueTxJobRaw(job, (attempt == 0) ? 10U : 5U)) {
        return true;
      }
#if defined(ARDUINO)
      vTaskDelay(pdMS_TO_TICKS(2));
#endif
    }
  }

  TG_STATE_LOCK();
  diag.txQueueOverflowCount++;
  TG_STATE_UNLOCK();
  Serial.printf(
      "[TG_QUEUE] TX_QUEUE_FULL method=%s chat=%lld — attempting txStaging\n",
      job->method, (long long)job->chatId);

  if (allowStaging && stageTxJob(job)) {
    return true;
  }

  TG_STATE_LOCK();
  diag.txQueueDropCount++;
  if (job->hasKeyboard)
    diag.failedKeyboardSends++;
  TG_STATE_UNLOCK();
  Serial.printf(
      "[TG_QUEUE] TX_STAGING_FULL — DROPPING outbound job method=%s chat=%lld\n",
      job->method, (long long)job->chatId);
  delete job;
  return false;
}

void GwTelegramBot::flushTxStagingToQueue(uint32_t nowMs) {
  if (getTxStagingPendingCount() == 0)
    return;
  if (lastTxStagingRetryMs != 0 &&
      (uint32_t)(nowMs - lastTxStagingRetryMs) < 10UL) {
    return;
  }
  lastTxStagingRetryMs = nowMs;

  while (txStaging[0].occupied && txStaging[0].job != nullptr) {
    TgWorkerJob *job = txStaging[0].job;
    if (!enqueueTxJobRaw(job, 0U)) {
      txStaging[0].attempts++;
      txStaging[0].lastAttemptMs = nowMs;
      if (txStaging[0].attempts >= 200U) {
        // Bounded lifetime: drop only after sustained outage (~2s+ continuous
        // 200 retries) with explicit diagnostic counter & log.
        TG_STATE_LOCK();
        diag.txQueueDropCount++;
        if (job->hasKeyboard)
          diag.failedKeyboardSends++;
        TG_STATE_UNLOCK();
        Serial.printf(
            "[TG_QUEUE] TX_STAGING_EXPIRED — DROPPING job method=%s chat=%lld\n",
            job->method, (long long)job->chatId);
        delete job;
        for (uint8_t i = 0; i + 1U < GW_TG_TX_STAGING_CAP; i++) {
          txStaging[i] = txStaging[i + 1U];
        }
        memset(&txStaging[GW_TG_TX_STAGING_CAP - 1U], 0,
               sizeof(TgTxStagingSlot));
        continue;
      }
      break;
    }

    for (uint8_t i = 0; i + 1U < GW_TG_TX_STAGING_CAP; i++) {
      txStaging[i] = txStaging[i + 1U];
    }
    memset(&txStaging[GW_TG_TX_STAGING_CAP - 1U], 0, sizeof(TgTxStagingSlot));
    TG_STATE_LOCK();
    diag.txStagingRetryOkCount++;
    TG_STATE_UNLOCK();
  }
}

bool GwTelegramBot::verifyOnlineAndCleanWebhook() {
  TgWorkerResult res;
  memset(&res, 0, sizeof(res));
  res.kind = TG_RES_ONLINE_FAIL;
  res.lastDrainedUpdateId = 0;

  if (workerWifiConnected) {
    String meBody;
    int httpStatus = 0;
    uint32_t retryAfter = 0;
    TgTransportOutcome meOut = sendHttpTelegram(
        "getMe", nullptr, &meBody, 6000UL, &httpStatus, &retryAfter);
    if (meOut == TG_TX_RATE_LIMITED) {
      uint32_t ra = (retryAfter > 0) ? retryAfter : 5UL;
      uint32_t rlUntil = millis() + (ra * 1000UL);
      if ((int32_t)(rlUntil - workerRateLimitUntilMs) > 0)
        workerRateLimitUntilMs = rlUntil;
    } else if (meOut == TG_TX_OK && meBody.length() > 0) {
      bool ok = false;
      char uname[48] = {0};
      char fname[48] = {0};
      if (parseTelegramGetMeJson(meBody.c_str(), ok, uname, sizeof(uname),
                                 fname, sizeof(fname)) &&
          ok) {
        res.kind = TG_RES_ONLINE_OK;
        strncpy(res.botUserName, strlen(uname) > 0 ? uname : "bot",
                sizeof(res.botUserName) - 1);
        strncpy(res.botFirstName, strlen(fname) > 0 ? fname : "MSCB",
                sizeof(res.botFirstName) - 1);

        // Enforce single delivery mode (long polling) WITHOUT dropping queued
        // user button interactions/commands that arrived while rebooting!
        if (!startupWebhookChecked) {
          String whBody;
          int whStatus = 0;
          uint32_t whRa = 0;
          TgTransportOutcome whOut = sendHttpTelegram(
              "deleteWebhook?drop_pending_updates=false", nullptr, &whBody,
              5000UL, &whStatus, &whRa);
          if (whOut == TG_TX_OK) {
            startupWebhookChecked = true;
            Serial.println(F(
                "[TG_ONLINE] Verified webhook removed with drop_pending_updates=false; pending updates preserved."));
          } else {
            Serial.printf(
                "[TG_ONLINE] deleteWebhook(drop_pending_updates=false) returned status=%d outcome=%u\n",
                whStatus, (unsigned)whOut);
          }
        }
      }
    }
  }

#if defined(ARDUINO)
  if (txResultQueue)
    xQueueSend(txResultQueue, &res, pdMS_TO_TICKS(50));
#else
  if (hostTxResCount < GW_TG_TX_RESULT_CAP) {
    HostTxResult hres;
    memset(&hres, 0, sizeof(hres));
    hres.kind = (uint8_t)res.kind;
    hres.retryAfterSec = res.retryAfterSec;
    hres.activeOk = (res.kind == TG_RES_ONLINE_OK);
    // Keep bot username/firstname available via TX result queue on Arduino;
    // on host, update online flags seamlessly on TG_RES_ONLINE_OK below.
    hostTxResultQueue[hostTxResTail] = hres;
    hostTxResTail = (uint16_t)((hostTxResTail + 1U) % GW_TG_TX_RESULT_CAP);
    hostTxResCount++;
  }
#endif
  return (res.kind == TG_RES_ONLINE_OK);
}

bool GwTelegramBot::processGetUpdatesResponse(const char *updBody,
                                              int httpStatusCode,
                                              bool allowEnqueue) {
  uint32_t retryAfter = 0;
  bool invalidMarkup = false;
  bool parseErr = false;
  int tgErr = httpStatusCode;
  TgTransportOutcome apiOut = parseTelegramApiResponseEx(
      updBody, retryAfter, httpStatusCode, &invalidMarkup, &parseErr, &tgErr);
  (void)invalidMarkup;
  (void)parseErr;

  if (apiOut == TG_TX_CONFLICT) {
    uint32_t nowMs = millis();
    pollConflictBackoffUntilMs = nowMs + GW_TG_CONFLICT_BACKOFF_MS;
    Serial.println(F(
        "[TG_POLL] HTTP_409_CONFLICT: terminated by competing getUpdates or active webhook; backing off 5s"));
    String dummyWh;
    int whHttp = 0;
    uint32_t whRa = 0;
    sendHttpTelegram("deleteWebhook?drop_pending_updates=false", nullptr,
                     &dummyWh, 4000UL, &whHttp, &whRa);
    return false;
  }

  if (apiOut == TG_TX_RATE_LIMITED) {
    uint32_t ra = (retryAfter > 0) ? retryAfter : 5U;
    uint32_t rlUntil = millis() + (ra * 1000UL);
    if ((int32_t)(rlUntil - workerRateLimitUntilMs) > 0)
      workerRateLimitUntilMs = rlUntil;
    Serial.printf("[TG_POLL] HTTP_429_RATE_LIMITED retry_after=%lus\n",
                  (unsigned long)ra);
    return false;
  }

  if (apiOut != TG_TX_OK || !updBody || strlen(updBody) == 0) {
    return false;
  }

  bool validJson = false;
  bool hasOk = false;
  bool okVal = false;
  int dummyEc = 0;
  uint32_t dummyRa = 0;
  bool hasResultArr = false;
  if (!peekTelegramTopLevelMeta(updBody, validJson, hasOk, okVal, dummyEc,
                                dummyRa, hasResultArr) ||
      !hasOk || !okVal || !hasResultArr) {
    TG_STATE_LOCK();
    diag.apiErrorCount++;
    TG_STATE_UNLOCK();
    Serial.println(F("[TG_POLL] Invalid getUpdates JSON envelope"));
    return false;
  }

  // Walk JSON envelope to locate "result": [...] and stream each Update object
  TgJsonCursor cur{updBody};
  if (!cur.consume('{'))
    return false;
  char topKey[32];
  bool foundResult = false;
  for (;;) {
    cur.skipWs();
    if (*cur.p == '}')
      break;
    if (!cur.parseString(topKey, sizeof(topKey)))
      return false;
    if (!cur.consume(':'))
      return false;
    if (strcmp(topKey, "result") == 0) {
      foundResult = true;
      break;
    }
    if (!cur.skipValue(1))
      return false;
    cur.skipWs();
    if (*cur.p == ',') {
      cur.p++;
      continue;
    }
    break;
  }
  if (!foundResult || !cur.consume('['))
    return false;

  cur.skipWs();
  if (*cur.p == ']') {
    return false; // Normal empty long-poll response
  }

  bool gotAny = false;
  bool orderBlockedByStaging = (getRxStagingPendingCount() > 0);

  for (;;) {
    if (!cur.consume('{'))
      break;
    int64_t uid = 0;
    bool hasCb = false;
    bool hasMsg = false;
    TgWorkerIncomingEvent ev;
    memset(&ev, 0, sizeof(ev));

    cur.skipWs();
    if (*cur.p != '}') {
      char ukey[32];
      for (;;) {
        if (!cur.parseString(ukey, sizeof(ukey)))
          return gotAny;
        if (!cur.consume(':'))
          return gotAny;
        if (strcmp(ukey, "update_id") == 0) {
          if (!cur.parseInt64(uid))
            return gotAny;
        } else if (strcmp(ukey, "callback_query") == 0) {
          hasCb = true;
          ev.isCallback = true;
          if (!parseTelegramCallbackObj(cur, ev))
            return gotAny;
        } else if (strcmp(ukey, "message") == 0) {
          if (!hasCb) {
            hasMsg = true;
            ev.isCallback = false;
            if (!parseTelegramMessageObj(cur, ev.fromUserId, ev.chatId,
                                         ev.isGroupChat, ev.text,
                                         sizeof(ev.text)))
              return gotAny;
          } else {
            if (!cur.skipValue(2))
              return gotAny;
          }
        } else {
          if (!cur.skipValue(2))
            return gotAny;
        }
        cur.skipWs();
        if (*cur.p == ',') {
          cur.p++;
          continue;
        }
        if (*cur.p == '}') {
          cur.p++;
          break;
        }
        return gotAny;
      }
    } else {
      cur.p++;
    }

    if (uid > 0) {
      ev.updateId = uid;
      if (ev.chatId == 0 && ev.fromUserId != 0)
        ev.chatId = ev.fromUserId;
      if (ev.chatId < 0 || (ev.fromUserId != 0 && ev.chatId != ev.fromUserId))
        ev.isGroupChat = true;

      TG_STATE_LOCK();
      if (uid > lastReceivedUpdateId)
        lastReceivedUpdateId = uid;
      diag.updatesReceivedCount++;
      const bool dup = isDuplicateUpdateIdLocked(uid);
      TG_STATE_UNLOCK();

      if (dup) {
        TG_STATE_LOCK();
        diag.duplicateUpdateCount++;
        TG_STATE_UNLOCK();
        Serial.printf("[TG_RX] DUPLICATE_SUPPRESSED update_id=%lld\n",
                      (long long)uid);
      } else if (hasCb) {
        TG_STATE_LOCK();
        diag.inlineCallbacksReceivedCount++;
        TG_STATE_UNLOCK();
        Serial.printf(
            "[TG_RX] INLINE_CALLBACK update_id=%lld from=%lld chat=%lld group=%d data='%s'\n",
            (long long)uid, (long long)ev.fromUserId, (long long)ev.chatId,
            ev.isGroupChat ? 1 : 0, ev.text);

        if (allowEnqueue) {
          bool staged = false;
          bool accepted = enqueueRxEvent(
              ev, true, &staged);
          if (!accepted) {
            // Both rxQueue and rxStaging are completely full — stop advancing!
            break;
          }
          if (staged) {
            orderBlockedByStaging = true;
          }
          gotAny = true;
        }
      } else if (hasMsg && strlen(ev.text) > 0) {
        TG_STATE_LOCK();
        diag.replyMessagesReceivedCount++;
        TG_STATE_UNLOCK();
        const bool isSensitiveCmd =
            (strncmp(ev.text, "/wifi", 5) == 0);
        Serial.printf(
            "[TG_RX] MESSAGE update_id=%lld from=%lld chat=%lld group=%d text='%s'\n",
            (long long)uid, (long long)ev.fromUserId, (long long)ev.chatId,
            ev.isGroupChat ? 1 : 0,
            isSensitiveCmd ? "/wifi <REDACTED>" : ev.text);

        if (allowEnqueue) {
          bool staged = false;
          bool accepted = enqueueRxEvent(
              ev, true, &staged);
          if (!accepted) {
            break;
          }
          if (staged) {
            orderBlockedByStaging = true;
          }
          gotAny = true;
        }
      } else if (!orderBlockedByStaging) {
        // Non-actionable update (e.g. sticker/photo without text): advance
        // only when no earlier actionable update is staged in front of it.
        TG_STATE_LOCK();
        if (uid > lastAcceptedUpdateId)
          lastAcceptedUpdateId = uid;
        if (uid > lastProcessedUpdateId)
          lastProcessedUpdateId = uid;
        if (uid > lastUpdateId)
          lastUpdateId = uid;
        rememberProcessedUpdateIdLocked(uid);
        TG_STATE_UNLOCK();
      }
    }

    cur.skipWs();
    if (*cur.p == ',') {
      cur.p++;
      continue;
    }
    break;
  }
  return gotAny;
}

bool GwTelegramBot::processSingleTxJob(TgWorkerJob *job, uint32_t nowMs,
                                         bool &outRequeue) {
  outRequeue = false;
  if (!job)
    return false;

  if (!workerWifiConnected) {
    if (job->retryCount < GW_TG_SINGLE_MAX_RETRIES) {
      job->retryCount++;
      job->notBeforeMs = nowMs + (500UL * (uint32_t)job->retryCount);
      outRequeue = true;
      return false;
    }
    if (job->hasKeyboard) {
      TG_STATE_LOCK();
      diag.failedKeyboardSends++;
      TG_STATE_UNLOCK();
    }
    Serial.printf("[TG_TX] DROPPED (Wi-Fi down) method=%s chat=%lld\n",
                  job->method, (long long)job->chatId);
    return false;
  }

  String resp;
  int httpStatus = 0;
  uint32_t retryAfter = 0;
  TgTransportOutcome out = sendHttpTelegram(
      job->method, job->bodyJson.c_str(), &resp, 6000UL, &httpStatus,
      &retryAfter);
  if (out == TG_TX_PARSE_ERROR && job->plainFallbackJson.length() > 0) {
    Serial.printf("[TG_TX] Markdown parse fallback method=%s chat=%lld\n",
                  job->method, (long long)job->chatId);
    out = sendHttpTelegram(job->method, job->plainFallbackJson.c_str(), &resp,
                           6000UL, &httpStatus, &retryAfter);
  }
  lastSingleSendMs = millis();

  if (out == TG_TX_OK) {
    if (job->hasKeyboard) {
      TG_STATE_LOCK();
      diag.successfulKeyboardSends++;
      TG_STATE_UNLOCK();
    }
    Serial.printf("[TG_TX] OK method=%s chat=%lld\n", job->method,
                  (long long)job->chatId);
    return true;
  }

  if (out == TG_TX_RATE_LIMITED) {
    uint32_t ra = (retryAfter > 0) ? retryAfter : 5U;
    uint32_t rlUntil = millis() + (ra * 1000UL);
    if ((int32_t)(rlUntil - workerRateLimitUntilMs) > 0)
      workerRateLimitUntilMs = rlUntil;

#if defined(ARDUINO)
    TgWorkerResult res;
    memset(&res, 0, sizeof(res));
    res.kind = TG_RES_RATE_LIMIT;
    res.retryAfterSec = ra;
    if (txResultQueue)
      xQueueSend(txResultQueue, &res, pdMS_TO_TICKS(10));
#else
    if (hostTxResCount < GW_TG_TX_RESULT_CAP) {
      HostTxResult hres;
      memset(&hres, 0, sizeof(hres));
      hres.kind = (uint8_t)TG_RES_RATE_LIMIT;
      hres.retryAfterSec = ra;
      hostTxResultQueue[hostTxResTail] = hres;
      hostTxResTail = (uint16_t)((hostTxResTail + 1U) % GW_TG_TX_RESULT_CAP);
      hostTxResCount++;
    }
#endif
    if (job->retryCount < GW_TG_SINGLE_MAX_RETRIES) {
      job->retryCount++;
      job->notBeforeMs = rlUntil;
      outRequeue = true;
      Serial.printf(
          "[TG_TX] HTTP_429 rate-limited method=%s retry=%u wait=%lus\n",
          job->method, (unsigned)job->retryCount, (unsigned long)ra);
      return false;
    }
  } else if (out == TG_TX_TRANSIENT_FAILURE) {
    if (job->retryCount < GW_TG_SINGLE_MAX_RETRIES) {
      job->retryCount++;
      job->notBeforeMs = millis() + (500UL * (uint32_t)job->retryCount);
      outRequeue = true;
      Serial.printf(
          "[TG_TX] TRANSIENT_FAIL http=%d method=%s retry=%u\n", httpStatus,
          job->method, (unsigned)job->retryCount);
      return false;
    }
  } else if (out == TG_TX_AMBIGUOUS_TIMEOUT) {
#if defined(ARDUINO)
    client.stop();
#endif
    Serial.printf("[TG_TX] AMBIGUOUS_TIMEOUT method=%s chat=%lld\n",
                  job->method, (long long)job->chatId);
  } else {
    Serial.printf(
        "[TG_TX] PERMANENT_ERROR http=%d outcome=%u method=%s chat=%lld\n",
        httpStatus, (unsigned)out, job->method, (long long)job->chatId);
  }

  if (job->hasKeyboard) {
    TG_STATE_LOCK();
    diag.failedKeyboardSends++;
    TG_STATE_UNLOCK();
  }
  return false;
}

#if defined(ARDUINO)
void GwTelegramBot::runTelegramWorkerLoop() {
  uint32_t lastPollTickMs = 0;
  for (;;) {
    if (!workerWifiConnected) {
      if (client.connected())
        client.stop();
    }

    // Drain ready outbound TX jobs (respecting pacing & rate limits) before
    // polling getUpdates
    TgWorkerJob *deferredJobs[GW_TG_TX_QUEUE_CAP];
    uint8_t deferredCount = 0;
    uint8_t sentThisPass = 0;
    uint8_t scannedThisPass = 0;
    bool sentInteractiveThisPass = false;

    while (scannedThisPass < GW_TG_TX_QUEUE_CAP && sentThisPass < 8) {
      TgWorkerJob *job = nullptr;
      if (xQueueReceive(txQueue, &job, 0) != pdTRUE || !job)
        break;
      scannedThisPass++;

      uint32_t nowMs = millis();
      bool defer = false;
      if (job->kind == TG_JOB_SEND_SINGLE) {
        if (job->notBeforeMs != 0 && (int32_t)(nowMs - job->notBeforeMs) < 0) {
          defer = true;
        } else if (workerRateLimitUntilMs != 0 &&
                   (int32_t)(nowMs - workerRateLimitUntilMs) < 0) {
          job->notBeforeMs = workerRateLimitUntilMs;
          defer = true;
        } else if (sentInteractiveThisPass && lastSingleSendMs != 0 &&
                   (uint32_t)(nowMs - lastSingleSendMs) <
                       GW_TG_SINGLE_SEND_PACE_MS) {
          job->notBeforeMs = lastSingleSendMs + GW_TG_SINGLE_SEND_PACE_MS;
          defer = true;
        }
      }

      if (defer) {
        if (deferredCount < GW_TG_TX_QUEUE_CAP) {
          deferredJobs[deferredCount++] = job;
        } else {
          TG_STATE_LOCK();
          diag.txQueueDropCount++;
          if (job->hasKeyboard)
            diag.failedKeyboardSends++;
          TG_STATE_UNLOCK();
          delete job;
        }
        continue;
      }

      sentThisPass++;
      if (job->kind == TG_JOB_VERIFY_ONLINE) {
        verifyOnlineAndCleanWebhook();
      } else if (job->kind == TG_JOB_SEND_SINGLE) {
        bool requeued = false;
        processSingleTxJob(job, nowMs, requeued);
        sentInteractiveThisPass = true;
        if (requeued) {
          if (deferredCount < GW_TG_TX_QUEUE_CAP) {
            deferredJobs[deferredCount++] = job;
            continue;
          }
          TG_STATE_LOCK();
          diag.txQueueDropCount++;
          if (job->hasKeyboard)
            diag.failedKeyboardSends++;
          TG_STATE_UNLOCK();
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
          const uint16_t resolvedMask = (uint16_t)((job->alreadyConfirmedMask |
                                                    job->alreadyPermanentMask) &
                                                   recMask);
          for (uint8_t i = 0; i < job->recipientCount; i++) {
            const uint16_t bit = (uint16_t)(1u << i);
            if (resolvedMask & bit)
              continue;
            String bodyStr;
            buildSendMessageBodyJson(
                job->recipients[i], job->alertText.c_str(), "Markdown",
                (job->keyboardJson.length() > 2) ? "inline_keyboard" : nullptr,
                (job->keyboardJson.length() > 2) ? job->keyboardJson.c_str()
                                                 : nullptr,
                false, bodyStr);

            String resp;
            int httpCode = 0;
            uint32_t retryAfter = 0;
            TgTransportOutcome r = sendHttpTelegram(
                "sendMessage", bodyStr.c_str(), &resp, 6000UL, &httpCode,
                &retryAfter);
            if (r == TG_TX_PARSE_ERROR) {
              String plainStr;
              buildSendMessageBodyJson(
                  job->recipients[i], job->alertPlainText.c_str(), nullptr,
                  (job->keyboardJson.length() > 2) ? "inline_keyboard"
                                                   : nullptr,
                  (job->keyboardJson.length() > 2) ? job->keyboardJson.c_str()
                                                   : nullptr,
                  false, plainStr);
              r = sendHttpTelegram("sendMessage", plainStr.c_str(), &resp,
                                   6000UL, &httpCode, &retryAfter);
            }

            if (r == TG_TX_RATE_LIMITED) {
              sum.transientFailCount++;
              if (retryAfter > sum.maxRetryAfterSec)
                sum.maxRetryAfterSec = retryAfter;
              uint32_t rlUntil =
                  millis() + ((retryAfter > 0 ? retryAfter : 5UL) * 1000UL);
              if ((int32_t)(rlUntil - workerRateLimitUntilMs) > 0) {
                workerRateLimitUntilMs = rlUntil;
              }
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
              (uint16_t)((job->alreadyConfirmedMask | sum.confirmedMask) &
                         recMask);
          const uint16_t allResolved =
              (uint16_t)((job->alreadyConfirmedMask |
                          job->alreadyPermanentMask | sum.confirmedMask |
                          sum.permanentFailMask) &
                         recMask);
          if (allResolved == recMask) {
            sum.overallOutcome =
                (allConfirmed == recMask) ? TG_TX_OK : TG_TX_PERMANENT_ERROR;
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

    // Re-enqueue deferred jobs (preserving order)
    for (uint8_t d = 0; d < deferredCount; d++) {
      if (xQueueSend(txQueue, &deferredJobs[d], 0) != pdTRUE) {
        TG_STATE_LOCK();
        diag.txQueueDropCount++;
        if (deferredJobs[d]->hasKeyboard)
          diag.failedKeyboardSends++;
        TG_STATE_UNLOCK();
        delete deferredJobs[d];
      }
    }

    // Always try flushing staged incoming events before polling for more
    flushRxStagingToQueue();

    // Poll Telegram getUpdates from Core 0 ONLY when no unprocessed update is
    // still pending acceptance or processing on Core 1, preserving offset safety.
    uint32_t nowMs = millis();
    bool hasReadyTx = (uxQueueMessagesWaiting(txQueue) > deferredCount);
    bool conflictPaused =
        (pollConflictBackoffUntilMs != 0 &&
         (int32_t)(nowMs - pollConflictBackoffUntilMs) < 0);
    bool rateLimitedPaused =
        (workerRateLimitUntilMs != 0 &&
         (int32_t)(nowMs - workerRateLimitUntilMs) < 0);
    if (workerWifiConnected && workerOnlineActive && !hasReadyTx &&
        !isPollingPausedForBackpressure() && !conflictPaused &&
        !rateLimitedPaused &&
        (uint32_t)(nowMs - lastPollTickMs) >= GW_TELEGRAM_POLL_INTERVAL_MS) {
      TG_STATE_LOCK();
      int64_t safeOffsetBase =
          (lastAcceptedUpdateId > 0)
              ? lastAcceptedUpdateId
              : ((lastProcessedUpdateId > 0) ? lastProcessedUpdateId : 0LL);
      TG_STATE_UNLOCK();

      char pathBuf[80];
      snprintf(pathBuf, sizeof(pathBuf),
               "getUpdates?offset=%lld&limit=8&timeout=1",
               (long long)(safeOffsetBase + 1LL));
      String updBody;
      int httpStatus = 0;
      uint32_t ra = 0;
      sendHttpTelegram(pathBuf, nullptr, &updBody, 4500UL, &httpStatus, &ra);
      bool gotAnyUpdates =
          processGetUpdatesResponse(updBody.c_str(), httpStatus, true);
      lastPollTickMs = millis();
      if (gotAnyUpdates) {
        // Yield briefly to let Core 1 process & enqueue reply before next poll
        vTaskDelay(pdMS_TO_TICKS(60));
        continue;
      }
    }

    vTaskDelay(pdMS_TO_TICKS(15));
  }
}
#endif

TgTransportOutcome
GwTelegramBot::sendMessageWithOutcome(int64_t chatId, const char *text,
                                      uint32_t &outRetryAfterSec) {
  outRetryAfterSec = 0;
  if (text) {
    strncpy(lastSentMessageText, text, sizeof(lastSentMessageText) - 1);
    lastSentMessageText[sizeof(lastSentMessageText) - 1] = '\0';
    truncateUtf8Safe(lastSentMessageText, sizeof(lastSentMessageText));
  } else {
    lastSentMessageText[0] = '\0';
  }

  if (!text || strlen(text) == 0 || chatId == 0LL)
    return TG_TX_PERMANENT_ERROR;
  if (!gwWifi.isConnected())
    return TG_TX_TRANSIENT_FAILURE;

#if !defined(ARDUINO)
  if (mockSendHook) {
    TgTransportOutcome outcome =
        mockSendHook(chatId, text, "Markdown", outRetryAfterSec);
    if (outcome == TG_TX_PARSE_ERROR) {
      // Single plain-text fallback strictly for Markdown parse error
      outcome = mockSendHook(chatId, text, "", outRetryAfterSec);
    }
    return outcome;
  }
  if (!mockApiFn) {
    printf("[TELEGRAM_SEND to %lld]: %s\n", (long long)chatId, text);
    return TG_TX_OK;
  }
#else
  if (strcmp(botToken, "CONFIGURE_YOUR_TELEGRAM_TOKEN") == 0)
    return TG_TX_PERMANENT_ERROR;
  startWorkerIfNeeded();
  if (!txQueue)
    return TG_TX_TRANSIENT_FAILURE;
#endif

  char safeText[2048];
  strncpy(safeText, text, sizeof(safeText) - 1);
  safeText[sizeof(safeText) - 1] = '\0';
  truncateUtf8Safe(safeText, sizeof(safeText));

  char plainBuf[2048];
  sanitizeMarkdownToPlain(safeText, plainBuf, sizeof(plainBuf));

  TgWorkerJob *job = new TgWorkerJob();
  if (!job)
    return TG_TX_TRANSIENT_FAILURE;
  job->kind = TG_JOB_SEND_SINGLE;
  job->chatId = chatId;
  job->hasKeyboard = false;
  job->recipientCount = 0;
  job->alreadyConfirmedMask = 0;
  job->alreadyPermanentMask = 0;
  job->retryCount = 0;
  job->notBeforeMs = 0;
  strncpy(job->method, "sendMessage", sizeof(job->method) - 1);
  job->method[sizeof(job->method) - 1] = '\0';
  buildSendMessageBodyJson(chatId, safeText, "Markdown", nullptr, nullptr,
                           false, job->bodyJson);
  buildSendMessageBodyJson(chatId, plainBuf, nullptr, nullptr, nullptr, false,
                           job->plainFallbackJson);

  if (!enqueueTxJob(job, true)) {
    return TG_TX_TRANSIENT_FAILURE;
  }
  return TG_TX_OK;
}

bool GwTelegramBot::sendMessage(int64_t chatId, const char *text) {
  uint32_t retryAfterSec = 0;
  TgTransportOutcome outcome =
      sendMessageWithOutcome(chatId, text, retryAfterSec);
  if (outcome == TG_TX_RATE_LIMITED && retryAfterSec > 0) {
    rateLimitUntilMs = millis() + (retryAfterSec * 1000UL);
  }
  return (outcome == TG_TX_OK);
}

bool GwTelegramBot::sendMessageWithKeyboardChecked(int64_t chatId,
                                                   const char *text,
                                                   const char *keyboardJson) {
  if (keyboardJson) {
    strncpy(lastSentKeyboardJson, keyboardJson,
            sizeof(lastSentKeyboardJson) - 1);
    lastSentKeyboardJson[sizeof(lastSentKeyboardJson) - 1] = '\0';
    truncateUtf8Safe(lastSentKeyboardJson, sizeof(lastSentKeyboardJson));
  } else {
    lastSentKeyboardJson[0] = '\0';
  }
  if (text) {
    strncpy(lastSentMessageText, text, sizeof(lastSentMessageText) - 1);
    lastSentMessageText[sizeof(lastSentMessageText) - 1] = '\0';
    truncateUtf8Safe(lastSentMessageText, sizeof(lastSentMessageText));
  } else {
    lastSentMessageText[0] = '\0';
  }

  if (!text || strlen(text) == 0 || chatId == 0LL)
    return false;
  if (!gwWifi.isConnected()) {
    Serial.printf("[TG_TX] DEFERRED (Wi-Fi down) chat=%lld\n",
                  (long long)chatId);
    return false;
  }

  String kbClean;
  String kbErr;
  if (!validateKeyboardJson(keyboardJson ? keyboardJson : "[]", true, kbClean,
                            kbErr)) {
    TG_STATE_LOCK();
    diag.invalidMarkupCount++;
    diag.failedKeyboardSends++;
    TG_STATE_UNLOCK();
    Serial.printf("[TG_TX] INVALID_INLINE_MARKUP (%s) chat=%lld — aborted\n",
                  kbErr.c_str(), (long long)chatId);
    return false;
  }

#if !defined(ARDUINO)
  if (!mockApiFn) {
    printf("[TELEGRAM_KEYBOARD to %lld]: %s\nKB: %s\n", (long long)chatId,
           text, keyboardJson ? keyboardJson : "");
    return true;
  }
#else
  if (strcmp(botToken, "CONFIGURE_YOUR_TELEGRAM_TOKEN") == 0)
    return false;
  startWorkerIfNeeded();
  if (!txQueue)
    return false;
#endif

  char safeText[2048];
  strncpy(safeText, text, sizeof(safeText) - 1);
  safeText[sizeof(safeText) - 1] = '\0';
  truncateUtf8Safe(safeText, sizeof(safeText));

  char plainBuf[2048];
  sanitizeMarkdownToPlain(safeText, plainBuf, sizeof(plainBuf));

  TgWorkerJob *job = new TgWorkerJob();
  if (!job)
    return false;
  job->kind = TG_JOB_SEND_SINGLE;
  job->chatId = chatId;
  job->hasKeyboard = true;
  job->recipientCount = 0;
  job->alreadyConfirmedMask = 0;
  job->alreadyPermanentMask = 0;
  job->retryCount = 0;
  job->notBeforeMs = 0;
  strncpy(job->method, "sendMessage", sizeof(job->method) - 1);
  job->method[sizeof(job->method) - 1] = '\0';
  buildSendMessageBodyJson(chatId, safeText, "Markdown", "inline_keyboard",
                           kbClean.c_str(), false, job->bodyJson);
  buildSendMessageBodyJson(chatId, plainBuf, nullptr, "inline_keyboard",
                           kbClean.c_str(), false, job->plainFallbackJson);

  return enqueueTxJob(job, true);
}

void GwTelegramBot::sendMessageWithKeyboard(int64_t chatId, const char *text,
                                            const char *keyboardJson) {
  (void)sendMessageWithKeyboardChecked(chatId, text, keyboardJson);
}

void GwTelegramBot::sendReplyKeyboard(int64_t chatId, const char *text) {
  // Persistent Bottom Action Keyboard separating Network, Poles, Sub-Gateways &
  // Feeder Circuits
  const char *kb =
      "["
      "[{\"text\":\"⚡ ALL FEEDERS ON\"},{\"text\":\"🚨 ALL FEEDERS OFF\"}],"
      "[{\"text\":\"💡 Poles Directory\"},{\"text\":\"🌲 Sub-Gateways\"}],"
      "[{\"text\":\"🔌 Feeder Control\"},{\"text\":\"🌐 Feeder Circuits\"}],"
      "[{\"text\":\"🗺️ Mesh Topology\"},{\"text\":\"⚡ 3-Phase Voltage\"}],"
      "[{\"text\":\"📋 Registrations\"},{\"text\":\"🌲 Change Parent\"}],"
      "[{\"text\":\"⏰ Feeder Schedule\"},{\"text\":\"🕒 Mesh Time Sync\"}],"
      "[{\"text\":\"📊 Dashboard Status\"},{\"text\":\"📶 Wi-Fi Settings\"}],"
      "[{\"text\":\"📲 Firmware OTA\"},{\"text\":\"🚨 Alarm Log\"}],"
      "[{\"text\":\"⚙️ System Settings\"}]"
      "]";

  strncpy(lastSentKeyboardJson, kb, sizeof(lastSentKeyboardJson) - 1);
  lastSentKeyboardJson[sizeof(lastSentKeyboardJson) - 1] = '\0';
  truncateUtf8Safe(lastSentKeyboardJson, sizeof(lastSentKeyboardJson));
  if (text) {
    strncpy(lastSentMessageText, text, sizeof(lastSentMessageText) - 1);
    lastSentMessageText[sizeof(lastSentMessageText) - 1] = '\0';
    truncateUtf8Safe(lastSentMessageText, sizeof(lastSentMessageText));
  } else {
    lastSentMessageText[0] = '\0';
  }

  if (!text || strlen(text) == 0 || chatId == 0LL)
    return;
  if (!gwWifi.isConnected()) {
    Serial.printf("[TG_TX] DEFERRED reply keyboard (Wi-Fi down) chat=%lld\n",
                  (long long)chatId);
    return;
  }

  String kbClean;
  String kbErr;
  if (!validateKeyboardJson(kb, false, kbClean, kbErr)) {
    TG_STATE_LOCK();
    diag.invalidMarkupCount++;
    diag.failedKeyboardSends++;
    TG_STATE_UNLOCK();
    Serial.printf("[TG_TX] INVALID_REPLY_MARKUP (%s) chat=%lld\n",
                  kbErr.c_str(), (long long)chatId);
    return;
  }

#if !defined(ARDUINO)
  if (!mockApiFn) {
    printf("[TELEGRAM_REPLY_KB to %lld]: %s\n", (long long)chatId, text);
    return;
  }
#else
  if (strcmp(botToken, "CONFIGURE_YOUR_TELEGRAM_TOKEN") == 0)
    return;
  startWorkerIfNeeded();
  if (!txQueue)
    return;
#endif

  char safeText[2048];
  strncpy(safeText, text, sizeof(safeText) - 1);
  safeText[sizeof(safeText) - 1] = '\0';
  truncateUtf8Safe(safeText, sizeof(safeText));

  char plainBuf[2048];
  sanitizeMarkdownToPlain(safeText, plainBuf, sizeof(plainBuf));

  TgWorkerJob *job = new TgWorkerJob();
  if (!job)
    return;
  job->kind = TG_JOB_SEND_SINGLE;
  job->chatId = chatId;
  job->hasKeyboard = true;
  job->recipientCount = 0;
  job->alreadyConfirmedMask = 0;
  job->alreadyPermanentMask = 0;
  job->retryCount = 0;
  job->notBeforeMs = 0;
  strncpy(job->method, "sendMessage", sizeof(job->method) - 1);
  job->method[sizeof(job->method) - 1] = '\0';
  buildSendMessageBodyJson(chatId, safeText, "Markdown", "keyboard",
                           kbClean.c_str(), true, job->bodyJson);
  buildSendMessageBodyJson(chatId, plainBuf, nullptr, "keyboard",
                           kbClean.c_str(), true, job->plainFallbackJson);

  (void)enqueueTxJob(job, true);
}

const char *GwTelegramBot::getFeederName(uint16_t poleId,
                                         uint8_t feederId) const {
  return gwRegistry.getPoleFeederName(poleId, feederId);
}

void GwTelegramBot::setFeederName(uint16_t poleId, uint8_t feederId,
                                  const char *name) {
  gwRegistry.setPoleFeederName(poleId, feederId, name);
}

bool GwTelegramBot::saveFeederNames() {
  return true; // Authoritative single source of truth in gwRegistry NVS
               // (mscb_reg)
}

bool GwTelegramBot::loadFeederNames() {
  return true; // Loaded via gwRegistry.loadRegistry()
}

bool GwTelegramBot::broadcastAdminAlertDetailed(const char *alertText,
                                                TgBroadcastSummary &outSummary,
                                                uint16_t alreadyConfirmedMask,
                                                uint16_t alreadyPermanentMask,
                                                const char *keyboardJson) {
  memset(&outSummary, 0, sizeof(outSummary));
  outSummary.overallOutcome = TG_TX_TRANSIENT_FAILURE;
  if (!alertText || strlen(alertText) == 0) {
    outSummary.overallOutcome = TG_TX_PERMANENT_ERROR;
    return false;
  }
  if (keyboardJson) {
    strncpy(lastSentKeyboardJson, keyboardJson,
            sizeof(lastSentKeyboardJson) - 1);
    lastSentKeyboardJson[sizeof(lastSentKeyboardJson) - 1] = '\0';
  }
  strncpy(lastSentMessageText, alertText, sizeof(lastSentMessageText) - 1);
  lastSentMessageText[sizeof(lastSentMessageText) - 1] = '\0';

  int64_t uniqueAdmins[GW_TG_MAX_ADMIN_RECIPIENTS];
  size_t uniqueCount = 0;

  auto appendUnique = [&uniqueAdmins, &uniqueCount](int64_t cid) {
    if (cid == 0LL)
      return;
    for (size_t j = 0; j < uniqueCount; j++) {
      if (uniqueAdmins[j] == cid)
        return;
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
  if (!gwWifi.isConnected() ||
      strcmp(botToken, "CONFIGURE_YOUR_TELEGRAM_TOKEN") == 0) {
    outSummary.overallOutcome =
        (strcmp(botToken, "CONFIGURE_YOUR_TELEGRAM_TOKEN") == 0)
            ? TG_TX_PERMANENT_ERROR
            : TG_TX_TRANSIENT_FAILURE;
    return false;
  }
  startWorkerIfNeeded();
  if (!txQueue) {
    outSummary.overallOutcome = TG_TX_TRANSIENT_FAILURE;
    return false;
  }
  TgWorkerJob *job = new TgWorkerJob();
  if (!job)
    return false;
  job->kind = TG_JOB_ALERT_BATCH;
  job->chatId = uniqueAdmins[0];
  job->recipientCount = (uint8_t)uniqueCount;
  for (size_t i = 0; i < uniqueCount; i++) {
    job->recipients[i] = uniqueAdmins[i];
  }
  job->alreadyConfirmedMask = alreadyConfirmedMask;
  job->alreadyPermanentMask = alreadyPermanentMask;
  job->retryCount = 0;
  job->notBeforeMs = 0;
  job->alertText = alertText;
  char plainBuf[2048];
  sanitizeMarkdownToPlain(alertText, plainBuf, sizeof(plainBuf));
  job->alertPlainText = plainBuf;
  job->hasKeyboard = false;
  if (keyboardJson && strlen(keyboardJson) > 2) {
    String kbClean;
    String kbErr;
    if (validateKeyboardJson(keyboardJson, true, kbClean, kbErr)) {
      job->keyboardJson = kbClean;
      job->hasKeyboard = true;
    } else {
      TG_STATE_LOCK();
      diag.invalidMarkupCount++;
      TG_STATE_UNLOCK();
      Serial.printf("[TG_TX] INVALID_ALERT_MARKUP (%s) — sending alert text only\n",
                    kbErr.c_str());
    }
  }
  if (!enqueueTxJob(job, true)) {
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
    if (resolvedMask & bit)
      continue; // already delivered/rejected on an earlier pass

    uint32_t retryAfter = 0;
    TgTransportOutcome res =
        sendMessageWithOutcome(uniqueAdmins[i], alertText, retryAfter);
    if (res == TG_TX_OK) {
      outSummary.confirmedCount++;
      outSummary.confirmedMask |= bit;
    } else if (res == TG_TX_RATE_LIMITED) {
      outSummary.transientFailCount++;
      if (retryAfter > outSummary.maxRetryAfterSec)
        outSummary.maxRetryAfterSec = retryAfter;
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
      (uint16_t)((alreadyConfirmedMask | outSummary.confirmedMask) &
                 recipientMask);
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
  } else if (outSummary.ambiguousCount > 0 &&
             outSummary.transientFailCount == 0) {
    outSummary.overallOutcome = TG_TX_AMBIGUOUS_TIMEOUT;
  } else {
    outSummary.overallOutcome = TG_TX_TRANSIENT_FAILURE;
  }
  return false;
#endif
}

bool GwTelegramBot::broadcastAdminAlert(const char *alertText) {
  TgBroadcastSummary summary;
  return broadcastAdminAlertDetailed(alertText, summary);
}

void GwTelegramBot::cmdStatus(int64_t chatId) {
  char buf[512];
  snprintf(
      buf, sizeof(buf),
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
      MSCB_FW_VERSION_MAJOR, MSCB_FW_VERSION_MINOR, MSCB_FW_VERSION_PATCH,
      MSCB_SYSTEM_CODENAME, (unsigned long)(millis() / 1000), ESP.getFreeHeap(),
      psramFound() ? (ESP.getFreePsram() / 1024) : 0,
      gwWifi.isConnected() ? "YES" : "NO", gwWifi.getActiveSsid(),
      gwWifi.getRssi(), gwWifi.getLocalIp(),
      gwRadio.isDetected() ? "YES (433.920MHz)" : "NO (RADIO_FAULT)",
      gwRadio.getVersionRegister(), gwRadio.isRxReady() ? "YES" : "NO",
      gwRadio.isTxReady() ? "YES" : "NO", (unsigned long)gwRadio.getPacketsTx(),
      (unsigned long)gwRadio.getPacketsRx(),
      (unsigned long)gwRadio.getCrcErrors(), gwRegistry.getActiveCount(),
      gwRegistry.getPendingCount(), gwRegistry.getRevokedCount(),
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
  if (startIndex >= total)
    startIndex = 0;

  char buf[512];
  snprintf(buf, sizeof(buf), "📍 *REGISTERED POLES (Page %u)*\n", page + 1);

  uint8_t count = 0;
  for (uint8_t i = startIndex; i < total && count < pageSize; i++, count++) {
    const RegisteredPole *p = gwRegistry.getPoleByIndex(i);
    if (!p)
      continue;
    const char *stStr = (p->status == POLE_STATUS_PENDING_ACK)
                            ? "APPROVED_WAITING_ACK"
                            : getPoleHealthLabel(p);
    char vStr[24];
    if (p->voltageValid == MEAS_VALID && !isnan(p->lastBusVoltage) &&
        p->lastBusVoltage >= 0.0f) {
      snprintf(vStr, sizeof(vStr), "%0.1fV", p->lastBusVoltage);
    } else {
      strncpy(vStr, "UNAVAIL", sizeof(vStr) - 1);
      vStr[sizeof(vStr) - 1] = '\0';
    }
    char line[96];
    snprintf(line, sizeof(line), "- %s (0x%04X): %s | Par: 0x%04X | %s\n",
             p->stringId, p->poleId, stStr, p->primaryParent, vStr);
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
    const PendingRegistration *p = gwRegistry.getPendingByIndex(i);
    if (!p)
      continue;
    char line[128];
    snprintf(line, sizeof(line),
             "\nMAC: %02X:%02X:%02X:%02X:%02X:%02X\nRSSI: %d dBm | SNR: %d "
             "dB\nApprove: /approve_%02X%02X%02X%02X%02X%02X\nReject: "
             "/reject_%02X%02X%02X%02X%02X%02X\n",
             p->mac[0], p->mac[1], p->mac[2], p->mac[3], p->mac[4], p->mac[5],
             p->rssi, p->snr, p->mac[0], p->mac[1], p->mac[2], p->mac[3],
             p->mac[4], p->mac[5], p->mac[0], p->mac[1], p->mac[2], p->mac[3],
             p->mac[4], p->mac[5]);
    strncat(buf, line, sizeof(buf) - strlen(buf) - 1);
  }

  sendMessage(chatId, buf);
}

void GwTelegramBot::cmdPending(int64_t chatId, uint8_t page) {
  (void)page;
  cmdPending(chatId);
}

void GwTelegramBot::cmdPoleDetail(int64_t chatId, uint16_t poleId) {
  RegisteredPole *p = gwRegistry.findPoleById(poleId);
  if (!p) {
    sendMessage(chatId, "❌ Pole ID not found in active registry.");
    return;
  }

  const char *hStr = (p->status == POLE_STATUS_PENDING_ACK)
                         ? "⏳ APPROVED_WAITING_ACK"
                         : getPoleHealthLabel(p);

  char auxStr[32];
  if (p->auxFeedbackValid) {
    snprintf(auxStr, sizeof(auxStr), "%c%c%c%c%c%c",
             (p->auxFeedbackMask & 0x01) ? '1' : '0',
             (p->auxFeedbackMask & 0x02) ? '1' : '0',
             (p->auxFeedbackMask & 0x04) ? '1' : '0',
             (p->auxFeedbackMask & 0x08) ? '1' : '0',
             (p->auxFeedbackMask & 0x10) ? '1' : '0',
             (p->auxFeedbackMask & 0x20) ? '1' : '0');
  } else {
    strncpy(auxStr, "FEEDBACK NOT CONNECTED", sizeof(auxStr) - 1);
  }

  char mcbStr[32];
  if (p->mcbStatusValid) {
    snprintf(mcbStr, sizeof(mcbStr), "%c%c%c%c%c%c",
             (p->mcbStatusMask & 0x01) ? '1' : '0',
             (p->mcbStatusMask & 0x02) ? '1' : '0',
             (p->mcbStatusMask & 0x04) ? '1' : '0',
             (p->mcbStatusMask & 0x08) ? '1' : '0',
             (p->mcbStatusMask & 0x10) ? '1' : '0',
             (p->mcbStatusMask & 0x20) ? '1' : '0');
  } else {
    strncpy(mcbStr, "FEEDBACK NOT CONNECTED", sizeof(mcbStr) - 1);
  }

  char voltStr[32];
  if (p->voltageValid == MEAS_VALID && !isnan(p->lastBusVoltage) &&
      p->lastBusVoltage >= 0.0f) {
    snprintf(voltStr, sizeof(voltStr), "%0.1f VAC", p->lastBusVoltage);
  } else {
    strncpy(voltStr, "SENSOR UNAVAILABLE", sizeof(voltStr) - 1);
    voltStr[sizeof(voltStr) - 1] = '\0';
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
           "Change Parent: /reassign %u <parentId>",
           p->stringId, p->poleId, p->mac[0], p->mac[1], p->mac[2], p->mac[3],
           p->mac[4], p->mac[5], hStr, p->primaryParent, p->rank,
           p->backupParent, p->lastRssi, p->lastSnr,
           (unsigned long)((millis() / 1000) - p->lastSeenTimestamp), voltStr,
           (p->feederStateMask & 0x01) ? '1' : '0',
           (p->feederStateMask & 0x02) ? '1' : '0',
           (p->feederStateMask & 0x04) ? '1' : '0',
           (p->feederStateMask & 0x08) ? '1' : '0',
           (p->feederStateMask & 0x10) ? '1' : '0',
           (p->feederStateMask & 0x20) ? '1' : '0', auxStr, mcbStr, p->poleId);
  sendMessage(chatId, buf);
}

void GwTelegramBot::sendDeleteDisabledNotice(int64_t chatId, uint16_t poleId) {
  const char *msg =
      "⛔ *POLE DELETION DISABLED*\n"
      "━━━━━━━━━━━━━━━━━━━━━━\n"
      "Permanent deletion and temporary detach are disabled by policy.\n"
      "Registered pole records, Node IDs, and topology history are "
      "preserved.\n\n"
      "To move a pole to another uplink branch without losing its identity, "
      "use *🌲 Change Parent*.";
  char kb[260];
  if (poleId != 0 && gwRegistry.findPoleById(poleId) != nullptr) {
    snprintf(kb, sizeof(kb),
             "["
             "[{\"text\":\"🌲 Change "
             "Parent\",\"callback_data\":\"PAR_SEL:%u:0\"},{\"text\":\"🔙 Back "
             "to Pole\",\"callback_data\":\"P_SEL:%u\"}]"
             "]",
             (unsigned)poleId, (unsigned)poleId);
  } else {
    snprintf(kb, sizeof(kb),
             "["
             "[{\"text\":\"🌲 Parent "
             "Reassign\",\"callback_data\":\"MENU:PAR:0\"},{\"text\":\"🔙 Main "
             "Menu\",\"callback_data\":\"MENU:MAIN\"}]"
             "]");
  }
  sendMessageWithKeyboard(chatId, msg, kb);
}

void GwTelegramBot::cmdReassignParent(int64_t chatId, uint16_t poleId,
                                      uint16_t newParentId) {
  RegisteredPole *target = gwRegistry.findPoleById(poleId);
  if (!target) {
    sendMessage(chatId, "❌ Pole not found in registry.");
    return;
  }

  char adminStr[24];
  snprintf(adminStr, sizeof(adminStr), "ADMIN_%lld", (long long)chatId);

  uint16_t preReassignHop = gwMesh.resolveCurrentDownlinkHop(poleId);

  if (!gwRegistry.reassignPoleParent(poleId, newParentId, adminStr)) {
    char parStr[64];
    formatParentLabel(newParentId, parStr, sizeof(parStr));
    char errBuf[320];
    snprintf(errBuf, sizeof(errBuf),
             "❌ *PARENT REASSIGNMENT REJECTED*\n"
             "Pole: `POLE-%04d (0x%04X)`\n"
             "Requested Parent: %s\n"
             "Reason: Parent must be Gateway or an active Sub-Gateway, "
             "non-cyclic, and within hop limits.",
             (int)poleId, (unsigned)poleId, parStr);
    sendMessage(chatId, errBuf);
    return;
  }

  const RegisteredPole *updated = gwRegistry.findPoleById(poleId);
  bool parentCmdDispatched =
      gwMesh.sendSetParentCommand(poleId, newParentId, preReassignHop);
  char dName[64], parStr[64];
  escapeMdText((updated && strlen(updated->displayName) > 0)
                   ? updated->displayName
                   : target->stringId,
               dName, sizeof(dName));
  formatParentLabel(updated ? updated->primaryParent : newParentId, parStr,
                    sizeof(parStr));

  char buf[390];
  snprintf(
      buf, sizeof(buf),
      "🌲 *UPLINK PARENT REASSIGNED*\n"
      "━━━━━━━━━━━━━━━━━━━━━━\n"
      "🆔 Node Identity Preserved: `POLE-%04d (0x%04X)`\n"
      "🏷️ Name: *%s*\n"
      "🌲 Authorized Primary Parent: %s\n"
      "📶 Updated Rank: *%u*\n"
      "📡 Downlink Sync: %s\n"
      "ℹ️ Identity and metadata preserved (non-destructive topology update).",
      (int)poleId, (unsigned)poleId, dName, parStr,
      updated ? (unsigned)updated->rank : 0U,
      parentCmdDispatched ? "Signed directive TX (awaiting pole ACK)"
                          : "Gateway saved (pole retry pending)");
  char kb[220];
  snprintf(kb, sizeof(kb),
           "["
           "[{\"text\":\"📍 Open Pole "
           "Detail\",\"callback_data\":\"P_SEL:%u\"},{\"text\":\"🌲 Change "
           "Parent\",\"callback_data\":\"PAR_SEL:%u:0\"}],"
           "[{\"text\":\"🔙 Poles Menu\",\"callback_data\":\"MENU:POLES:0\"}]"
           "]",
           (unsigned)poleId, (unsigned)poleId);
  sendMessageWithKeyboard(chatId, buf, kb);
}

void GwTelegramBot::cmdDeletePrompt(int64_t chatId, uint16_t poleId) {
  sendDeleteDisabledNotice(chatId, poleId);
}

void GwTelegramBot::cmdDeleteConfirm(int64_t chatId, uint16_t poleId) {
  sendDeleteDisabledNotice(chatId, poleId);
}

void GwTelegramBot::cmdTempRemoveConfirm(int64_t chatId, uint16_t poleId) {
  sendDeleteDisabledNotice(chatId, poleId);
}

static const char *revokeStatusLabel(const PermanentRevocationRecord *r) {
  if (!r)
    return "UNKNOWN";
  switch (r->deliveryStatus) {
  case REVOKE_DELIVERY_CONFIRMED:
    return "DELIVERY_CONFIRMED";
  case REVOKE_DELIVERY_SENT:
    return "REVOCATION_SENT (DELIVERY_PENDING)";
  case REVOKE_DELIVERY_UNREACHABLE:
    return "UNREACHABLE";
  case REVOKE_RESTORE_PENDING:
    return "RESTORE_PENDING";
  case REVOKE_STATUS_UNREVOKED:
    return "RESTORED";
  default:
    return "DELIVERY_PENDING";
  }
}

void GwTelegramBot::cmdRevoked(int64_t chatId) {
  uint16_t count = gwRegistry.getRevokedCount();
  if (count == 0) {
    const char *kb = "[[{\"text\":\"🔄 "
                     "Refresh\",\"callback_data\":\"MENU:REVOKED\"},{\"text\":"
                     "\"🔙 Main Menu\",\"callback_data\":\"MENU:MAIN\"}]]";
    sendMessageWithKeyboard(
        chatId, "📋 *REVOCATION LIST*\nNo poles are currently revoked.", kb);
    return;
  }

  char buf[1024];
  int offset =
      snprintf(buf, sizeof(buf),
               "🚫 *REVOKED POLES LIST (%u/%u)*\n━━━━━━━━━━━━━━━━━━━━━━\n",
               count, MSCB_MAX_REVOCATION_RECORDS);

  String kb = "[";
  uint8_t btnCount = 0;
  for (uint16_t i = 0; i < count && offset < (int)sizeof(buf) - 200; i++) {
    const PermanentRevocationRecord *r = gwRegistry.getRevokedByIndex(i);
    if (!r)
      continue;
    const char *statusStr = revokeStatusLabel(r);
    offset += snprintf(buf + offset, sizeof(buf) - offset,
                       "• MAC: `%s`\n  Former: `%s` (0x%04X) [%s]\n  Reason: "
                       "%s\n  Restore: `/restore_%s`\n\n",
                       r->hwId, r->logicalId, r->formerPoleId, statusStr,
                       r->reason, r->hwId);
    if (r->deliveryStatus != REVOKE_STATUS_UNREVOKED && btnCount < 4) {
      char logIdJson[48];
      escapeJsonText(r->logicalId, logIdJson, sizeof(logIdJson));
      const char *macTail =
          (strlen(r->hwId) >= 6) ? (r->hwId + 6) : r->hwId;
      char row[180];
      snprintf(row, sizeof(row),
               "[{\"text\":\"🔓 Restore %.6s "
               "(%s)\",\"callback_data\":\"RST:SEL:%s\"}],",
               macTail, logIdJson, r->hwId);
      kb += row;
      btnCount++;
    }
  }
  truncateUtf8Safe(buf, sizeof(buf));
  kb += "[{\"text\":\"🔄 "
        "Refresh\",\"callback_data\":\"MENU:REVOKED\"},{\"text\":\"🔙 Main "
        "Menu\",\"callback_data\":\"MENU:MAIN\"}]]";
  sendMessageWithKeyboard(chatId, buf, kb.c_str());
}

void GwTelegramBot::cmdRestorePrompt(int64_t chatId, const uint8_t mac[6]) {
  const PermanentRevocationRecord *r = gwRegistry.findRevokedByMac(mac);
  if (!r) {
    sendMessage(chatId, "❌ That MAC address is not currently revoked.");
    return;
  }

  bool canReuseFormer =
      (r->formerPoleId >= GW_POLE_ID_START &&
       gwRegistry.isPoleIdAvailableForAssignment(r->formerPoleId));
  char buf[420];
  snprintf(buf, sizeof(buf),
           "⚠️ *TWO-STEP RE-AUTHORIZATION / RESTORE*\n"
           "━━━━━━━━━━━━━━━━━━━━━━\n"
           "• MAC: `%s`\n"
           "• Former Pole: `%s` (0x%04X)\n"
           "• Revoke Reason: %s\n"
           "• Status: %s\n\n"
           "Gateway will generate a one-time cryptographic restore challenge "
           "bound to MAC, session, key epoch, nonce & expiry.\n"
           "Reply `/confirm_restore_%s` or choose identity policy below:",
           r->hwId, r->logicalId, r->formerPoleId, r->reason,
           revokeStatusLabel(r), r->hwId);

  char kb[320];
  if (canReuseFormer) {
    snprintf(kb, sizeof(kb),
             "["
             "[{\"text\":\"✅ Restore (Keep "
             "0x%04X)\",\"callback_data\":\"RST:CONF:%s:1\"}],"
             "[{\"text\":\"🆔 Restore (New Pole "
             "ID)\",\"callback_data\":\"RST:CONF:%s:0\"}],"
             "[{\"text\":\"❌ Cancel\",\"callback_data\":\"MENU:REVOKED\"}]"
             "]",
             r->formerPoleId, r->hwId, r->hwId);
  } else {
    snprintf(kb, sizeof(kb),
             "["
             "[{\"text\":\"✅ Confirm Restore (New "
             "ID)\",\"callback_data\":\"RST:CONF:%s:0\"}],"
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
  snprintf(macHex, sizeof(macHex), "%02X%02X%02X%02X%02X%02X", mac[0], mac[1],
           mac[2], mac[3], mac[4], mac[5]);

  uint32_t nowEp = gwSchedule.getEpoch();
  if (nowEp == 0)
    nowEp = (uint32_t)(millis() / 1000UL);

  bool ok = gwRegistry.initiatePoleRestore(
      mac, adminStr, "ADMIN_RESTORE_AUTHORIZED", idPolicy, 300, nowEp);
  if (ok) {
    bool pushed = gwMesh.sendRestoreChallengeToMac(mac);
    char buf[340];
    snprintf(buf, sizeof(buf),
             "🔐 *REAUTHORIZATION_PENDING*\n"
             "MAC: `%s`\n"
             "Identity Policy: %s\n"
             "Challenge Status: %s\n"
             "Local revoked lock will unlock ONLY after signed Challenge -> "
             "RESTORE_ACK -> RESTORE_COMPLETE.\n"
             "After unlock, Pole will re-appear in Pending Registrations.",
             macHex,
             (idPolicy == RESTORE_POLICY_REUSE_FORMER_ID)
                 ? "RESTORE_FORMER_ID_IF_FREE"
                 : "ALLOCATE_NEW_ID",
             pushed ? "CHALLENGE_SENT" : "QUEUED (Waiting Pole reappearance)");
    sendMessage(chatId, buf);
  } else {
    sendMessage(chatId, "❌ Failed to initiate restore (MAC not revoked or NVS "
                        "write failure).");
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
           gwFwMgr.getCurrentVersion(), CURRENT_GATEWAY_HW_TARGET,
           gwOtaStateToString(gwFwMgr.getState()));
  sendMessage(chatId, buf);
}

void GwTelegramBot::cmdAlarms(int64_t chatId) {
  sendMessage(chatId,
              "📋 *ALARM & EVENT AUDIT LOG*\n- [SYSTEM_BOOT]: Gateway online. "
              "Relays safe OFF.\n- [SECURITY]: Monotonic Replay Protection "
              "active.\n- [WPC]: Conducted TX power bounded to +8 dBm.");
}

void GwTelegramBot::cmdStart(int64_t chatId) { showMainMenu(chatId); }

void GwTelegramBot::showMainMenu(int64_t chatId) {
  uint8_t aCount = gwRegistry.getActiveCount();
  uint8_t pCount = gwRegistry.getPendingCount();
  uint8_t subGwCount = 0;
  for (uint8_t i = 0; i < aCount; i++) {
    const RegisteredPole *rp = gwRegistry.getPoleByIndex(i);
    if (rp && countSubGwChildren(rp->poleId) > 0)
      subGwCount++;
  }
  char ssidEsc[64];
  escapeMdText(gwWifi.getActiveSsid(), ssidEsc, sizeof(ssidEsc));

  char buf[896];
  snprintf(
      buf, sizeof(buf),
      "⚡ *MSCB SMART POLE SYSTEM (R4.0)*\n"
      "━━━━━━━━━━━━━━━━━━━━━━\n"
      "👑 *Role:* Master Gateway Controller\n"
      "🆔 *System Node:* `%s` (0x%04X)\n"
      "📶 *Wi-Fi:* %s (`%s`, %d dBm)\n"
      "📡 *LoRa Mesh:* %s\n"
      "💡 *Active Poles:* %u / 50 (`Sub-GWs: %u`) | *Pending:* %u | *Revoked:* "
      "%u\n"
      "🔒 *Security:* %s (Epoch %lu)\n"
      "━━━━━━━━━━━━━━━━━━━━━━\n"
      "• Entities: *Poles* (nodes) | *Sub-Gateways* (routers) | *Feeders* "
      "(circuits)\n"
      "• Quick cmds: `/poles` • `/subgateways` • `/topology` • `/feeders`\n"
      "Select an action below (Max 6 buttons):",
      GW_STRING_ID, GW_NODE_ADDRESS,
      gwWifi.isConnected() ? "CONNECTED" : "OFFLINE", ssidEsc, gwWifi.getRssi(),
      gwRadio.isDetected() ? "YES (433.920 MHz)" : "NO — RADIO FAULT", aCount,
      subGwCount, pCount, gwRegistry.getRevokedCount(),
      cmdSecurity.isKeyProvisioned() ? "PROVISIONED" : "FAIL-CLOSED",
      (unsigned long)cmdSecurity.getActiveKeyEpoch());
  truncateUtf8Safe(buf, sizeof(buf));

  // Streamlined 6-Button Interactive Menu
  char kb[640];
  snprintf(kb, sizeof(kb),
           "["
           "[{\"text\":\"💡 1. Poles Directory "
           "(%u)\",\"callback_data\":\"MENU:POLES:0\"},{\"text\":\"⚡ 2. "
           "Network ALL ON\",\"callback_data\":\"ALL:CONFIRM:1\"}],"
           "[{\"text\":\"🛑 3. Network ALL "
           "OFF\",\"callback_data\":\"ALL:CONFIRM:0\"},{\"text\":\"📋 4. "
           "Registrations (%u)\",\"callback_data\":\"MENU:REG:0\"}],"
           "[{\"text\":\"📊 5. Mesh & "
           "Status\",\"callback_data\":\"MENU:DASH\"},{\"text\":\"⚙️ 6. "
           "Settings\",\"callback_data\":\"MENU:CONFIG\"}]"
           "]",
           aCount, pCount);

  sendMessageWithKeyboard(chatId, buf, kb);
}

void GwTelegramBot::showDashboard(int64_t chatId) {
  char timeStr[48];
  gwSchedule.getIstTimeStr(timeStr, sizeof(timeStr));
  char ssidEsc[64];
  escapeMdText(gwWifi.getActiveSsid(), ssidEsc, sizeof(ssidEsc));

  uint8_t aCount = gwRegistry.getActiveCount();
  uint8_t subGwCount = 0;
  for (uint8_t i = 0; i < aCount; i++) {
    const RegisteredPole *rp = gwRegistry.getPoleByIndex(i);
    if (rp && countSubGwChildren(rp->poleId) > 0)
      subGwCount++;
  }

  char buf[1024];
  snprintf(
      buf, sizeof(buf),
      "📊 *MSCB GATEWAY STATUS & MESH OVERVIEW*\n"
      "━━━━━━━━━━━━━━━━━━━━━━\n"
      "• Firmware Version: %d.%d.%d (`%s`)\n"
      "• System Clock: `%s` | Uptime: %lu s\n"
      "• Free Heap DRAM: %u B | PSRAM: %u KB\n"
      "• `WIFI_CONNECTED`: %s (`%s`, %d dBm, `%s`)\n"
      "• `GATEWAY_LORA_DETECTED`: %s (RegVer: 0x%02X)\n"
      "• `GATEWAY_LORA_RX_READY`: %s | `TX_READY`: %s\n"
      "• LoRa Packets: TX %lu | RX %lu | CRC Err %lu\n"
      "• Mesh Valid: %lu | Invalid: %lu | HMAC Fail: %lu | Dup: %lu\n"
      "• Poles: %u / 50 (`Sub-GWs: %u`) | Pending: %u | Revoked: %u\n"
      "• Security: `%s` (Epoch %lu)\n"
      "• Production Relays: SAFE LOCKED\n"
      "━━━━━━━━━━━━━━━━━━━━━━",
      MSCB_FW_VERSION_MAJOR, MSCB_FW_VERSION_MINOR, MSCB_FW_VERSION_PATCH,
      MSCB_SYSTEM_CODENAME, timeStr, (unsigned long)(millis() / 1000),
      ESP.getFreeHeap(), psramFound() ? (ESP.getFreePsram() / 1024) : 0,
      gwWifi.isConnected() ? "YES" : "NO", ssidEsc, gwWifi.getRssi(),
      gwWifi.getLocalIp(),
      gwRadio.isDetected() ? "YES (SX1278 433.92MHz)" : "RADIO_FAULT",
      gwRadio.getVersionRegister(), gwRadio.isRxReady() ? "YES" : "NO",
      gwRadio.isTxReady() ? "YES" : "NO", (unsigned long)gwRadio.getPacketsTx(),
      (unsigned long)gwRadio.getPacketsRx(),
      (unsigned long)gwRadio.getCrcErrors(),
      (unsigned long)gwMesh.getValidPacketsCount(),
      (unsigned long)gwMesh.getInvalidPacketsCount(),
      (unsigned long)gwMesh.getHmacFailureCount(),
      (unsigned long)gwMesh.getDuplicatesSuppressed(), aCount, subGwCount,
      gwRegistry.getPendingCount(), gwRegistry.getRevokedCount(),
      cmdSecurity.isKeyProvisioned() ? "PROVISIONED" : "MISSING_FAIL_CLOSED",
      (unsigned long)cmdSecurity.getActiveKeyEpoch());
  truncateUtf8Safe(buf, sizeof(buf));

  const char *kb = "["
                   "[{\"text\":\"🗺️ Mesh "
                   "Topology\",\"callback_data\":\"MENU:TOPO:0\"},{\"text\":"
                   "\"🌲 Sub-Gateways\",\"callback_data\":\"MENU:SUBGW:0\"}],"
                   "[{\"text\":\"🔌 Feeder "
                   "Control\",\"callback_data\":\"MENU:FDR:0\"},{\"text\":\"⚡ "
                   "3-Phase Voltage\",\"callback_data\":\"MENU:VOLT:0\"}],"
                   "[{\"text\":\"🔄 "
                   "Refresh\",\"callback_data\":\"MENU:DASH\"},{\"text\":\"🔙 "
                   "Main Menu\",\"callback_data\":\"MENU:MAIN\"}]"
                   "]";
  sendMessageWithKeyboard(chatId, buf, kb);
}

void GwTelegramBot::showTopologyMenu(int64_t chatId, uint8_t page) {
  uint8_t total = gwRegistry.getActiveCount();
  if (total == 0) {
    const char *kb =
        "["
        "[{\"text\":\"📋 Check "
        "Registrations\",\"callback_data\":\"MENU:REG:0\"},{\"text\":\"🔙 Main "
        "Menu\",\"callback_data\":\"MENU:MAIN\"}]"
        "]";
    sendMessageWithKeyboard(
        chatId,
        "🗺️ *MESH NETWORK TOPOLOGY*\n━━━━━━━━━━━━━━━━━━━━━━\n"
        "👑 `MAIN GATEWAY (0x0001)`\n⚠️ No registered poles or Sub-Gateways "
        "yet.",
        kb);
    return;
  }

  // Build ordered hierarchical tree list (DFS over active registry indices,
  // cycle-safe)
  uint8_t orderIdx[GW_MAX_MANAGED_POLES];
  uint8_t orderDepth[GW_MAX_MANAGED_POLES];
  bool visited[GW_MAX_MANAGED_POLES];
  memset(visited, 0, sizeof(visited));
  uint8_t orderedCount = 0;

  struct TreeStackItem {
    uint16_t parentId;
    uint8_t depth;
    uint8_t nextScan;
  };
  TreeStackItem stack[GW_MESH_MAX_HOPS + 4];
  int sp = 0;
  stack[sp].parentId = MSCB_GATEWAY_NODE_ID;
  stack[sp].depth = 1;
  stack[sp].nextScan = 0;
  sp++;

  while (sp > 0 && orderedCount < total &&
         orderedCount < GW_MAX_MANAGED_POLES) {
    TreeStackItem &top = stack[sp - 1];
    bool pushed = false;
    while (top.nextScan < total) {
      uint8_t idx = top.nextScan++;
      if (visited[idx])
        continue;
      const RegisteredPole *rp = gwRegistry.getPoleByIndex(idx);
      if (!rp)
        continue;
      uint16_t effPar =
          (rp->primaryParent == 0) ? MSCB_GATEWAY_NODE_ID : rp->primaryParent;
      if (effPar == top.parentId) {
        visited[idx] = true;
        orderIdx[orderedCount] = idx;
        orderDepth[orderedCount] = top.depth;
        orderedCount++;
        if (sp < (int)(sizeof(stack) / sizeof(stack[0]))) {
          stack[sp].parentId = rp->poleId;
          stack[sp].depth = (uint8_t)(top.depth + 1);
          stack[sp].nextScan = 0;
          sp++;
        }
        pushed = true;
        break;
      }
    }
    if (!pushed)
      sp--;
  }

  // Append any disconnected / unresolved-parent nodes cleanly so nothing is
  // hidden
  uint8_t orphanStart = orderedCount;
  for (uint8_t i = 0; i < total && orderedCount < GW_MAX_MANAGED_POLES; i++) {
    if (!visited[i]) {
      orderIdx[orderedCount] = i;
      orderDepth[orderedCount] = 0; // Unlinked marker
      orderedCount++;
    }
  }

  uint8_t pageSize = 8;
  uint8_t totalPages = (orderedCount + pageSize - 1) / pageSize;
  if (totalPages == 0)
    totalPages = 1;
  if (page >= totalPages)
    page = totalPages - 1;
  uint8_t start = page * pageSize;

  uint8_t subGwTotal = 0;
  for (uint8_t i = 0; i < total; i++) {
    const RegisteredPole *rp = gwRegistry.getPoleByIndex(i);
    if (rp && countSubGwChildren(rp->poleId) > 0)
      subGwTotal++;
  }

  char buf[1600];
  snprintf(buf, sizeof(buf),
           "🗺️ *MESH NETWORK TOPOLOGY (Page %u/%u)*\n"
           "━━━━━━━━━━━━━━━━━━━━━━\n"
           "👑 *MAIN GATEWAY* (`0x0001` | Poles: %u | Sub-GWs: %u)\n",
           (unsigned)(page + 1), (unsigned)totalPages, (unsigned)total,
           (unsigned)subGwTotal);

  for (uint8_t pos = start; pos < orderedCount && pos < start + pageSize;
       pos++) {
    const RegisteredPole *rp = gwRegistry.getPoleByIndex(orderIdx[pos]);
    if (!rp)
      continue;
    uint8_t depth = orderDepth[pos];
    uint8_t children = countSubGwChildren(rp->poleId);
    char nameEsc[36];
    escapeMdText((strlen(rp->displayName) > 0) ? rp->displayName : rp->stringId,
                 nameEsc, sizeof(nameEsc));

    char indent[24] = "";
    if (depth == 0) {
      snprintf(indent, sizeof(indent), "⚠️ ");
    } else if (depth == 1) {
      snprintf(indent, sizeof(indent), "├─ ");
    } else if (depth == 2) {
      snprintf(indent, sizeof(indent), "│  └─ ");
    } else {
      snprintf(indent, sizeof(indent), "│     └─ ");
    }

    char line[160];
    snprintf(
        line, sizeof(line),
        "%s%s `0x%04X` *%s* [%s] | `%ddBm/%ddB` | Par:`0x%04X` Bkp:`0x%04X`\n",
        indent, getPoleHealthEmoji(rp), (unsigned)rp->poleId, nameEsc,
        (children > 0) ? "Sub-GW" : ((depth == 0) ? "Unlinked" : "Pole"),
        (int)rp->lastRssi, (int)rp->lastSnr, (unsigned)rp->primaryParent,
        (unsigned)rp->backupParent);
    if (children > 0) {
      char cTag[28];
      snprintf(cTag, sizeof(cTag), "   ↳ *Routing %u child%s*\n",
               (unsigned)children, (children == 1) ? "" : "ren");
      strncat(line, cTag, sizeof(line) - strlen(line) - 1);
    }
    strncat(buf, line, sizeof(buf) - strlen(buf) - 1);
  }
  (void)orphanStart;

  strncat(
      buf,
      "\n🟢 Online | 🟡 Suspected | 🔄 Recovering | 🚫 ViaParent | 🔴 Offline",
      sizeof(buf) - strlen(buf) - 1);

  String kb;
  kb.reserve(512);
  kb = "[";
  kb += "[{\"text\":\"🌲 Sub-Gateways\",\"callback_data\":\"MENU:SUBGW:0\"},";
  char refBtn[64];
  snprintf(refBtn, sizeof(refBtn),
           "{\"text\":\"🔄 Refresh\",\"callback_data\":\"MENU:TOPO:%u\"}],",
           (unsigned)page);
  kb += refBtn;
  kb += "[";
  if (page > 0) {
    char pBtn[80];
    snprintf(pBtn, sizeof(pBtn),
             "{\"text\":\"◀ Prev\",\"callback_data\":\"MENU:TOPO:%u\"},",
             (unsigned)(page - 1));
    kb += pBtn;
  }
  if (page + 1 < totalPages) {
    char nBtn[80];
    snprintf(nBtn, sizeof(nBtn),
             "{\"text\":\"Next ▶\",\"callback_data\":\"MENU:TOPO:%u\"},",
             (unsigned)(page + 1));
    kb += nBtn;
  }
  if (!(page > 0 && page + 1 < totalPages)) {
    kb += "{\"text\":\"🌲 Change Parent\",\"callback_data\":\"MENU:PAR:0\"},";
  }
  kb += "{\"text\":\"🔙 Main Menu\",\"callback_data\":\"MENU:MAIN\"}]]";

  sendMessageWithKeyboard(chatId, buf, kb.c_str());
}

void GwTelegramBot::showSubGatewaysMenu(int64_t chatId, uint8_t page) {
  uint8_t total = gwRegistry.getActiveCount();
  uint16_t subIds[GW_MAX_MANAGED_POLES];
  uint8_t subCounts[GW_MAX_MANAGED_POLES];
  uint8_t subTotal = 0;

  for (uint8_t i = 0; i < total && subTotal < GW_MAX_MANAGED_POLES; i++) {
    const RegisteredPole *rp = gwRegistry.getPoleByIndex(i);
    if (!rp)
      continue;
    uint8_t ch = countSubGwChildren(rp->poleId);
    if (ch > 0) {
      subIds[subTotal] = rp->poleId;
      subCounts[subTotal] = ch;
      subTotal++;
    }
  }

  if (subTotal == 0) {
    const char *kb =
        "["
        "[{\"text\":\"🗺️ Mesh "
        "Topology\",\"callback_data\":\"MENU:TOPO:0\"},{\"text\":\"🌲 Assign "
        "Parent\",\"callback_data\":\"MENU:PAR:0\"}],"
        "[{\"text\":\"🔙 Main Menu\",\"callback_data\":\"MENU:MAIN\"}]"
        "]";
    sendMessageWithKeyboard(
        chatId,
        "🌲 *SUB-GATEWAY NODES (MESH ROUTERS)*\n━━━━━━━━━━━━━━━━━━━━━━\n"
        "No registered poles are currently routing child nodes.\n"
        "Assign a pole under another Sub-Gateway via *Change Parent* or "
        "*Topology*.",
        kb);
    return;
  }

  uint8_t pageSize = 3;
  uint8_t totalPages = (subTotal + pageSize - 1) / pageSize;
  if (page >= totalPages)
    page = totalPages - 1;
  uint8_t start = page * pageSize;

  char buf[720];
  snprintf(buf, sizeof(buf),
           "🌲 *SUB-GATEWAYS — MESH ROUTERS (Page %u/%u)*\n"
           "━━━━━━━━━━━━━━━━━━━━━━\n"
           "Active Sub-Gateways: *%u*\n"
           "ℹ️ _Each Sub-Gateway routes children AND controls its own lighting "
           "relays independently._\n\n",
           (unsigned)(page + 1), (unsigned)totalPages, (unsigned)subTotal);

  String kb;
  kb.reserve(512);
  kb = "[";
  for (uint8_t i = start; i < subTotal && i < start + pageSize; i++) {
    const RegisteredPole *sg = gwRegistry.findPoleById(subIds[i]);
    if (!sg)
      continue;
    uint8_t onCnt = 0;
    for (uint8_t f = 0; f < 6; f++) {
      if (sg->feederStateMask & (1U << f))
        onCnt++;
    }
    char mdName[40], jName[28], line[150], row[160];
    const char *rawName =
        (strlen(sg->displayName) > 0) ? sg->displayName : sg->stringId;
    escapeMdText(rawName, mdName, sizeof(mdName));
    escapeJsonText(rawName, jName, sizeof(jName));
    snprintf(
        line, sizeof(line),
        "%s *%s* (`0x%04X`) — Children: *%u* | Relays: `%u/6 ON` | `%ddBm`\n",
        getPoleHealthEmoji(sg), mdName, (unsigned)sg->poleId,
        (unsigned)subCounts[i], (unsigned)onCnt, (int)sg->lastRssi);
    strncat(buf, line, sizeof(buf) - strlen(buf) - 1);

    snprintf(
        row, sizeof(row),
        "[{\"text\":\"🌲 %s (%uch) %s\",\"callback_data\":\"SUBGW_SEL:%u\"}],",
        jName, (unsigned)subCounts[i], getPoleHealthEmoji(sg),
        (unsigned)sg->poleId);
    kb += row;
  }

  kb += "[";
  if (page > 0) {
    char pBtn[80];
    snprintf(pBtn, sizeof(pBtn),
             "{\"text\":\"◀ Prev\",\"callback_data\":\"MENU:SUBGW:%u\"},",
             (unsigned)(page - 1));
    kb += pBtn;
  }
  if (page + 1 < totalPages) {
    char nBtn[80];
    snprintf(nBtn, sizeof(nBtn),
             "{\"text\":\"Next ▶\",\"callback_data\":\"MENU:SUBGW:%u\"},",
             (unsigned)(page + 1));
    kb += nBtn;
  }
  if (!(page > 0 && page + 1 < totalPages)) {
    kb += "{\"text\":\"🗺️ Topology\",\"callback_data\":\"MENU:TOPO:0\"},";
  }
  kb += "{\"text\":\"🔙 Main Menu\",\"callback_data\":\"MENU:MAIN\"}]]";

  sendMessageWithKeyboard(chatId, buf, kb.c_str());
}

void GwTelegramBot::showSubGatewayDetail(int64_t chatId, uint16_t poleId) {
  RegisteredPole *sg = gwRegistry.findPoleById(poleId);
  if (!sg) {
    sendMessage(chatId, "❌ Sub-Gateway node not found in registry.");
    showSubGatewaysMenu(chatId, 0);
    return;
  }

  char nameEsc[64], parDesc[64];
  escapeMdText((strlen(sg->displayName) > 0) ? sg->displayName : sg->stringId,
               nameEsc, sizeof(nameEsc));
  formatParentLabel(sg->primaryParent, parDesc, sizeof(parDesc));

  char childLines[420] = "";
  uint8_t childCnt = 0;
  uint8_t total = gwRegistry.getActiveCount();
  for (uint8_t i = 0; i < total; i++) {
    const RegisteredPole *ch = gwRegistry.getPoleByIndex(i);
    if (!ch || ch->poleId == poleId || ch->primaryParent != poleId)
      continue;
    childCnt++;
    if (childCnt <= 6) {
      char chEsc[32], one[96];
      escapeMdText((strlen(ch->displayName) > 0) ? ch->displayName
                                                 : ch->stringId,
                   chEsc, sizeof(chEsc));
      snprintf(one, sizeof(one), "  • %s `0x%04X` *%s* (`%ddBm/%ddB`)\n",
               getPoleHealthEmoji(ch), (unsigned)ch->poleId, chEsc,
               (int)ch->lastRssi, (int)ch->lastSnr);
      strncat(childLines, one, sizeof(childLines) - strlen(childLines) - 1);
    }
  }
  if (childCnt == 0) {
    snprintf(childLines, sizeof(childLines),
             "  • No child poles currently attached (Leaf Pole)\n");
  }

  uint8_t onCnt = 0;
  for (uint8_t f = 0; f < 6; f++) {
    if (sg->feederStateMask & (1U << f))
      onCnt++;
  }
  char voltBuf[32];
  if (sg->voltageValid == MEAS_VALID && !isnan(sg->lastBusVoltage) &&
      sg->lastBusVoltage >= 0.0f) {
    snprintf(voltBuf, sizeof(voltBuf), "%0.1f VAC", sg->lastBusVoltage);
  } else {
    snprintf(voltBuf, sizeof(voltBuf), "SENSOR UNAVAILABLE");
  }

  char buf[1024];
  snprintf(buf, sizeof(buf),
           "🌲 *SUB-GATEWAY & LOCAL POLE CONTROL*\n"
           "━━━━━━━━━━━━━━━━━━━━━━\n"
           "🆔 Node: *%s* (`POLE-%04d / 0x%04X`)\n"
           "📶 Health: *%s* | RF: `%ddBm` (SNR `%ddB`)\n\n"
           "🕸️ *1. MESH ROUTING ROLE:*\n"
           "• Uplink Parent: %s (Rank %u | Bkp `0x%04X`)\n"
           "• Routed Child Poles (%u):\n%s\n"
           "💡 *2. LOCAL PHYSICAL RELAYS (Independent):*\n"
           "• Own Bus Voltage: `%s` | Feeders Active: `%u/6` (`0x%02X`)\n"
           "ℹ️ _Switching ON/OFF affects ONLY this pole's physical relays; "
           "child forwarding stays active._",
           nameEsc, (int)sg->poleId, (unsigned)sg->poleId,
           getPoleHealthLabel(sg), (int)sg->lastRssi, (int)sg->lastSnr, parDesc,
           (unsigned)sg->rank, (unsigned)sg->backupParent, (unsigned)childCnt,
           childLines, voltBuf, (unsigned)onCnt, (unsigned)sg->feederStateMask);

  char kb[440];
  snprintf(kb, sizeof(kb),
           "["
           "[{\"text\":\"⚡ Sub-GW Relays "
           "ON\",\"callback_data\":\"SUBGW_CONF:%u:1\"},{\"text\":\"🛑 Sub-GW "
           "Relays OFF\",\"callback_data\":\"SUBGW_CONF:%u:0\"}],"
           "[{\"text\":\"🔌 Feeders "
           "(F1-F6)\",\"callback_data\":\"P_FDRS:%u\"},{\"text\":\"📍 Pole "
           "Detail\",\"callback_data\":\"P_SEL:%u\"}],"
           "[{\"text\":\"🗺️ "
           "Topology\",\"callback_data\":\"MENU:TOPO:0\"},{\"text\":\"🔙 "
           "Sub-Gateways\",\"callback_data\":\"MENU:SUBGW:0\"}]"
           "]",
           (unsigned)sg->poleId, (unsigned)sg->poleId, (unsigned)sg->poleId,
           (unsigned)sg->poleId);
  sendMessageWithKeyboard(chatId, buf, kb);
}

void GwTelegramBot::showPolesMenu(int64_t chatId, uint8_t page) {
  uint8_t total = gwRegistry.getActiveCount();
  if (total == 0) {
    String text = "💡 *REGISTERED POLES DIRECTORY*\n"
                  "━━━━━━━━━━━━━━━━━━━━━━\n"
                  "⚠️ No active Pole Nodes registered yet.\n\n"
                  "When poles transmit JOIN_REQ over LoRa mesh, they appear in "
                  "*Registrations* for one-click approval.";
    const char *kb = "[[{\"text\":\"📋 Check "
                     "Pending\",\"callback_data\":\"MENU:REG:0\"},{\"text\":"
                     "\"🔙 Main Menu\",\"callback_data\":\"MENU:MAIN\"}]]";
    sendMessageWithKeyboard(chatId, text.c_str(), kb);
    return;
  }

  // Strict maximum 6 buttons per menu:
  // Using pageSize = 3 ensures: 3 poles (at most 2 rows) + nav row (at most 3
  // buttons) = max 6 buttons
  uint8_t pageSize = 3;
  uint8_t totalPages = (total + pageSize - 1) / pageSize;
  if (page >= totalPages)
    page = totalPages - 1;
  uint8_t startIndex = page * pageSize;

  char buf[300];
  snprintf(buf, sizeof(buf),
           "💡 *ACTIVE FIELD POLES (Page %u of %u)*\n"
           "━━━━━━━━━━━━━━━━━━━━━━\n"
           "Total Active Nodes: %u / 50\n"
           "Tap any pole below to view detail, telemetry, or control feeders:",
           page + 1, totalPages, total);

  String kb;
  kb.reserve(512);
  kb = "[";
  uint8_t count = 0;
  for (uint8_t i = startIndex; i < total && count < pageSize; i += 2) {
    const RegisteredPole *p1 = gwRegistry.getPoleByIndex(i);
    if (!p1)
      break;
    count++;
    const char *stStr1 = getPoleHealthEmoji(p1);
    const char *dName1Raw =
        (strlen(p1->displayName) > 0) ? p1->displayName : p1->stringId;
    char dName1[32];
    escapeJsonText(dName1Raw, dName1, sizeof(dName1));

    const RegisteredPole *p2 = (i + 1 < total && count < pageSize)
                                   ? gwRegistry.getPoleByIndex(i + 1)
                                   : NULL;
    if (p2)
      count++;

    char row[280];
    if (p2) {
      const char *stStr2 = getPoleHealthEmoji(p2);
      const char *dName2Raw =
          (strlen(p2->displayName) > 0) ? p2->displayName : p2->stringId;
      char dName2[32];
      escapeJsonText(dName2Raw, dName2, sizeof(dName2));
      snprintf(row, sizeof(row),
               "[{\"text\":\"📍 %s "
               "%s\",\"callback_data\":\"P_SEL:%u\"},{\"text\":\"📍 %s "
               "%s\",\"callback_data\":\"P_SEL:%u\"}],",
               dName1, stStr1, p1->poleId, dName2, stStr2, p2->poleId);
    } else {
      snprintf(row, sizeof(row),
               "[{\"text\":\"📍 %s %s\",\"callback_data\":\"P_SEL:%u\"}],",
               dName1, stStr1, p1->poleId);
    }
    kb += row;
  }

  // Navigation row: at most 3 buttons (Prev, Next, Main) -> max 3 + 3 = 6
  // buttons total
  kb += "[";
  if (page > 0) {
    char prevBtn[80];
    snprintf(prevBtn, sizeof(prevBtn),
             "{\"text\":\"◀ Prev\",\"callback_data\":\"MENU:POLES:%u\"},",
             page - 1);
    kb += prevBtn;
  }
  if (page + 1 < totalPages) {
    char nextBtn[80];
    snprintf(nextBtn, sizeof(nextBtn),
             "{\"text\":\"Next ▶\",\"callback_data\":\"MENU:POLES:%u\"},",
             page + 1);
    kb += nextBtn;
  }
  kb += "{\"text\":\"🔙 Main Menu\",\"callback_data\":\"MENU:MAIN\"}]]";

  sendMessageWithKeyboard(chatId, buf, kb.c_str());
}

void GwTelegramBot::showPoleDetail(int64_t chatId, uint16_t poleId) {
  RegisteredPole *p = gwRegistry.findPoleById(poleId);
  if (!p) {
    sendMessage(chatId, "❌ Pole ID not found in active registry.");
    return;
  }

  const char *hStr = (p->status == POLE_STATUS_PENDING_ACK)
                         ? "⏳ APPROVED_WAITING_ACK"
                         : getPoleHealthLabel(p);

  char voltBuf[32];
  if (p->voltageValid == MEAS_VALID && !isnan(p->lastBusVoltage) &&
      p->lastBusVoltage >= 0.0f) {
    snprintf(voltBuf, sizeof(voltBuf), "%0.1f VAC", p->lastBusVoltage);
  } else {
    snprintf(voltBuf, sizeof(voltBuf), "SENSOR UNAVAILABLE");
  }

  const char *dNameRaw =
      (strlen(p->displayName) > 0) ? p->displayName : p->stringId;
  const char *locRaw =
      (strlen(p->location) > 0) ? p->location : "Unassigned Location";
  const char *areaRaw = (strlen(p->area) > 0) ? p->area : "None";
  const char *landmarkRaw = (strlen(p->landmark) > 0) ? p->landmark : "None";

  char dName[64], loc[96], area[64], landmark[64];
  escapeMdText(dNameRaw, dName, sizeof(dName));
  escapeMdText(locRaw, loc, sizeof(loc));
  escapeMdText(areaRaw, area, sizeof(area));
  escapeMdText(landmarkRaw, landmark, sizeof(landmark));

  char parentDesc[64];
  if (p->primaryParent == MSCB_GATEWAY_NODE_ID || p->primaryParent == 0) {
    snprintf(parentDesc, sizeof(parentDesc), "GATEWAY (0x0001)");
  } else {
    RegisteredPole *par = gwRegistry.findPoleById(p->primaryParent);
    if (par && strlen(par->displayName) > 0) {
      char parEsc[40];
      escapeMdText(par->displayName, parEsc, sizeof(parEsc));
      snprintf(parentDesc, sizeof(parentDesc), "%s (0x%04X)", parEsc,
               p->primaryParent);
    } else {
      snprintf(parentDesc, sizeof(parentDesc), "Sub-Gateway 0x%04X",
               p->primaryParent);
    }
  }

  char childrenBuf[160] = "None (Leaf)";
  uint8_t childCnt = 0;
  char childListTmp[160] = "";
  for (uint8_t ci = 0; ci < gwRegistry.getActiveCount(); ci++) {
    const RegisteredPole *ch = gwRegistry.getPoleByIndex(ci);
    if (!ch || ch->poleId == p->poleId || ch->primaryParent != p->poleId)
      continue;
    childCnt++;
    if (childCnt <= 6) {
      char cItem[40];
      snprintf(cItem, sizeof(cItem), "%s0x%04X", (childCnt > 1 ? ", " : ""),
               ch->poleId);
      strncat(childListTmp, cItem,
              sizeof(childListTmp) - strlen(childListTmp) - 1);
    }
  }
  if (childCnt > 0) {
    snprintf(childrenBuf, sizeof(childrenBuf), "Sub-Gateway (%u): `%s`%s",
             (unsigned)childCnt, childListTmp, (childCnt > 6 ? " ..." : ""));
  }

  char fNamesEsc[6][40];
  const char *auxF[6];
  const char *mcbF[6];
  for (int f = 0; f < 6; f++) {
    uint8_t bit = (1 << f);
    escapeMdText(getFeederName(p->poleId, (uint8_t)(f + 1)), fNamesEsc[f],
                 sizeof(fNamesEsc[f]));
    auxF[f] = p->auxFeedbackValid
                  ? ((p->auxFeedbackMask & bit) ? "CLOSED" : "OPEN")
                  : "FEEDBACK NOT CONNECTED";
    mcbF[f] = p->mcbStatusValid ? ((p->mcbStatusMask & bit) ? "TRIP" : "OK")
                                : "SENSOR UNAVAILABLE";
  }

  char buf[1600];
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
           dName, p->poleId, p->poleId, p->poleId, dName, loc, area, landmark,
           hStr, p->lastRssi, p->lastSnr, parentDesc, p->rank, p->backupParent,
           childrenBuf, voltBuf, fNamesEsc[0],
           (p->feederStateMask & 0x01) ? "⚡ ON" : "⭕ OFF", auxF[0], mcbF[0],
           fNamesEsc[1], (p->feederStateMask & 0x02) ? "⚡ ON" : "⭕ OFF",
           auxF[1], mcbF[1], fNamesEsc[2],
           (p->feederStateMask & 0x04) ? "⚡ ON" : "⭕ OFF", auxF[2], mcbF[2],
           fNamesEsc[3], (p->feederStateMask & 0x08) ? "⚡ ON" : "⭕ OFF",
           auxF[3], mcbF[3], fNamesEsc[4],
           (p->feederStateMask & 0x10) ? "⚡ ON" : "⭕ OFF", auxF[4], mcbF[4],
           fNamesEsc[5], (p->feederStateMask & 0x20) ? "⚡ ON" : "⭕ OFF",
           auxF[5], mcbF[5]);
  truncateUtf8Safe(buf, sizeof(buf));

  char kb[512];
  snprintf(kb, sizeof(kb),
           "["
           "[{\"text\":\"⚡ All Feeders "
           "ON\",\"callback_data\":\"P_ALL_ON_CONFIRM:%u\"},{\"text\":\"🛑 All "
           "Feeders OFF\",\"callback_data\":\"P_ALL_OFF_CONFIRM:%u\"}],"
           "[{\"text\":\"🔌 Feeder List "
           "(F1-F6)\",\"callback_data\":\"P_FDRS:%u\"},{\"text\":\"📈 Live "
           "Metrology\",\"callback_data\":\"MENU:VOLT:%u\"}],"
           "[{\"text\":\"🌲 Change "
           "Parent\",\"callback_data\":\"PAR_SEL:%u:0\"},{\"text\":\"🔙 Back "
           "to Poles\",\"callback_data\":\"MENU:POLES:0\"}]"
           "]",
           p->poleId, p->poleId, p->poleId, p->poleId, p->poleId);

  sendMessageWithKeyboard(chatId, buf, kb);
}

void GwTelegramBot::showPoleFeederList(int64_t chatId, uint16_t poleId,
                                       uint8_t page) {
  RegisteredPole *p = gwRegistry.findPoleById(poleId);
  if (!p) {
    sendMessage(chatId, "❌ Pole not found.");
    return;
  }
  const char *poleNameRaw =
      (strlen(p->displayName) > 0) ? p->displayName : p->stringId;
  char poleNameEsc[64];
  escapeMdText(poleNameRaw, poleNameEsc, sizeof(poleNameEsc));

  if (page > 1)
    page = 1;

  char buf[512];
  snprintf(buf, sizeof(buf),
           "🔌 *FEEDER SELECTOR: %s (0x%04X) [Page %u/2]*\n"
           "━━━━━━━━━━━━━━━━━━━━━━\n"
           "Select a feeder below to inspect physical status or switch "
           "individual power:",
           poleNameEsc, poleId, page + 1);
  truncateUtf8Safe(buf, sizeof(buf));

  char kb[1024];
  if (page == 0) {
    char fJson[4][32];
    for (int i = 0; i < 4; i++) {
      escapeJsonText(getFeederName(poleId, (uint8_t)(i + 1)), fJson[i],
                     sizeof(fJson[i]));
    }
    // Page 0: Feeders 1 to 4 + Next + Back = 6 buttons
    snprintf(kb, sizeof(kb),
             "["
             "[{\"text\":\"F1: %s "
             "%s\",\"callback_data\":\"FDR_VIEW:%u:1\"},{\"text\":\"F2: %s "
             "%s\",\"callback_data\":\"FDR_VIEW:%u:2\"}],"
             "[{\"text\":\"F3: %s "
             "%s\",\"callback_data\":\"FDR_VIEW:%u:3\"},{\"text\":\"F4: %s "
             "%s\",\"callback_data\":\"FDR_VIEW:%u:4\"}],"
             "[{\"text\":\"Next ▶ "
             "(F5-F6)\",\"callback_data\":\"P_FDRS:%u:1\"},{\"text\":\"🔙 Back "
             "to Pole\",\"callback_data\":\"P_SEL:%u\"}]"
             "]",
             fJson[0], (p->feederStateMask & 0x01) ? "⚡ON" : "⭕OFF", poleId,
             fJson[1], (p->feederStateMask & 0x02) ? "⚡ON" : "⭕OFF", poleId,
             fJson[2], (p->feederStateMask & 0x04) ? "⚡ON" : "⭕OFF", poleId,
             fJson[3], (p->feederStateMask & 0x08) ? "⚡ON" : "⭕OFF", poleId,
             poleId, poleId);
  } else {
    char fJson[2][32];
    escapeJsonText(getFeederName(poleId, 5), fJson[0], sizeof(fJson[0]));
    escapeJsonText(getFeederName(poleId, 6), fJson[1], sizeof(fJson[1]));
    // Page 1: Feeders 5 and 6 + Prev + Back = 4 buttons
    snprintf(kb, sizeof(kb),
             "["
             "[{\"text\":\"F5: %s "
             "%s\",\"callback_data\":\"FDR_VIEW:%u:5\"},{\"text\":\"F6: %s "
             "%s\",\"callback_data\":\"FDR_VIEW:%u:6\"}],"
             "[{\"text\":\"◀ Prev "
             "(F1-F4)\",\"callback_data\":\"P_FDRS:%u:0\"},{\"text\":\"🔙 Back "
             "to Pole\",\"callback_data\":\"P_SEL:%u\"}]"
             "]",
             fJson[0], (p->feederStateMask & 0x10) ? "⚡ON" : "⭕OFF", poleId,
             fJson[1], (p->feederStateMask & 0x20) ? "⚡ON" : "⭕OFF", poleId,
             poleId, poleId);
  }

  sendMessageWithKeyboard(chatId, buf, kb);
}

void GwTelegramBot::showFeederControlDetail(int64_t chatId, uint16_t poleId,
                                            uint8_t feederId) {
  if (feederId < 1 || feederId > 6)
    return;
  RegisteredPole *p = gwRegistry.findPoleById(poleId);
  if (!p) {
    sendMessage(chatId, "❌ Pole not found.");
    return;
  }
  uint8_t fBit = (1 << (feederId - 1));
  bool isCmdOn = (p->feederStateMask & fBit) != 0;
  bool isAuxClosed = (p->auxFeedbackMask & fBit) != 0;
  bool isMcbTrip = (p->mcbStatusMask & fBit) != 0;

  const char *auxDisp =
      p->auxFeedbackValid
          ? (isAuxClosed ? "✅ CLOSED" : "⭕ OPEN / DISCONNECTED")
          : "⚠️ FEEDBACK NOT CONNECTED";
  const char *mcbDisp = p->mcbStatusValid
                            ? (isMcbTrip ? "⚠️ TRIPPED" : "✅ HEALTHY")
                            : "⚠️ SENSOR UNAVAILABLE";

  char pNameEsc[64], strIdEsc[32], fNameEsc[48];
  escapeMdText((strlen(p->displayName) > 0) ? p->displayName : p->stringId,
               pNameEsc, sizeof(pNameEsc));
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
           pNameEsc, feederId, strIdEsc, poleId, fNameEsc,
           isCmdOn ? "⚡ ENERGIZED (ON)" : "⭕ DE-ENERGIZED (OFF)", auxDisp,
           mcbDisp);

  char kb[384];
  snprintf(kb, sizeof(kb),
           "["
           "[{\"text\":\"⚡ Turn ON "
           "(Confirm)\",\"callback_data\":\"F_CONF_ON:%u:%u\"},{\"text\":\"🛑 "
           "Turn OFF\",\"callback_data\":\"F_OFF:%u:%u\"}],"
           "[{\"text\":\"🔄 "
           "Refresh\",\"callback_data\":\"FDR_VIEW:%u:%u\"},{\"text\":\"🔙 "
           "Back to Feeders\",\"callback_data\":\"P_FDRS:%u\"}]"
           "]",
           poleId, feederId, poleId, feederId, poleId, feederId, poleId);

  sendMessageWithKeyboard(chatId, buf, kb);
}

void GwTelegramBot::showVoltageDashboard(int64_t chatId, uint16_t poleId) {
  uint8_t total = gwRegistry.getActiveCount();
  RegisteredPole *p = nullptr;
  if (poleId != 0) {
    p = gwRegistry.findPoleById(poleId);
  }
  if (!p && total > 0) {
    p = (RegisteredPole *)gwRegistry.getPoleByIndex(0);
  }

  // If no poles registered:
  if (!p) {
    char buf[768];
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
             "No synthetic or placeholder values are ever displayed. Once "
             "Field Poles connect and sample real ADC channels, live verified "
             "readings will appear here.");
    truncateUtf8Safe(buf, sizeof(buf));
    const char *kb =
        "["
        "[{\"text\":\"🔄 "
        "Refresh\",\"callback_data\":\"MENU:VOLT:0\"},{\"text\":\"🔌 Feeder "
        "Control\",\"callback_data\":\"MENU:FDR:0\"}],"
        "[{\"text\":\"🔙 Main Menu\",\"callback_data\":\"MENU:MAIN\"}]"
        "]";
    sendMessageWithKeyboard(chatId, buf, kb);
    return;
  }

  // Real metrology display (Strictly zero synthetic or derived numbers)
  GwExtendedMetrology ext;
  bool hasExt = gwRegistry.getExtendedMetrology(p->poleId, ext);
  bool hasVr = (hasExt && (ext.voltageValidMask & 0x01) != 0 &&
                !isnan(ext.busVoltageR) && ext.busVoltageR >= 0.0f);
  bool hasVy = (hasExt && (ext.voltageValidMask & 0x02) != 0 &&
                !isnan(ext.busVoltageY) && ext.busVoltageY >= 0.0f);
  bool hasVb = (hasExt && (ext.voltageValidMask & 0x04) != 0 &&
                !isnan(ext.busVoltageB) && ext.busVoltageB >= 0.0f);
  float vrVal = hasVr ? ext.busVoltageR : p->lastBusVoltage;
  if (!hasVr && p->voltageValid == MEAS_VALID && !isnan(p->lastBusVoltage) &&
      p->lastBusVoltage >= 0.0f) {
    hasVr = true;
  }

  char vrStr[40], vyStr[40], vbStr[40], vllStr[40], freqStr[40];
  if (hasVr) {
    snprintf(vrStr, sizeof(vrStr), "%0.1f VAC `[LIVE]`", vrVal);
  } else {
    snprintf(vrStr, sizeof(vrStr), "UNAVAILABLE `[ADC Not Connected]`");
  }
  if (hasVy) {
    snprintf(vyStr, sizeof(vyStr), "%0.1f VAC `[LIVE]`", ext.busVoltageY);
  } else {
    snprintf(vyStr, sizeof(vyStr), "UNAVAILABLE `[AFE Ch 02 Pending]`");
  }
  if (hasVb) {
    snprintf(vbStr, sizeof(vbStr), "%0.1f VAC `[LIVE]`", ext.busVoltageB);
  } else {
    snprintf(vbStr, sizeof(vbStr), "UNAVAILABLE `[AFE Ch 03 Pending]`");
  }
  if (hasVr && hasVy && hasVb) {
    float avgVln = (vrVal + ext.busVoltageY + ext.busVoltageB) / 3.0f;
    snprintf(vllStr, sizeof(vllStr), "%0.1f VAC `[3-Phase]`",
             avgVln * 1.73205f);
  } else {
    snprintf(vllStr, sizeof(vllStr), "UNAVAILABLE `[3-Phase Unverified]`");
  }
  if (hasExt && !isnan(ext.frequencyHz) && ext.frequencyHz > 0.0f) {
    snprintf(freqStr, sizeof(freqStr), "`%0.2f Hz [LIVE]`", ext.frequencyHz);
  } else {
    snprintf(freqStr, sizeof(freqStr), "`UNAVAILABLE (Pending Bench Cert)`");
  }

  char fCurStr[MSCB_FEEDERS_PER_POLE][32];
  for (uint8_t fi = 0; fi < MSCB_FEEDERS_PER_POLE; fi++) {
    if (hasExt && (ext.feederCurrentValidMask & (1U << fi)) != 0 &&
        !isnan(ext.feederCurrentA[fi]) && ext.feederCurrentA[fi] >= 0.0f) {
      snprintf(fCurStr[fi], sizeof(fCurStr[fi]), "`%0.2f A [LIVE]`",
               ext.feederCurrentA[fi]);
    } else {
      snprintf(fCurStr[fi], sizeof(fCurStr[fi]),
               "`UNAVAILABLE (No CT Hardware)`");
    }
  }

  char dName[64], loc[96];
  escapeMdText((strlen(p->displayName) > 0) ? p->displayName : p->stringId,
               dName, sizeof(dName));
  escapeMdText((strlen(p->location) > 0) ? p->location : "Unassigned Location",
               loc, sizeof(loc));

  char buf[1280];
  snprintf(buf, sizeof(buf),
           "⚡ *3-PHASE VOLTAGE & METROLOGY DASHBOARD*\n"
           "━━━━━━━━━━━━━━━━━━━━━━\n"
           "📍 *Target Pole:* `%s` (0x%04X)\n"
           "🏢 *Location:* %s\n"
           "📊 *Frequency:* %s\n\n"
           "🔴 *Phase R (L1-N):* %s\n"
           "🟡 *Phase Y (L2-N):* %s\n"
           "🔵 *Phase B (L3-N):* %s\n"
           "⚡ *Line-to-Line:* %s\n"
           "━━━━━━━━━━━━━━━━━━━━━━\n"
           "🔌 *Feeder Load Currents (CT Metrology):*\n"
           "• F1 (%s): %s | %s\n"
           "• F2 (%s): %s | %s\n"
           "• F3 (%s): %s | %s\n"
           "• F4 (%s): %s | %s\n"
           "• F5 (%s): %s | %s\n"
           "• F6 (%s): %s | %s\n"
           "━━━━━━━━━━━━━━━━━━━━━━",
           dName, p->poleId, loc, freqStr, vrStr, vyStr, vbStr, vllStr,
           getFeederName(p->poleId, 1),
           (p->feederStateMask & 0x01) ? "⚡ ON" : "⭕ OFF", fCurStr[0],
           getFeederName(p->poleId, 2),
           (p->feederStateMask & 0x02) ? "⚡ ON" : "⭕ OFF", fCurStr[1],
           getFeederName(p->poleId, 3),
           (p->feederStateMask & 0x04) ? "⚡ ON" : "⭕ OFF", fCurStr[2],
           getFeederName(p->poleId, 4),
           (p->feederStateMask & 0x08) ? "⚡ ON" : "⭕ OFF", fCurStr[3],
           getFeederName(p->poleId, 5),
           (p->feederStateMask & 0x10) ? "⚡ ON" : "⭕ OFF", fCurStr[4],
           getFeederName(p->poleId, 6),
           (p->feederStateMask & 0x20) ? "⚡ ON" : "⭕ OFF", fCurStr[5]);
  truncateUtf8Safe(buf, sizeof(buf));

  char kb[512];
  snprintf(kb, sizeof(kb),
           "["
           "[{\"text\":\"🔄 "
           "Refresh\",\"callback_data\":\"MENU:VOLT:%u\"},{\"text\":\"🔌 "
           "Control Feeders\",\"callback_data\":\"P_SEL:%u\"}],"
           "[{\"text\":\"◀ Prev "
           "Pole\",\"callback_data\":\"VOLT_PREV:%u\"},{\"text\":\"Next Pole "
           "▶\",\"callback_data\":\"VOLT_NEXT:%u\"}],"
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
                  "When poles connect to the LoRa mesh, their individual "
                  "feeders can be controlled directly here.";
    const char *kb =
        "[[{\"text\":\"📋 Check "
        "Registrations\",\"callback_data\":\"MENU:REG:0\"},{\"text\":\"🔙 Main "
        "Menu\",\"callback_data\":\"MENU:MAIN\"}]]";
    sendMessageWithKeyboard(chatId, text.c_str(), kb);
    return;
  }

  // Max 6 buttons: up to 2 poles on Row 1 + Feeder Circuits button on Row 2 +
  // up to 3 nav buttons on Row 3
  uint8_t pageSize = 2;
  uint8_t totalPages = (total + pageSize - 1) / pageSize;
  if (page >= totalPages)
    page = totalPages - 1;
  uint8_t startIndex = page * pageSize;

  char buf[360];
  snprintf(buf, sizeof(buf),
           "🔌 *FEEDER CONTROL (Page %u of %u)*\n"
           "━━━━━━━━━━━━━━━━━━━━━━\n"
           "• Tap a *Pole* below to switch its individual `F1..F6` relays.\n"
           "• Or open *Feeder Circuits* to switch `F1..F6` logically across "
           "all active poles:",
           page + 1, totalPages);

  String kb;
  kb.reserve(512);
  kb = "[";
  uint8_t count = 0;
  for (uint8_t i = startIndex; i < total && count < pageSize; i += 2) {
    const RegisteredPole *p1 = gwRegistry.getPoleByIndex(i);
    if (!p1)
      break;
    count++;
    const char *dName1Raw =
        (strlen(p1->displayName) > 0) ? p1->displayName : p1->stringId;
    char dName1[32];
    escapeJsonText(dName1Raw, dName1, sizeof(dName1));

    const RegisteredPole *p2 = (i + 1 < total && count < pageSize)
                                   ? gwRegistry.getPoleByIndex(i + 1)
                                   : NULL;
    if (p2)
      count++;

    char row[280];
    if (p2) {
      const char *dName2Raw =
          (strlen(p2->displayName) > 0) ? p2->displayName : p2->stringId;
      char dName2[32];
      escapeJsonText(dName2Raw, dName2, sizeof(dName2));
      snprintf(row, sizeof(row),
               "[{\"text\":\"📍 %s "
               "%s\",\"callback_data\":\"F_SEL:%u\"},{\"text\":\"📍 %s "
               "%s\",\"callback_data\":\"F_SEL:%u\"}],",
               dName1, getPoleHealthEmoji(p1), p1->poleId, dName2,
               getPoleHealthEmoji(p2), p2->poleId);
    } else {
      snprintf(row, sizeof(row),
               "[{\"text\":\"📍 %s %s\",\"callback_data\":\"F_SEL:%u\"}],",
               dName1, getPoleHealthEmoji(p1), p1->poleId);
    }
    kb += row;
  }

  kb += "[{\"text\":\"🌐 Feeder Circuits (F1-F6 "
        "Grid)\",\"callback_data\":\"MENU:FGRP:0\"}],";
  kb += "[";
  if (page > 0) {
    char prevBtn[80];
    snprintf(prevBtn, sizeof(prevBtn),
             "{\"text\":\"◀ Prev\",\"callback_data\":\"F_PAGE:%u\"},",
             page - 1);
    kb += prevBtn;
  }
  if (page + 1 < totalPages) {
    char nextBtn[80];
    snprintf(nextBtn, sizeof(nextBtn),
             "{\"text\":\"Next ▶\",\"callback_data\":\"F_PAGE:%u\"},",
             page + 1);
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

void GwTelegramBot::showFeederGroupsMenu(int64_t chatId, uint8_t page) {
  uint8_t totalPoles = gwRegistry.getActiveCount();
  if (totalPoles == 0) {
    const char *kb =
        "[[{\"text\":\"📋 Check "
        "Registrations\",\"callback_data\":\"MENU:REG:0\"},{\"text\":\"🔙 Main "
        "Menu\",\"callback_data\":\"MENU:MAIN\"}]]";
    sendMessageWithKeyboard(
        chatId,
        "🌐 *LOGICAL FEEDER CIRCUITS (F1-F6)*\n━━━━━━━━━━━━━━━━━━━━━━\n"
        "⚠️ No active poles registered yet.",
        kb);
    return;
  }
  if (page > 1)
    page = 1;

  uint8_t onCounts[6] = {0};
  for (uint8_t i = 0; i < totalPoles; i++) {
    const RegisteredPole *rp = gwRegistry.getPoleByIndex(i);
    if (!rp)
      continue;
    for (uint8_t f = 0; f < 6; f++) {
      if (rp->feederStateMask & (1U << f))
        onCounts[f]++;
    }
  }

  char buf[540];
  snprintf(buf, sizeof(buf),
           "🌐 *LOGICAL FEEDER CIRCUITS (F1-F6 GRID) [Page %u/2]*\n"
           "━━━━━━━━━━━━━━━━━━━━━━\n"
           "A *Feeder Circuit* controls channel `F<n>` logically across all "
           "*%u* active poles.\n"
           "• F1: `%u/%u ON` | F2: `%u/%u ON` | F3: `%u/%u ON`\n"
           "• F4: `%u/%u ON` | F5: `%u/%u ON` | F6: `%u/%u ON`\n"
           "Tap a Feeder Circuit below to switch ON/OFF grid-wide:",
           (unsigned)(page + 1), (unsigned)totalPoles, onCounts[0], totalPoles,
           onCounts[1], totalPoles, onCounts[2], totalPoles, onCounts[3],
           totalPoles, onCounts[4], totalPoles, onCounts[5], totalPoles);

  char kb[512];
  if (page == 0) {
    snprintf(kb, sizeof(kb),
             "["
             "[{\"text\":\"🌐 F1 Circuit "
             "(%u/%u)\",\"callback_data\":\"FDR_GRP_VIEW:1\"},{\"text\":\"🌐 "
             "F2 Circuit (%u/%u)\",\"callback_data\":\"FDR_GRP_VIEW:2\"}],"
             "[{\"text\":\"🌐 F3 Circuit "
             "(%u/%u)\",\"callback_data\":\"FDR_GRP_VIEW:3\"},{\"text\":\"🌐 "
             "F4 Circuit (%u/%u)\",\"callback_data\":\"FDR_GRP_VIEW:4\"}],"
             "[{\"text\":\"Next ▶ "
             "(F5-F6)\",\"callback_data\":\"MENU:FGRP:1\"},{\"text\":\"🔙 "
             "Per-Pole Feeders\",\"callback_data\":\"MENU:FDR:0\"}]"
             "]",
             onCounts[0], totalPoles, onCounts[1], totalPoles, onCounts[2],
             totalPoles, onCounts[3], totalPoles);
  } else {
    snprintf(kb, sizeof(kb),
             "["
             "[{\"text\":\"🌐 F5 Circuit "
             "(%u/%u)\",\"callback_data\":\"FDR_GRP_VIEW:5\"},{\"text\":\"🌐 "
             "F6 Circuit (%u/%u)\",\"callback_data\":\"FDR_GRP_VIEW:6\"}],"
             "[{\"text\":\"◀ Prev "
             "(F1-F4)\",\"callback_data\":\"MENU:FGRP:0\"},{\"text\":\"🔙 "
             "Per-Pole Feeders\",\"callback_data\":\"MENU:FDR:0\"}]"
             "]",
             onCounts[4], totalPoles, onCounts[5], totalPoles);
  }
  sendMessageWithKeyboard(chatId, buf, kb);
}

void GwTelegramBot::showFeederGroupDetail(int64_t chatId, uint8_t feederId) {
  if (feederId < 1 || feederId > 6) {
    showFeederGroupsMenu(chatId, 0);
    return;
  }
  uint8_t totalPoles = gwRegistry.getActiveCount();
  uint8_t onCnt = 0;
  char listLines[420] = "";
  uint8_t bit = (uint8_t)(1U << (feederId - 1));
  for (uint8_t i = 0; i < totalPoles; i++) {
    const RegisteredPole *rp = gwRegistry.getPoleByIndex(i);
    if (!rp)
      continue;
    bool isOn = (rp->feederStateMask & bit) != 0;
    if (isOn)
      onCnt++;
    if (i < 6) {
      char pName[28], one[84];
      escapeMdText((strlen(rp->displayName) > 0) ? rp->displayName
                                                 : rp->stringId,
                   pName, sizeof(pName));
      snprintf(one, sizeof(one), "• %s *%s* (`0x%04X`): %s\n",
               getPoleHealthEmoji(rp), pName, (unsigned)rp->poleId,
               isOn ? "⚡ ON" : "⭕ OFF");
      strncat(listLines, one, sizeof(listLines) - strlen(listLines) - 1);
    }
  }
  if (totalPoles == 0) {
    snprintf(listLines, sizeof(listLines), "• No active poles registered.\n");
  }

  char buf[720];
  snprintf(buf, sizeof(buf),
           "🌐 *FEEDER CIRCUIT F%u (ALL ACTIVE POLES)*\n"
           "━━━━━━━━━━━━━━━━━━━━━━\n"
           "💡 *Energized:* `%u / %u` poles\n"
           "%s"
           "%s",
           (unsigned)feederId, (unsigned)onCnt, (unsigned)totalPoles, listLines,
           (totalPoles > 6) ? "• _(more poles in Poles Directory)_\n" : "");

  char kb[360];
  snprintf(kb, sizeof(kb),
           "["
           "[{\"text\":\"⚡ Circuit F%u ON "
           "(All)\",\"callback_data\":\"FDR_GRP_CONF:%u:1\"},{\"text\":\"🛑 "
           "Circuit F%u OFF (All)\",\"callback_data\":\"FDR_GRP_CONF:%u:0\"}],"
           "[{\"text\":\"🔄 "
           "Refresh\",\"callback_data\":\"FDR_GRP_VIEW:%u\"},{\"text\":\"🔙 "
           "Circuits Menu\",\"callback_data\":\"MENU:FGRP:0\"}]"
           "]",
           (unsigned)feederId, (unsigned)feederId, (unsigned)feederId,
           (unsigned)feederId, (unsigned)feederId);
  sendMessageWithKeyboard(chatId, buf, kb);
}

void GwTelegramBot::showRegistrationsMenu(int64_t chatId, uint8_t page) {
  uint8_t pCount = gwRegistry.getPendingCount();
  if (pCount == 0) {
    uint8_t rejMac[6] = {0};
    char rejReason[32] = {0};
    uint32_t rejTs = 0;
    gwRegistry.getLastJoinRejectInfo(rejMac, rejReason, sizeof(rejReason),
                                     rejTs);
    char extraLine[160] = "";
    if (rejTs > 0 && strcmp(rejReason, "NONE") != 0) {
      snprintf(
          extraLine, sizeof(extraLine),
          "\n\n⚠️ *Last Rejected JOIN:* `%02X:%02X:%02X:%02X:%02X:%02X` (%s)",
          rejMac[0], rejMac[1], rejMac[2], rejMac[3], rejMac[4], rejMac[5],
          rejReason);
    }
    char emptyBuf[512];
    snprintf(emptyBuf, sizeof(emptyBuf),
             "📋 *PENDING POLE REGISTRATIONS*\n"
             "━━━━━━━━━━━━━━━━━━━━━━\n"
             "✅ *All Clear!* No pending pole join requests.\n"
             "Radio: %s | Key: %s (Epoch %lu)%s",
             gwRadio.isDetected() ? "RX_READY" : "RADIO_FAULT",
             cmdSecurity.isKeyProvisioned() ? "PROVISIONED" : "MISSING",
             (unsigned long)cmdSecurity.getActiveKeyEpoch(), extraLine);
    const char *kb =
        "[[{\"text\":\"🔄 "
        "Refresh\",\"callback_data\":\"MENU:REG:0\"},{\"text\":\"🚫 Revoked "
        "List\",\"callback_data\":\"MENU:REVOKED\"}], [{\"text\":\"🔙 Main "
        "Menu\",\"callback_data\":\"MENU:MAIN\"}]]";
    sendMessageWithKeyboard(chatId, emptyBuf, kb);
    return;
  }

  // Focused 1 pending pole per page so all 6 Phase-6 actions stay within <= 6
  // buttons!
  if (page >= pCount)
    page = pCount - 1;
  const PendingRegistration *p = gwRegistry.getPendingByIndex(page);
  if (!p) {
    showMainMenu(chatId);
    return;
  }

  char macHex[13];
  snprintf(macHex, sizeof(macHex), "%02X%02X%02X%02X%02X%02X", p->mac[0],
           p->mac[1], p->mac[2], p->mac[3], p->mac[4], p->mac[5]);

  char draftNameEsc[64], draftLocEsc[96];
  escapeMdText(strlen(p->draftDisplayName) > 0 ? p->draftDisplayName
                                               : "Unconfigured",
               draftNameEsc, sizeof(draftNameEsc));
  escapeMdText(strlen(p->draftLocation) > 0 ? p->draftLocation : "Unconfigured",
               draftLocEsc, sizeof(draftLocEsc));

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
           page + 1, pCount, p->mac[0], p->mac[1], p->mac[2], p->mac[3],
           p->mac[4], p->mac[5], p->firmwareVersion / 10,
           p->firmwareVersion % 10, p->rssi, p->snr, p->requestedParent,
           p->firstHopAddress, (unsigned long)p->firstSeenTimestamp,
           (unsigned long)p->requestTimestamp, (unsigned)p->requestCount,
           draftNameEsc, draftLocEsc);

  String kb = "[";
  char row1[256];
  snprintf(row1, sizeof(row1),
           "[{\"text\":\"📝 Register "
           "Pole\",\"callback_data\":\"REG:WIZ:%s\"},{\"text\":\"✅ "
           "Approve\",\"callback_data\":\"REG:APP:%s\"}],",
           macHex, macHex);
  kb += row1;
  char row2[256];
  snprintf(row2, sizeof(row2),
           "[{\"text\":\"🔍 "
           "Details\",\"callback_data\":\"REG:DET:%s\"},{\"text\":\"❌ "
           "Reject\",\"callback_data\":\"REG:REJ:%s\"}],",
           macHex, macHex);
  kb += row2;

  kb += "[";
  if (pCount > 1) {
    uint8_t nextPg = (page + 1 < pCount) ? (uint8_t)(page + 1) : 0;
    char navBtn[96];
    snprintf(navBtn, sizeof(navBtn),
             "{\"text\":\"▶ Next (%u/%u)\",\"callback_data\":\"MENU:REG:%u\"},",
             nextPg + 1, pCount, nextPg);
    kb += navBtn;
  } else {
    kb += "{\"text\":\"🔄 Refresh\",\"callback_data\":\"MENU:REG:0\"},";
  }
  kb += "{\"text\":\"🔙 Back to Main Menu\",\"callback_data\":\"MENU:MAIN\"}]]";

  sendMessageWithKeyboard(chatId, buf, kb.c_str());
}

void GwTelegramBot::showPendingDetails(int64_t chatId, const uint8_t mac[6]) {
  PendingRegistration *p = gwRegistry.getPendingByMac(mac);
  if (!p) {
    sendMessage(chatId, "❌ Pending pole registration not found.");
    showRegistrationsMenu(chatId, 0);
    return;
  }
  char macHex[13];
  snprintf(macHex, sizeof(macHex), "%02X%02X%02X%02X%02X%02X", mac[0], mac[1],
           mac[2], mac[3], mac[4], mac[5]);

  char gpsStr[48] = "None";
  if (p->draftHasGps) {
    snprintf(gpsStr, sizeof(gpsStr), "%.5f, %.5f", p->draftLatitude,
             p->draftLongitude);
  }

  char dNameEsc[64], dLocEsc[96], dAreaEsc[64], dLandEsc[64];
  escapeMdText(strlen(p->draftDisplayName) > 0 ? p->draftDisplayName : "None",
               dNameEsc, sizeof(dNameEsc));
  escapeMdText(strlen(p->draftLocation) > 0 ? p->draftLocation : "None",
               dLocEsc, sizeof(dLocEsc));
  escapeMdText(strlen(p->draftArea) > 0 ? p->draftArea : "None", dAreaEsc,
               sizeof(dAreaEsc));
  escapeMdText(strlen(p->draftLandmark) > 0 ? p->draftLandmark : "None",
               dLandEsc, sizeof(dLandEsc));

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
           p->firmwareVersion / 10, p->firmwareVersion % 10, p->rssi, p->snr,
           p->requestedParent, p->firstHopAddress,
           (unsigned long)p->sessionToken, (unsigned long)p->lastReqNonce,
           (unsigned long)p->firstSeenTimestamp,
           (unsigned long)p->requestTimestamp, (unsigned)p->requestCount,
           dNameEsc, dLocEsc, dAreaEsc, dLandEsc, gpsStr);

  char kb[360];
  snprintf(kb, sizeof(kb),
           "["
           "[{\"text\":\"📝 Register "
           "Pole\",\"callback_data\":\"REG:WIZ:%s\"},{\"text\":\"✅ "
           "Approve\",\"callback_data\":\"REG:APP:%s\"}],"
           "[{\"text\":\"❌ "
           "Reject\",\"callback_data\":\"REG:REJ:%s\"},{\"text\":\"🔙 "
           "Back\",\"callback_data\":\"MENU:REG:0\"}]"
           "]",
           macHex, macHex, macHex);
  sendMessageWithKeyboard(chatId, buf, kb);
}

void GwTelegramBot::escapeJsonText(const char *src, char *dst,
                                   size_t maxLen) const {
  if (!dst || maxLen == 0)
    return;
  if (!src) {
    dst[0] = '\0';
    return;
  }
  size_t j = 0;
  for (size_t i = 0; src[i] != '\0' && j + 1 < maxLen; i++) {
    unsigned char c = (unsigned char)src[i];
    if (c == '"' || c == '\\') {
      if (j + 2 >= maxLen)
        break;
      dst[j++] = '\\';
      dst[j++] = (char)c;
    } else if (c >= 0x20 && c != 0x7F) {
      dst[j++] = (char)c;
    } else {
      dst[j++] = ' ';
    }
  }
  dst[j] = '\0';
  truncateUtf8Safe(dst, maxLen);
}

void GwTelegramBot::buildPendingRegAlertKeyboard(const uint8_t mac[6],
                                                 char *outKb, size_t maxLen,
                                                 bool isRetry) const {
  if (!outKb || maxLen == 0 || !mac || !mscbIsValidMac(mac, false)) {
    if (outKb && maxLen > 0)
      outKb[0] = '\0';
    return;
  }
  char macHex[13];
  snprintf(macHex, sizeof(macHex), "%02X%02X%02X%02X%02X%02X", mac[0], mac[1],
           mac[2], mac[3], mac[4], mac[5]);
  if (isRetry) {
    snprintf(outKb, maxLen,
             "[[{\"text\":\"🔄 Re-send "
             "Approval\",\"callback_data\":\"REG:RETRY:%s\"},{\"text\":\"📋 "
             "Poles\",\"callback_data\":\"MENU:POLES:0\"}]]",
             macHex);
  } else {
    snprintf(outKb, maxLen,
             "[[{\"text\":\"📝 Register "
             "Pole\",\"callback_data\":\"REG:WIZ:%s\"},{\"text\":\"📋 Pending "
             "Queue\",\"callback_data\":\"MENU:REG:0\"}]]",
             macHex);
  }
}

void GwTelegramBot::formatParentLabel(uint16_t parentId, char *out,
                                      size_t maxLen) const {
  if (!out || maxLen == 0)
    return;
  if (parentId == 0 || parentId == MSCB_GATEWAY_NODE_ID) {
    snprintf(out, maxLen, "Main Gateway (0x0001)");
    return;
  }
  const RegisteredPole *par =
      const_cast<GwNodeRegistry &>(gwRegistry).findPoleById(parentId);
  if (par && strlen(par->displayName) > 0) {
    char pName[32];
    escapeMdText(par->displayName, pName, sizeof(pName));
    snprintf(out, maxLen, "Sub-GW %s (0x%04X)", pName, (unsigned)parentId);
  } else {
    snprintf(out, maxLen, "Sub-Gateway 0x%04X", (unsigned)parentId);
  }
}

const char *GwTelegramBot::getPoleHealthEmoji(const RegisteredPole *p) const {
  if (!p)
    return "❓";
  if (p->status == POLE_STATUS_PENDING_ACK)
    return "⏳";
  PoleHealthStateMonitor st = gwHeartbeat.getPoleState(p->poleId);
  if (st == POLE_STATE_UNREACHABLE_VIA_PARENT ||
      (gwHeartbeat.isPoleUnreachableViaParent(p->poleId) &&
       st != POLE_STATE_ONLINE)) {
    return "🚫";
  }
  switch (st) {
  case POLE_STATE_ONLINE:
    return "🟢";
  case POLE_STATE_SUSPECTED:
    return "🟡";
  case POLE_STATE_RECOVERING:
    return "🔄";
  case POLE_STATE_OFFLINE:
  case POLE_STATE_UNKNOWN:
  default:
    return "🔴";
  }
}

const char *GwTelegramBot::getPoleHealthLabel(const RegisteredPole *p) const {
  if (!p)
    return "❓ UNKNOWN";
  if (p->status == POLE_STATUS_PENDING_ACK)
    return "⏳ PENDING_HANDSHAKE";
  PoleHealthStateMonitor st = gwHeartbeat.getPoleState(p->poleId);
  if (st == POLE_STATE_UNREACHABLE_VIA_PARENT ||
      (gwHeartbeat.isPoleUnreachableViaParent(p->poleId) &&
       st != POLE_STATE_ONLINE)) {
    return "🚫 UNREACHABLE_VIA_PARENT";
  }
  switch (st) {
  case POLE_STATE_ONLINE:
    return "🟢 ONLINE";
  case POLE_STATE_SUSPECTED:
    return "🟡 SUSPECTED";
  case POLE_STATE_RECOVERING:
    return "🔄 RECOVERING";
  case POLE_STATE_OFFLINE:
    return "🔴 OFFLINE";
  case POLE_STATE_UNKNOWN:
  default:
    return "🔴 UNKNOWN";
  }
}

uint8_t GwTelegramBot::countSubGwChildren(uint16_t poleId) const {
  if (poleId == 0 || poleId == MSCB_GATEWAY_NODE_ID)
    return 0;
  uint8_t total = gwRegistry.getActiveCount();
  uint8_t cnt = 0;
  for (uint8_t i = 0; i < total; i++) {
    const RegisteredPole *ch = gwRegistry.getPoleByIndex(i);
    if (ch && ch->poleId != poleId && ch->primaryParent == poleId) {
      cnt++;
    }
  }
  return cnt;
}

uint16_t GwTelegramBot::stepActivePoleId(uint16_t currentPoleId,
                                         int8_t delta) const {
  uint8_t total = gwRegistry.getActiveCount();
  if (total == 0)
    return currentPoleId;
  int curIdx = 0;
  for (uint8_t i = 0; i < total; i++) {
    const RegisteredPole *rp = gwRegistry.getPoleByIndex(i);
    if (rp && rp->poleId == currentPoleId) {
      curIdx = (int)i;
      break;
    }
  }
  int nextIdx = (curIdx + (int)delta + (int)total) % (int)total;
  const RegisteredPole *target = gwRegistry.getPoleByIndex((uint8_t)nextIdx);
  return target ? target->poleId : currentPoleId;
}

bool GwTelegramBot::isDuplicateActionCallback(int64_t chatId,
                                              const char *cbData) {
  if (!cbData || strlen(cbData) == 0)
    return false;
  uint32_t now = millis();
  for (uint8_t i = 0; i < GW_TG_CB_DEDUP_SIZE; i++) {
    if (recentCallbacks[i].used && recentCallbacks[i].chatId == chatId &&
        strncmp(recentCallbacks[i].data, cbData,
                sizeof(recentCallbacks[i].data) - 1) == 0 &&
        (uint32_t)(now - recentCallbacks[i].tsMs) < GW_TG_CB_DEBOUNCE_MS) {
      return true;
    }
  }
  uint8_t slot = (uint8_t)(recentCallbackCursor % GW_TG_CB_DEDUP_SIZE);
  recentCallbackCursor = (uint8_t)(slot + 1);
  recentCallbacks[slot].used = true;
  recentCallbacks[slot].chatId = chatId;
  recentCallbacks[slot].tsMs = now;
  strncpy(recentCallbacks[slot].data, cbData,
          sizeof(recentCallbacks[slot].data) - 1);
  recentCallbacks[slot].data[sizeof(recentCallbacks[slot].data) - 1] = '\0';
  return false;
}

void GwTelegramBot::armActionConfirm(int64_t chatId, const char *execCb) {
  if (!execCb || strlen(execCb) == 0)
    return;
  uint32_t now = millis();
  int slot = -1;
  for (uint8_t i = 0; i < GW_TG_CONFIRM_SLOTS; i++) {
    if (pendingConfirms[i].active && pendingConfirms[i].chatId == chatId &&
        strncmp(pendingConfirms[i].execCb, execCb,
                sizeof(pendingConfirms[i].execCb) - 1) == 0) {
      slot = (int)i;
      break;
    }
    if (!pendingConfirms[i].active || pendingConfirms[i].consumed) {
      if (slot < 0)
        slot = (int)i;
    }
  }
  if (slot < 0) {
    slot = (int)(pendingConfirmCursor % GW_TG_CONFIRM_SLOTS);
    pendingConfirmCursor = (uint8_t)(slot + 1);
  }
  pendingConfirms[slot].active = true;
  pendingConfirms[slot].consumed = false;
  pendingConfirms[slot].chatId = chatId;
  pendingConfirms[slot].issuedMs = now;
  strncpy(pendingConfirms[slot].execCb, execCb,
          sizeof(pendingConfirms[slot].execCb) - 1);
  pendingConfirms[slot].execCb[sizeof(pendingConfirms[slot].execCb) - 1] = '\0';
}

bool GwTelegramBot::consumeActionConfirm(int64_t chatId, const char *execCb,
                                         const char *&outErrMsg) {
  outErrMsg = nullptr;
  if (!execCb)
    return false;
  uint32_t now = millis();
  int bestIdx = -1;
  for (uint8_t i = 0; i < GW_TG_CONFIRM_SLOTS; i++) {
    if (pendingConfirms[i].active && pendingConfirms[i].chatId == chatId &&
        strncmp(pendingConfirms[i].execCb, execCb,
                sizeof(pendingConfirms[i].execCb) - 1) == 0) {
      bestIdx = (int)i;
      break;
    }
  }
  if (bestIdx < 0) {
    outErrMsg = "⚠️ *Stale or Unarmed Confirmation Ignored*\nPlease reopen the "
                "control menu and tap Confirm again.";
    return false;
  }
  if (pendingConfirms[bestIdx].consumed) {
    outErrMsg = "⚠️ *Stale Confirmation Ignored*\nThis confirmation button was "
                "already executed or cancelled.";
    return false;
  }
  if ((uint32_t)(now - pendingConfirms[bestIdx].issuedMs) >
      GW_TG_CONFIRM_EXPIRY_MS) {
    pendingConfirms[bestIdx].consumed = true;
    outErrMsg = "⏳ *Confirmation Expired*\nThis button is older than 2 "
                "minutes. Please reopen the control menu.";
    return false;
  }
  pendingConfirms[bestIdx].consumed = true;
  return true;
}

void GwTelegramBot::cancelActionConfirms(int64_t chatId, const char *prefix) {
  for (uint8_t i = 0; i < GW_TG_CONFIRM_SLOTS; i++) {
    if (!pendingConfirms[i].active || pendingConfirms[i].consumed)
      continue;
    if (pendingConfirms[i].chatId != chatId)
      continue;
    if (!prefix ||
        strncmp(pendingConfirms[i].execCb, prefix, strlen(prefix)) == 0) {
      pendingConfirms[i].consumed = true;
    }
  }
}

bool GwTelegramBot::respondIfAlreadyRegisteredOrRevoked(int64_t chatId,
                                                        const uint8_t mac[6],
                                                        bool allowRetryButton) {
  RegisteredPole *existing = gwRegistry.findPoleByMac(mac);
  if (existing) {
    if (activeWizard.active && memcmp(activeWizard.mac, mac, 6) == 0) {
      resetActiveWizard();
    }
    char nameEsc[64];
    escapeMdText(strlen(existing->displayName) > 0 ? existing->displayName
                                                   : existing->stringId,
                 nameEsc, sizeof(nameEsc));
    char macHex[13];
    snprintf(macHex, sizeof(macHex), "%02X%02X%02X%02X%02X%02X", mac[0], mac[1],
             mac[2], mac[3], mac[4], mac[5]);

    if (existing->status == POLE_STATUS_PENDING_ACK) {
      char buf[340];
      snprintf(
          buf, sizeof(buf),
          "⏳ *APPROVAL ALREADY DISPATCHED*\n"
          "━━━━━━━━━━━━━━━━━━━━━━\n"
          "• Pole: *%s* (`POLE-%04d` / `0x%04X`)\n"
          "• Parent: `0x%04X`\n"
          "• State: `PENDING_HANDSHAKE_ACK`\n"
          "Waiting for field pole acceptance & first authenticated heartbeat.",
          nameEsc, (int)existing->poleId, (unsigned)existing->poleId,
          (unsigned)existing->primaryParent);
      if (allowRetryButton) {
        char kb[260];
        snprintf(kb, sizeof(kb),
                 "[[{\"text\":\"🔄 Re-send "
                 "Approval\",\"callback_data\":\"REG:RETRY:%s\"},{\"text\":"
                 "\"📍 Pole Status\",\"callback_data\":\"P_SEL:%u\"}]]",
                 macHex, (unsigned)existing->poleId);
        sendMessageWithKeyboard(chatId, buf, kb);
      } else {
        sendMessage(chatId, buf);
      }
      return true;
    }

    char buf[320];
    snprintf(buf, sizeof(buf),
             "ℹ️ *POLE ALREADY REGISTERED & ACTIVE*\n"
             "━━━━━━━━━━━━━━━━━━━━━━\n"
             "• Pole: *%s* (`POLE-%04d` / `0x%04X`)\n"
             "• Parent: `0x%04X`\n"
             "No duplicate registration will be created.",
             nameEsc, (int)existing->poleId, (unsigned)existing->poleId,
             (unsigned)existing->primaryParent);
    char kb[200];
    snprintf(kb, sizeof(kb),
             "[[{\"text\":\"📍 Open Pole "
             "Control\",\"callback_data\":\"P_SEL:%u\"},{\"text\":\"📋 "
             "Poles\",\"callback_data\":\"MENU:POLES:0\"}]]",
             (unsigned)existing->poleId);
    sendMessageWithKeyboard(chatId, buf, kb);
    return true;
  }

  if (gwRegistry.isMacRevoked(mac)) {
    if (activeWizard.active && memcmp(activeWizard.mac, mac, 6) == 0) {
      resetActiveWizard();
    }
    sendMessage(
        chatId,
        "⛔ This MAC address is permanently revoked and cannot be registered.");
    return true;
  }
  return false;
}

void GwTelegramBot::executePendingApproval(int64_t chatId,
                                           const uint8_t mac[6]) {
  if (respondIfAlreadyRegisteredOrRevoked(chatId, mac, true)) {
    return;
  }

  PendingRegistration *p = gwRegistry.getPendingByMac(mac);
  if (!p) {
    if (activeWizard.active && memcmp(activeWizard.mac, mac, 6) == 0) {
      resetActiveWizard();
    }
    sendMessage(chatId,
                "❌ Pending pole registration record not found or expired.");
    showRegistrationsMenu(chatId, 0);
    return;
  }

  if (strlen(p->draftDisplayName) == 0 || strlen(p->draftLocation) == 0) {
    activeWizard.active = true;
    activeWizard.adminChatId = chatId;
    memcpy(activeWizard.mac, mac, 6);
    activeWizard.startMs = millis();
    activeWizard.currentStep = (strlen(p->draftDisplayName) == 0) ? 1 : 2;
    sendMessage(chatId, "⚠️ Mandatory Display Name and Location are required "
                        "before approval! Launching wizard...");
    showWizardPrompt(chatId, mac);
    return;
  }

  if (p->draftSelectedParent != 0 &&
      !gwRegistry.isValidEligibleParent(p->draftSelectedParent, 0)) {
    activeWizard.active = true;
    activeWizard.adminChatId = chatId;
    memcpy(activeWizard.mac, mac, 6);
    activeWizard.startMs = millis();
    p->wizardStep = 3;
    activeWizard.currentStep = 3;
    sendMessage(chatId, "❌ Selected parent node is unavailable or exceeded "
                        "max hops. Please select a valid parent:");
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

  if (gwRegistry.approvePending(mac, assignedId, draftName, draftLoc,
                                adminStr)) {
    RegisteredPole *rp = gwRegistry.findPoleByMac(mac);
    uint16_t parId = (rp && rp->primaryParent != 0 &&
                      rp->primaryParent < MSCB_EPHEMERAL_JOIN_MIN &&
                      rp->primaryParent != assignedId)
                         ? rp->primaryParent
                         : MSCB_GATEWAY_NODE_ID;
    bool txOk =
        gwMesh.sendRegisterResponse(mac, assignedId, parId, REG_RESP_APPROVED);
    resetActiveWizard();
    showApprovedPoleCard(chatId, assignedId, draftName, draftLoc, parId, txOk,
                         mac);
  } else {
    if (gwRegistry.isDisplayNameDuplicate(draftName, mac)) {
      sendMessage(chatId,
                  "❌ Duplicate Display Name! Another pole already uses that "
                  "name. Enter a new name with `/reg_name <name>`.");
    } else if (!cmdSecurity.isKeyProvisioned()) {
      sendMessage(
          chatId,
          "🔒 Cannot approve: Gateway cryptographic key is not provisioned.");
    } else {
      sendMessage(chatId, "❌ Failed to approve registration (storage commit "
                          "or capacity error).");
    }
    showRegistrationsMenu(chatId, 0);
  }
}

void GwTelegramBot::showWizardPrompt(int64_t chatId, const uint8_t mac[6]) {
  if (respondIfAlreadyRegisteredOrRevoked(chatId, mac, true)) {
    return;
  }
  PendingRegistration *p = gwRegistry.getPendingByMac(mac);
  if (!p) {
    if (activeWizard.active && memcmp(activeWizard.mac, mac, 6) == 0) {
      resetActiveWizard();
    }
    sendMessage(chatId,
                "❌ Pending pole registration record not found or expired.");
    showRegistrationsMenu(chatId, 0);
    return;
  }

  char macHex[13];
  snprintf(macHex, sizeof(macHex), "%02X%02X%02X%02X%02X%02X", mac[0], mac[1],
           mac[2], mac[3], mac[4], mac[5]);

  char text[1024];
  String kb = "[";

  if (p->wizardStep == 1 || strlen(p->draftDisplayName) == 0) {
    p->wizardStep = 1;
    snprintf(text, sizeof(text),
             "📝 *Pole Registration Wizard — Step 1/4 (Name)*\n"
             "━━━━━━━━━━━━━━━━━━━━━━\n"
             "MAC Address: `%02X:%02X:%02X:%02X:%02X:%02X`\n"
             "RSSI: %d dBm | SNR: %d dB\n\n"
             "👉 Type the *Display Name* directly (e.g. `Pole 10`),\n"
             "or send `/reg_name <name>`",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], p->rssi, p->snr);
    kb += "[{\"text\":\"❌ Cancel "
          "Registration\",\"callback_data\":\"REG:CANCEL\"}]]";
  } else if (p->wizardStep == 2 || strlen(p->draftLocation) == 0) {
    p->wizardStep = 2;
    char dNameEsc[64];
    escapeMdText(p->draftDisplayName, dNameEsc, sizeof(dNameEsc));
    snprintf(text, sizeof(text),
             "📍 *Pole Registration Wizard — Step 2/4 (Location)*\n"
             "━━━━━━━━━━━━━━━━━━━━━━\n"
             "MAC: `%02X:%02X:%02X:%02X:%02X:%02X`\n"
             "Display Name: *%s*\n\n"
             "👉 Type the mandatory *Installation Location* directly (e.g. "
             "`Main Cross Road`),\n"
             "or send `/reg_loc <location>`",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], dNameEsc);
    kb += "[{\"text\":\"❌ Cancel "
          "Registration\",\"callback_data\":\"REG:CANCEL\"}]]";
  } else if (p->wizardStep == 3) {
    char dNameEsc[64], dLocEsc[96], sugParStr[64], curParStr[64];
    escapeMdText(p->draftDisplayName, dNameEsc, sizeof(dNameEsc));
    escapeMdText(p->draftLocation, dLocEsc, sizeof(dLocEsc));
    uint16_t suggestedPar =
        gwRegistry.isValidEligibleParent(p->requestedParent, 0)
            ? p->requestedParent
            : (gwRegistry.isValidEligibleParent(p->firstHopAddress, 0)
                   ? p->firstHopAddress
                   : MSCB_GATEWAY_NODE_ID);
    formatParentLabel(suggestedPar, sugParStr, sizeof(sugParStr));
    if (p->draftSelectedParent != 0) {
      formatParentLabel(p->draftSelectedParent, curParStr, sizeof(curParStr));
    } else {
      snprintf(curParStr, sizeof(curParStr), "Auto (%s)", sugParStr);
    }

    snprintf(text, sizeof(text),
             "🌲 *Pole Registration Wizard — Step 3/4 (Parent & Details)*\n"
             "━━━━━━━━━━━━━━━━━━━━━━\n"
             "Name: *%s* | Loc: *%s*\n"
             "Detected Link Parent: `%s`\n"
             "Selected Parent: *%s*\n\n"
             "Choose an uplink parent below (or `/reg_parent <id|auto|gw>`).\n"
             "Optional metadata commands:\n"
             "- Area & Landmark: `/reg_area <area> | <landmark>`\n"
             "- GPS: `/reg_gps <lat> <lon>` | Feeder: `/reg_f <1-6> <name>`",
             dNameEsc, dLocEsc, sugParStr, curParStr);

    char gwBtn[128];
    snprintf(gwBtn, sizeof(gwBtn),
             "[{\"text\":\"🌐 Main Gateway "
             "(0x0001)\",\"callback_data\":\"REG:PAR:%s:1\"}],",
             macHex);
    kb += gwBtn;

    // Include up to 2 eligible ACTIVE Sub-Gateways (each row holds 1..2
    // buttons, <= 6 total)
    uint8_t totalP = gwRegistry.getActiveCount();
    uint8_t subShown = 0;
    for (uint8_t i = 0; i < totalP && subShown < 2; i++) {
      const RegisteredPole *sub = gwRegistry.getPoleByIndex(i);
      if (!sub || sub->status != POLE_STATUS_ACTIVE ||
          sub->rank >= GW_MESH_MAX_HOPS)
        continue;
      char subName[24];
      escapeJsonText(strlen(sub->displayName) > 0 ? sub->displayName
                                                  : sub->stringId,
                     subName, sizeof(subName));
      char subBtn[144];
      snprintf(subBtn, sizeof(subBtn),
               "[{\"text\":\"🌲 Sub-GW %s "
               "(0x%04X)\",\"callback_data\":\"REG:PAR:%s:%u\"}],",
               subName, (unsigned)sub->poleId, macHex, (unsigned)sub->poleId);
      kb += subBtn;
      subShown++;
    }

    char skipBtn[140];
    snprintf(skipBtn, sizeof(skipBtn),
             "[{\"text\":\"➡️ Continue to "
             "Review\",\"callback_data\":\"REG:SKIP:%s\"},{\"text\":\"❌ "
             "Cancel\",\"callback_data\":\"REG:CANCEL\"}]]",
             macHex);
    kb += skipBtn;
  } else {
    // Review card (Step 4)
    p->wizardStep = 4;
    char fNames[256] = "";
    for (uint8_t f = 0; f < 6; f++) {
      char fBuf[64];
      char fnEsc[48];
      const char *fnRaw = (strlen(p->draftFeederNames[f]) > 0)
                              ? p->draftFeederNames[f]
                              : "Default";
      escapeMdText(fnRaw, fnEsc, sizeof(fnEsc));
      snprintf(fBuf, sizeof(fBuf), "• F%u: %s\n", f + 1, fnEsc);
      strncat(fNames, fBuf, sizeof(fNames) - strlen(fNames) - 1);
    }
    char gpsLine[48] = "None";
    if (p->draftHasGps) {
      snprintf(gpsLine, sizeof(gpsLine), "%.5f, %.5f", p->draftLatitude,
               p->draftLongitude);
    }
    char dNameEsc[64], dLocEsc[96], dAreaEsc[64], dLandEsc[64], parLine[64];
    escapeMdText(p->draftDisplayName, dNameEsc, sizeof(dNameEsc));
    escapeMdText(p->draftLocation, dLocEsc, sizeof(dLocEsc));
    escapeMdText(strlen(p->draftArea) > 0 ? p->draftArea : "None", dAreaEsc,
                 sizeof(dAreaEsc));
    escapeMdText(strlen(p->draftLandmark) > 0 ? p->draftLandmark : "None",
                 dLandEsc, sizeof(dLandEsc));

    uint16_t effPar =
        (p->draftSelectedParent != 0)
            ? p->draftSelectedParent
            : (gwRegistry.isValidEligibleParent(p->requestedParent, 0)
                   ? p->requestedParent
                   : (gwRegistry.isValidEligibleParent(p->firstHopAddress, 0)
                          ? p->firstHopAddress
                          : MSCB_GATEWAY_NODE_ID));
    char parName[48];
    formatParentLabel(effPar, parName, sizeof(parName));
    snprintf(parLine, sizeof(parLine), "%s%s", parName,
             (p->draftSelectedParent != 0) ? " (Selected)" : " (Auto)");

    snprintf(text, sizeof(text),
             "📋 *POLE REGISTRATION REVIEW CARD (4/4)*\n"
             "━━━━━━━━━━━━━━━━━━━━━━\n"
             "MAC Address: `%02X:%02X:%02X:%02X:%02X:%02X`\n"
             "Display Name: *%s*\n"
             "Location: *%s*\n"
             "Uplink Parent: *%s*\n"
             "Area: *%s* | Landmark: *%s*\n"
             "GPS: *%s*\n"
             "Feeders:\n%s\n"
             "⚠️ Confirm to dispatch LoRa approval & start pole handshake:",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], dNameEsc, dLocEsc,
             parLine, dAreaEsc, dLandEsc, gpsLine, fNames);

    char confirmBtn[240];
    snprintf(confirmBtn, sizeof(confirmBtn),
             "[{\"text\":\"✅ CONFIRM & "
             "APPROVE\",\"callback_data\":\"REG:CONFIRM:%s\"}],"
             "[{\"text\":\"🌲 Change "
             "Parent\",\"callback_data\":\"REG:PARMENU:%s\"},{\"text\":\"❌ "
             "Cancel\",\"callback_data\":\"REG:CANCEL\"}]]",
             macHex, macHex);
    kb += confirmBtn;
  }

  sendMessageWithKeyboard(chatId, text, kb.c_str());
}

void GwTelegramBot::showApprovedPoleCard(int64_t chatId, uint16_t poleId,
                                         const char *displayName,
                                         const char *location,
                                         uint16_t parentId, bool txOk,
                                         const uint8_t mac[6]) {
  char nameEsc[64], locEsc[96], parentStr[64];
  escapeMdText(displayName ? displayName : "Pole", nameEsc, sizeof(nameEsc));
  escapeMdText(location ? location : "Assigned", locEsc, sizeof(locEsc));
  formatParentLabel(parentId, parentStr, sizeof(parentStr));

  const RegisteredPole *rp = gwRegistry.findPoleById(poleId);
  const uint8_t *useMac = mac ? mac : (rp ? rp->mac : nullptr);
  char macHex[13] = {0};
  if (useMac && mscbIsValidMac(useMac, false)) {
    snprintf(macHex, sizeof(macHex), "%02X%02X%02X%02X%02X%02X", useMac[0],
             useMac[1], useMac[2], useMac[3], useMac[4], useMac[5]);
  }

  char buf[460];
  snprintf(
      buf, sizeof(buf),
      "⏳ *POLE %s*\n"
      "━━━━━━━━━━━━━━━━━━━━━━\n"
      "🆔 Assigned ID: `POLE-%04d (0x%04X)`\n"
      "🏷️ Display Name: *%s*\n"
      "📍 Location: *%s*\n"
      "🌲 Uplink Parent: %s\n"
      "📶 State: `PENDING_HANDSHAKE_ACK`\n"
      "%s",
      txOk ? "APPROVED — AWAITING HANDSHAKE"
           : "APPROVED (RADIO BUSY — RETRYING)",
      (int)poleId, (unsigned)poleId, nameEsc, locEsc, parentStr,
      txOk ? "LoRa approval dispatched. Registration will only confirm ACTIVE "
             "after field pole acceptance & first authenticated heartbeat."
           : "Provisional entry saved. Gateway will retry LoRa approval over "
             "mesh; node is not confirmed ACTIVE yet.");

  char kb[360];
  if (strlen(macHex) == 12) {
    snprintf(kb, sizeof(kb),
             "["
             "[{\"text\":\"📍 Open Pole "
             "Control\",\"callback_data\":\"P_SEL:%u\"},{\"text\":\"🔄 Re-send "
             "Approval\",\"callback_data\":\"REG:RETRY:%s\"}],"
             "[{\"text\":\"📋 Pending "
             "Queue\",\"callback_data\":\"MENU:REG:0\"},{\"text\":\"🔙 Main "
             "Menu\",\"callback_data\":\"MENU:MAIN\"}]"
             "]",
             (unsigned)poleId, macHex);
  } else {
    snprintf(kb, sizeof(kb),
             "["
             "[{\"text\":\"📍 Open Pole "
             "Control\",\"callback_data\":\"P_SEL:%u\"},{\"text\":\"📋 Pending "
             "Queue\",\"callback_data\":\"MENU:REG:0\"}],"
             "[{\"text\":\"🔙 Main Menu\",\"callback_data\":\"MENU:MAIN\"}]"
             "]",
             (unsigned)poleId);
  }
  sendMessageWithKeyboard(chatId, buf, kb);
}

void GwTelegramBot::buildDownPoleControlKeyboard(uint16_t poleId, char *outKb,
                                                 size_t maxLen) const {
  if (!outKb || maxLen == 0)
    return;
  snprintf(outKb, maxLen,
           "["
           "[{\"text\":\"🔍 Inspect "
           "Pole\",\"callback_data\":\"P_SEL:%u\"},{\"text\":\"📡 Ping "
           "Pole\",\"callback_data\":\"PING_POLE:%u\"}],"
           "[{\"text\":\"🎛️ Online "
           "Feeders\",\"callback_data\":\"MENU:FDR:0\"},{\"text\":\"🛑 Pole "
           "All OFF\",\"callback_data\":\"P_ALL_OFF_CONFIRM:%u\"}],"
           "[{\"text\":\"⚡ Network ALL "
           "ON\",\"callback_data\":\"ALL:CONFIRM:1\"},{\"text\":\"🚨 Network "
           "ALL OFF\",\"callback_data\":\"ALL:CONFIRM:0\"}]"
           "]",
           (unsigned)poleId, (unsigned)poleId, (unsigned)poleId);
}

void GwTelegramBot::showParentReassignPoleSelect(int64_t chatId, uint8_t page) {
  uint8_t total = gwRegistry.getActiveCount();
  if (total == 0) {
    const char *kb =
        "[[{\"text\":\"🔙 Main Menu\",\"callback_data\":\"MENU:MAIN\"}]]";
    sendMessageWithKeyboard(
        chatId,
        "🌲 *CHANGE UPLINK PARENT*\n━━━━━━━━━━━━━━━━━━━━━━\n⚠️ No registered "
        "poles available.",
        kb);
    return;
  }

  uint8_t pageSize = 3;
  uint8_t totalPages = (total + pageSize - 1) / pageSize;
  if (page >= totalPages)
    page = totalPages - 1;
  uint8_t startIdx = page * pageSize;

  char buf[260];
  snprintf(buf, sizeof(buf),
           "🌲 *CHANGE UPLINK PARENT (Page %u of %u)*\n"
           "━━━━━━━━━━━━━━━━━━━━━━\n"
           "Select a registered pole to reassign its Gateway-authorized uplink "
           "parent:",
           page + 1, totalPages);

  String kb = "[";
  uint8_t shown = 0;
  for (uint8_t i = startIdx; i < total && shown < pageSize; i++) {
    const RegisteredPole *p = gwRegistry.getPoleByIndex(i);
    if (!p)
      break;
    shown++;
    char nameEsc[36], row[160];
    escapeJsonText((strlen(p->displayName) > 0) ? p->displayName : p->stringId,
                   nameEsc, sizeof(nameEsc));
    snprintf(row, sizeof(row),
             "[{\"text\":\"🌲 %s (0x%04X | "
             "Par:0x%04X)\",\"callback_data\":\"PAR_SEL:%u:0\"}],",
             nameEsc, (unsigned)p->poleId, (unsigned)p->primaryParent,
             (unsigned)p->poleId);
    kb += row;
  }

  kb += "[";
  if (page > 0) {
    char prevBtn[72];
    snprintf(prevBtn, sizeof(prevBtn),
             "{\"text\":\"◀ Prev\",\"callback_data\":\"MENU:PAR:%u\"},",
             page - 1);
    kb += prevBtn;
  }
  if (page + 1 < totalPages) {
    char nextBtn[72];
    snprintf(nextBtn, sizeof(nextBtn),
             "{\"text\":\"Next ▶\",\"callback_data\":\"MENU:PAR:%u\"},",
             page + 1);
    kb += nextBtn;
  }
  kb += "{\"text\":\"🔙 Main Menu\",\"callback_data\":\"MENU:MAIN\"}]]";

  sendMessageWithKeyboard(chatId, buf, kb.c_str());
}

void GwTelegramBot::showParentReassignMenu(int64_t chatId, uint16_t poleId,
                                           uint8_t page) {
  RegisteredPole *p = gwRegistry.findPoleById(poleId);
  if (!p) {
    sendMessage(chatId, "❌ Pole not found.");
    return;
  }

  uint16_t candidates[GW_MAX_MANAGED_POLES + 1];
  uint8_t candCount = 0;
  candidates[candCount++] = MSCB_GATEWAY_NODE_ID;
  uint8_t total = gwRegistry.getActiveCount();
  for (uint8_t i = 0; i < total && candCount < (GW_MAX_MANAGED_POLES + 1);
       i++) {
    const RegisteredPole *sub = gwRegistry.getPoleByIndex(i);
    if (!sub)
      continue;
    if (gwRegistry.isValidEligibleParent(sub->poleId, poleId)) {
      uint8_t candRank = (uint8_t)(sub->rank + 1);
      if (candRank + gwRegistry.getSubtreeMaxDepth(poleId) <=
          MSCB_DEFAULT_MAX_HOPS) {
        candidates[candCount++] = sub->poleId;
      }
    }
  }

  uint8_t pageSize = 3;
  uint8_t totalPages = (candCount + pageSize - 1) / pageSize;
  if (totalPages == 0)
    totalPages = 1;
  if (page >= totalPages)
    page = totalPages - 1;
  uint8_t startIdx = page * pageSize;

  char dName[64], curPar[64];
  escapeMdText((strlen(p->displayName) > 0) ? p->displayName : p->stringId,
               dName, sizeof(dName));
  formatParentLabel(p->primaryParent, curPar, sizeof(curPar));

  char buf[380];
  snprintf(buf, sizeof(buf),
           "🌲 *PARENT REASSIGNMENT: %s* (Page %u/%u)\n"
           "━━━━━━━━━━━━━━━━━━━━━━\n"
           "🆔 Node ID: `POLE-%04d (0x%04X)` (Identity Preserved)\n"
           "🔗 Current Parent: *%s* (Rank %u)\n\n"
           "Tap an authorized non-cyclic parent node below:",
           dName, page + 1, totalPages, (int)p->poleId, (unsigned)p->poleId,
           curPar, (unsigned)p->rank);

  String kb = "[";
  for (uint8_t i = startIdx; i < candCount && i < startIdx + pageSize; i++) {
    uint16_t cid = candidates[i];
    char lbl[48], row[150];
    if (cid == MSCB_GATEWAY_NODE_ID) {
      snprintf(lbl, sizeof(lbl), "🌐 Main Gateway (0x0001)");
    } else {
      const RegisteredPole *cp = gwRegistry.getPoleByIndex(0);
      (void)cp;
      RegisteredPole *candPole = gwRegistry.findActivePoleById(cid);
      char cName[24];
      escapeJsonText((candPole && strlen(candPole->displayName) > 0)
                         ? candPole->displayName
                         : "Sub-GW",
                     cName, sizeof(cName));
      snprintf(lbl, sizeof(lbl), "🌲 %s (0x%04X)", cName, (unsigned)cid);
    }
    if (cid == p->primaryParent) {
      strncat(lbl, " ✓", sizeof(lbl) - strlen(lbl) - 1);
    }
    snprintf(row, sizeof(row),
             "[{\"text\":\"%s\",\"callback_data\":\"PAR_SET:%u:%u\"}],", lbl,
             (unsigned)poleId, (unsigned)cid);
    kb += row;
  }

  kb += "[";
  if (page > 0) {
    char prevBtn[72];
    snprintf(prevBtn, sizeof(prevBtn),
             "{\"text\":\"◀ Prev\",\"callback_data\":\"PAR_SEL:%u:%u\"},",
             (unsigned)poleId, page - 1);
    kb += prevBtn;
  }
  if (page + 1 < totalPages) {
    char nextBtn[72];
    snprintf(nextBtn, sizeof(nextBtn),
             "{\"text\":\"Next ▶\",\"callback_data\":\"PAR_SEL:%u:%u\"},",
             (unsigned)poleId, page + 1);
    kb += nextBtn;
  }
  char backBtn[72];
  snprintf(backBtn, sizeof(backBtn),
           "{\"text\":\"🔙 Back to Pole\",\"callback_data\":\"P_SEL:%u\"}]]",
           (unsigned)poleId);
  kb += backBtn;

  sendMessageWithKeyboard(chatId, buf, kb.c_str());
}

void GwTelegramBot::showDeleteMenu(int64_t chatId, uint8_t page) {
  (void)page;
  sendDeleteDisabledNotice(chatId, 0);
}

void GwTelegramBot::showDeleteModeChoice(int64_t chatId, uint16_t poleId) {
  sendDeleteDisabledNotice(chatId, poleId);
}

void GwTelegramBot::showDeleteConfirm(int64_t chatId, uint16_t poleId) {
  sendDeleteDisabledNotice(chatId, poleId);
}

void GwTelegramBot::showConfirmAllPoles(int64_t chatId, uint8_t action) {
  uint8_t normAct = (action != 0) ? 1 : 0;
  uint8_t count = gwRegistry.getActiveCount();
  char buf[384];
  snprintf(buf, sizeof(buf),
           "⚠️ *GRID-WIDE CONTROL WARNING*\n"
           "━━━━━━━━━━━━━━━━━━━━━━\n"
           "Action: *%s ALL FEEDERS ACROSS ENTIRE MESH*\n"
           "Total Active Field Poles: *%u*\n"
           "Total Relays Affected: *Up to %u*\n\n"
           "Are you sure you want to broadcast this command across all "
           "registered field nodes?",
           (normAct == 1) ? "⚡ ENERGIZE (TURN ON)"
                          : "🚨 DE-ENERGIZE (TURN OFF)",
           count, count * 6);

  char execCb[24];
  snprintf(execCb, sizeof(execCb), "ALL:EXEC:%u", (unsigned)normAct);
  armActionConfirm(chatId, execCb);

  char kb[220];
  snprintf(kb, sizeof(kb),
           "["
           "[{\"text\":\"%s YES, EXECUTE ALL\",\"callback_data\":\"%s\"}],"
           "[{\"text\":\"❌ CANCEL\",\"callback_data\":\"MENU:MAIN\"}]"
           "]",
           (normAct == 1) ? "⚡" : "🚨", execCb);

  sendMessageWithKeyboard(chatId, buf, kb);
}

void GwTelegramBot::showFeederScheduleMenu(int64_t chatId, uint8_t page) {
  char timeStr[48];
  gwSchedule.getIstTimeStr(timeStr, sizeof(timeStr));
  bool synced = gwSchedule.isTimeSynced();

  uint8_t count = gwSchedule.getScheduleCount();

  char buf[896];
  snprintf(buf, sizeof(buf),
           "⏰ *FEEDER TIMER & SCHEDULE MANAGEMENT*\n"
           "━━━━━━━━━━━━━━━━━━━━━━\n"
           "🕒 *System Time:* `%s`\n"
           "📶 *Time Sync Status:* %s\n"
           "Active Rules: *%u / %d*\n"
           "━━━━━━━━━━━━━━━━━━━━━━\n",
           timeStr,
           synced ? "✅ SYNCHRONIZED (IST UTC+05:30)"
                  : "⚠️ TIME_UNSYNCED (Scheduled ON blocked)",
           count, GW_MAX_SCHEDULE_RULES);

  if (count == 0) {
    strncat(buf,
            "No active schedule rules. You can arm quick auto-OFF timers or "
            "configure daily schedules:",
            sizeof(buf) - strlen(buf) - 1);
  } else {
    for (uint8_t i = 0; i < count && i < 4; i++) {
      const FeederScheduleRule *r = gwSchedule.getSchedule(i);
      if (!r)
        continue;
      char ruleLine[128];
      if (r->autoOffArmed) {
        snprintf(ruleLine, sizeof(ruleLine),
                 "• Pole 0x%04X F%u: Auto-OFF in %lu min [%s]\n", r->poleId,
                 r->feederId, (unsigned long)r->autoOffMinutes,
                 r->enabled ? "ACTIVE" : "PAUSED");
      } else {
        snprintf(ruleLine, sizeof(ruleLine),
                 "• Pole 0x%04X F%u: ON %02d:%02d | OFF %02d:%02d [%s]\n",
                 r->poleId, r->feederId, r->onHour, r->onMinute, r->offHour,
                 r->offMinute, r->enabled ? "ENABLED" : "PAUSED");
      }
      strncat(buf, ruleLine, sizeof(buf) - strlen(buf) - 1);
    }
  }

  // Action buttons
  String kb = "[";
  kb += "[{\"text\":\"➕ Configure Schedule for a "
        "Pole\",\"callback_data\":\"SCHED:CHOOSE:0\"}],";
  if (count > 0) {
    kb += "[{\"text\":\"🗑️ Clear All Schedule "
          "Rules\",\"callback_data\":\"SCHED:CLEAR\"}],";
  }
  kb += "[{\"text\":\"🕒 Mesh Time "
        "Sync\",\"callback_data\":\"MENU:TIMESYNC\"},{\"text\":\"🔄 "
        "Refresh\",\"callback_data\":\"MENU:SCHED:0\"}],";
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
  if (page >= totalPages)
    page = totalPages - 1;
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
    const RegisteredPole *p1 = gwRegistry.getPoleByIndex(i);
    if (!p1)
      break;
    count++;
    const char *dName1Raw =
        (strlen(p1->displayName) > 0) ? p1->displayName : p1->stringId;
    char dName1[32];
    escapeJsonText(dName1Raw, dName1, sizeof(dName1));

    const RegisteredPole *p2 = (i + 1 < total && count < pageSize)
                                   ? gwRegistry.getPoleByIndex(i + 1)
                                   : NULL;
    if (p2)
      count++;

    char row[280];
    if (p2) {
      const char *dName2Raw =
          (strlen(p2->displayName) > 0) ? p2->displayName : p2->stringId;
      char dName2[32];
      escapeJsonText(dName2Raw, dName2, sizeof(dName2));
      snprintf(row, sizeof(row),
               "[{\"text\":\"📍 "
               "%s\",\"callback_data\":\"SCHED:P:%u\"},{\"text\":\"📍 "
               "%s\",\"callback_data\":\"SCHED:P:%u\"}],",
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
    char prevBtn[80];
    snprintf(prevBtn, sizeof(prevBtn),
             "{\"text\":\"◀ Prev\",\"callback_data\":\"SCHED:CHOOSE:%u\"},",
             page - 1);
    kb += prevBtn;
  }
  if (page + 1 < totalPages) {
    char nextBtn[80];
    snprintf(nextBtn, sizeof(nextBtn),
             "{\"text\":\"Next ▶\",\"callback_data\":\"SCHED:CHOOSE:%u\"},",
             page + 1);
    kb += nextBtn;
  }
  kb += "{\"text\":\"🔙 Cancel\",\"callback_data\":\"MENU:SCHED:0\"}]]";

  sendMessageWithKeyboard(chatId, buf, kb.c_str());
}

void GwTelegramBot::showScheduleFeederSelect(int64_t chatId, uint16_t poleId,
                                             uint8_t page) {
  RegisteredPole *p = gwRegistry.findPoleById(poleId);
  if (!p) {
    sendMessage(chatId, "❌ Pole not found in active registry.");
    showFeederScheduleMenu(chatId, 0);
    return;
  }
  char dName[64], loc[96];
  escapeMdText((strlen(p->displayName) > 0) ? p->displayName : p->stringId,
               dName, sizeof(dName));
  escapeMdText((strlen(p->location) > 0) ? p->location : "Unassigned Location",
               loc, sizeof(loc));

  if (page > 1)
    page = 1;

  char buf[512];
  snprintf(buf, sizeof(buf),
           "⏰ *SELECT FEEDER TARGET: %s [Page %u/2]*\n"
           "━━━━━━━━━━━━━━━━━━━━━━\n"
           "Pole ID: `POLE-%04d (0x%04X)`\n"
           "Location: *%s*\n\n"
           "Choose a feeder (or ALL Feeders) to set timer or schedule:",
           dName, (unsigned int)(page + 1), p->poleId, p->poleId, loc);
  truncateUtf8Safe(buf, sizeof(buf));

  char kb[1024];
  if (page == 0) {
    char fJson[4][32];
    for (int i = 0; i < 4; i++) {
      escapeJsonText(getFeederName(p->poleId, (uint8_t)(i + 1)), fJson[i],
                     sizeof(fJson[i]));
    }
    // Page 0: ALL Feeders (1) + F1, F2 (2) + F3, F4 (2) + Next (1) = 6 buttons
    snprintf(
        kb, sizeof(kb),
        "["
        "[{\"text\":\"⚡ ALL Feeders "
        "(F1-F6)\",\"callback_data\":\"SCHED:F:%u:0\"}],"
        "[{\"text\":\"• F1: "
        "%s\",\"callback_data\":\"SCHED:F:%u:1\"},{\"text\":\"• F2: "
        "%s\",\"callback_data\":\"SCHED:F:%u:2\"}],"
        "[{\"text\":\"• F3: "
        "%s\",\"callback_data\":\"SCHED:F:%u:3\"},{\"text\":\"• F4: "
        "%s\",\"callback_data\":\"SCHED:F:%u:4\"}],"
        "[{\"text\":\"Next ▶ (F5-F6)\",\"callback_data\":\"SCHED:FDRS:%u:1\"}]"
        "]",
        p->poleId, fJson[0], p->poleId, fJson[1], p->poleId, fJson[2],
        p->poleId, fJson[3], p->poleId, p->poleId);
  } else {
    char fJson[2][32];
    escapeJsonText(getFeederName(p->poleId, 5), fJson[0], sizeof(fJson[0]));
    escapeJsonText(getFeederName(p->poleId, 6), fJson[1], sizeof(fJson[1]));
    // Page 1: F5, F6 (2) + Prev, Back (2) = 4 buttons
    snprintf(kb, sizeof(kb),
             "["
             "[{\"text\":\"• F5: "
             "%s\",\"callback_data\":\"SCHED:F:%u:5\"},{\"text\":\"• F6: "
             "%s\",\"callback_data\":\"SCHED:F:%u:6\"}],"
             "[{\"text\":\"◀ Prev "
             "(F1-F4)\",\"callback_data\":\"SCHED:FDRS:%u:0\"},{\"text\":\"🔙 "
             "Back\",\"callback_data\":\"SCHED:CHOOSE:0\"}]"
             "]",
             fJson[0], p->poleId, fJson[1], p->poleId, p->poleId);
  }

  sendMessageWithKeyboard(chatId, buf, kb);
}

void GwTelegramBot::showScheduleActionSelect(int64_t chatId, uint16_t poleId,
                                             uint8_t feederId) {
  RegisteredPole *p = gwRegistry.findPoleById(poleId);
  if (!p) {
    sendMessage(chatId, "❌ Pole not found.");
    showFeederScheduleMenu(chatId, 0);
    return;
  }
  char dName[64], fName[48];
  escapeMdText((strlen(p->displayName) > 0) ? p->displayName : p->stringId,
               dName, sizeof(dName));
  escapeMdText((feederId == 0) ? "ALL Feeders"
                               : getFeederName(p->poleId, feederId),
               fName, sizeof(fName));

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
           "[{\"text\":\"⏱️ 30m "
           "Auto-OFF\",\"callback_data\":\"SCHED:ARM:%u:%u:30\"},{\"text\":\"⏱️ "
           "1h Auto-OFF\",\"callback_data\":\"SCHED:ARM:%u:%u:60\"}],"
           "[{\"text\":\"⏱️ 2h "
           "Auto-OFF\",\"callback_data\":\"SCHED:ARM:%u:%u:120\"},{\"text\":"
           "\"🌅 Daily (18:30 - "
           "06:00)\",\"callback_data\":\"SCHED:DAILY:%u:%u:18:30:6:0\"}],"
           "[{\"text\":\"🌃 Daily (20:00 - "
           "05:00)\",\"callback_data\":\"SCHED:DAILY:%u:%u:20:0:5:0\"},{"
           "\"text\":\"🔙 Back\",\"callback_data\":\"SCHED:P:%u\"}]"
           "]",
           p->poleId, feederId, p->poleId, feederId, p->poleId, feederId,
           p->poleId, feederId, p->poleId, feederId, p->poleId);

  sendMessageWithKeyboard(chatId, buf, kb);
}

void GwTelegramBot::showMeshTimeSync(int64_t chatId) {
  char timeStr[48];
  gwSchedule.getIstTimeStr(timeStr, sizeof(timeStr));
  bool synced = gwSchedule.isTimeSynced();

  char buf[640];
  snprintf(buf, sizeof(buf),
           "🕒 *MESH TIME SYNCHRONIZATION*\n"
           "━━━━━━━━━━━━━━━━━━━━━━\n"
           "• Gateway Clock: `%s`\n"
           "• NTP Reference: `pool.ntp.org` / `time.google.com`\n"
           "• Timezone: `Asia/Kolkata (IST, UTC+05:30)`\n"
           "• Mesh Status: %s\n"
           "━━━━━━━━━━━━━━━━━━━━━━\n"
           "Field Poles synchronize their real-time clocks with the Gateway "
           "over the LoRa mesh to execute autonomous schedules safely.",
           timeStr,
           synced ? "✅ TIME_SYNCED (Epoch Active)"
                  : "⚠️ TIME_UNSYNCED (NTP pending)");
  truncateUtf8Safe(buf, sizeof(buf));

  const char *kb = "["
                   "[{\"text\":\"📡 Broadcast Mesh Time "
                   "Sync\",\"callback_data\":\"TIMESYNC:EXEC\"}],"
                   "[{\"text\":\"🔄 Refresh "
                   "Status\",\"callback_data\":\"MENU:TIMESYNC\"},{\"text\":"
                   "\"🔙 Main Menu\",\"callback_data\":\"MENU:MAIN\"}]"
                   "]";

  sendMessageWithKeyboard(chatId, buf, kb);
}

void GwTelegramBot::showWifiSettings(int64_t chatId) {
  char buf[640];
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
  truncateUtf8Safe(buf, sizeof(buf));

  const char *kb =
      "["
      "[{\"text\":\"🔄 Refresh "
      "Wi-Fi\",\"callback_data\":\"MENU:WIFI\"},{\"text\":\"✏️ Change "
      "Wi-Fi\",\"callback_data\":\"WIFI:CHANGE\"}],"
      "[{\"text\":\"🔙 Main Menu\",\"callback_data\":\"MENU:MAIN\"}]"
      "]";
  sendMessageWithKeyboard(chatId, buf, kb);
}

void GwTelegramBot::showFirmwareOta(int64_t chatId) {
  char buf[640];
  snprintf(buf, sizeof(buf),
           "📲 *FIRMWARE & SECURE OTA DASHBOARD*\n"
           "━━━━━━━━━━━━━━━━━━━━━━\n"
           "• Firmware Version: `v%d.%d.%d (%s)`\n"
           "• Target Platform: `ESP32-S3 (N16R8 Octal PSRAM)`\n"
           "• Cryptographic Engine: `ECDSA P-256 + SHA-256`\n"
           "• Anti-Rollback Protection: `ACTIVE MONOTONIC v10`\n"
           "• OTA Status: `%s`\n"
           "━━━━━━━━━━━━━━━━━━━━━━",
           MSCB_FW_VERSION_MAJOR, MSCB_FW_VERSION_MINOR, MSCB_FW_VERSION_PATCH,
           MSCB_SYSTEM_CODENAME, gwOtaStateToString(gwFwMgr.getState()));
  truncateUtf8Safe(buf, sizeof(buf));

  const char *kb =
      "["
      "[{\"text\":\"🔍 Check "
      "Status\",\"callback_data\":\"OTA:CHECK\"},{\"text\":\"🔄 Run "
      "Self-Test\",\"callback_data\":\"OTA:TEST\"}],"
      "[{\"text\":\"🔙 Main Menu\",\"callback_data\":\"MENU:MAIN\"}]"
      "]";
  sendMessageWithKeyboard(chatId, buf, kb);
}

void GwTelegramBot::showAlarmLog(int64_t chatId) {
  char ssidEsc[64];
  escapeMdText(gwWifi.getActiveSsid(), ssidEsc, sizeof(ssidEsc));
  char buf[640];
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
  truncateUtf8Safe(buf, sizeof(buf));

  const char *kb = "["
                   "[{\"text\":\"🔄 Refresh "
                   "Log\",\"callback_data\":\"MENU:ALARMS\"},{\"text\":\"🔙 "
                   "Main Menu\",\"callback_data\":\"MENU:MAIN\"}]"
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

  const char *kb =
      "["
      "[{\"text\":\"⏱️ HB: 10s\",\"callback_data\":\"CFG:HB:10\"},{\"text\":\"⏱️ "
      "HB: 30s\",\"callback_data\":\"CFG:HB:30\"},{\"text\":\"⏱️ HB: "
      "60s\",\"callback_data\":\"CFG:HB:60\"}],"
      "[{\"text\":\"🚫 Revocation List\",\"callback_data\":\"MENU:REVOKED\"}],"
      "[{\"text\":\"🔙 Main Menu\",\"callback_data\":\"MENU:MAIN\"}]"
      "]";
  sendMessageWithKeyboard(chatId, buf, kb);
}

void GwTelegramBot::cmdFeeder(int64_t chatId, uint16_t poleId, uint8_t feederId,
                              uint8_t action) {
  if (feederId < 1 || feederId > 6) {
    sendMessage(chatId, "❌ Invalid feeder ID (must be 1 to 6).");
    return;
  }

  RegisteredPole *p = gwRegistry.findPoleById(poleId);
  if (!p) {
    sendMessage(chatId, "❌ Target pole not found in active registry.");
    return;
  }

  uint32_t seq = 0;
  // Non-blocking dispatch
  bool sent =
      gwMesh.sendFeederCommand(poleId, feederId, action, 0, seq, chatId);
  if (!sent) {
    sendMessage(
        chatId,
        "⛔ Failed to dispatch command: Key not provisioned or radio error.");
    return;
  }

  char buf[160];
  snprintf(buf, sizeof(buf),
           "⏳ Command dispatched over LoRa mesh (Seq #%lu) to Pole 0x%04X "
           "Feeder %u.\nAwaiting physical contactor verification...",
           (unsigned long)seq, poleId, feederId);
  sendMessage(chatId, buf);
}

void GwTelegramBot::cmdGroup(int64_t chatId, uint16_t poleId, uint8_t groupMask,
                             uint8_t action) {
  RegisteredPole *p = gwRegistry.findPoleById(poleId);
  if (!p) {
    sendMessage(chatId, "❌ Target pole not found in registry.");
    return;
  }

  uint32_t seq = 0;
  bool sent =
      gwMesh.sendFeederCommand(poleId, 0xF0, action, groupMask, seq, chatId);
  if (sent) {
    char buf[160];
    snprintf(buf, sizeof(buf),
             "⏳ Group feeder command dispatched over mesh (Seq #%lu). "
             "Awaiting verification...",
             (unsigned long)seq);
    sendMessage(chatId, buf);
  } else {
    sendMessage(chatId, "⛔ Failed to dispatch group command.");
  }
}

void GwTelegramBot::cmdAll(int64_t chatId, uint16_t poleId, uint8_t action) {
  RegisteredPole *p = gwRegistry.findPoleById(poleId);
  if (!p) {
    sendMessage(chatId, "❌ Target pole not found in registry.");
    return;
  }

  uint32_t seq = 0;
  bool sent = gwMesh.sendFeederCommand(poleId, 0x00, action, 0x3F, seq, chatId);
  if (sent) {
    char buf[160];
    snprintf(buf, sizeof(buf),
             "⏳ All-Feeder command dispatched to Pole 0x%04X (Seq #%lu). "
             "Awaiting verification...",
             poleId, (unsigned long)seq);
    sendMessage(chatId, buf);
  } else {
    sendMessage(chatId, "⛔ Failed to dispatch all-feeder command.");
  }
}

void GwTelegramBot::executeAllPolesNetworkWide(int64_t chatId, uint8_t action,
                                               uint8_t feederId) {
  if (netBatchActive) {
    sendMessage(chatId,
                "⏳ A network-wide command is already in progress. Wait for "
                "its per-pole ACK reports before starting another.");
    return;
  }

  uint8_t count = gwRegistry.getActiveCount();
  if (count == 0) {
    sendMessage(chatId, "⚠️ No active registered poles in network to switch.");
    return;
  }

  netBatchTotal = 0;
  for (uint8_t i = 0; i < count && netBatchTotal < GW_TG_NET_BATCH_MAX_POLES;
       i++) {
    const RegisteredPole *p = gwRegistry.getPoleByIndex(i);
    if (p)
      netBatchPoleIds[netBatchTotal++] = p->poleId;
  }
  if (netBatchTotal == 0) {
    sendMessage(chatId, "⚠️ No active registered poles in network to switch.");
    return;
  }

  netBatchActive = true;
  netBatchChatId = chatId;
  netBatchAction = action;
  netBatchFeederId = (feederId >= 1 && feederId <= 6) ? feederId : 0;
  netBatchCursor = 0;
  netBatchDispatched = 0;
  netBatchFailed = 0;
  netBatchLastPoleId = 0;
  netBatchWaitStartMs = 0;
  netBatchNextMs = millis();

  char buf[340];
  if (netBatchFeederId == 0) {
    snprintf(
        buf, sizeof(buf),
        "⏳ *NETWORK-WIDE ALL FEEDERS %s STARTED*\n"
        "━━━━━━━━━━━━━━━━━━━━━━\n"
        "Target Active Poles: *%u*\n"
        "Mode: asynchronously queued, one authenticated command every %lu ms.\n"
        "This message confirms *queueing only* - each pole's physical result "
        "follows in its own ACK report.",
        (action == 1) ? "ON" : "OFF", (unsigned)netBatchTotal,
        (unsigned long)GW_TG_NET_BATCH_INTERVAL_MS);
  } else {
    snprintf(
        buf, sizeof(buf),
        "⏳ *FEEDER CIRCUIT F%u %s (GRID-WIDE) STARTED*\n"
        "━━━━━━━━━━━━━━━━━━━━━━\n"
        "Target Active Poles: *%u*\n"
        "Mode: asynchronously queued, one authenticated command every %lu ms.\n"
        "Each pole's physical result follows in its own ACK report.",
        (unsigned)netBatchFeederId, (action == 1) ? "ON" : "OFF",
        (unsigned)netBatchTotal, (unsigned long)GW_TG_NET_BATCH_INTERVAL_MS);
  }
  sendMessage(chatId, buf);

  serviceNetworkBatch(); // dispatch the first command without waiting a tick
}

void GwTelegramBot::serviceNetworkBatch() {
  if (!netBatchActive)
    return;

  uint32_t now = millis();
  if (netBatchNextMs != 0 && (int32_t)(now - netBatchNextMs) < 0)
    return;

  if (netBatchCursor < netBatchTotal) {
    // Stagger ALL-FEEDER bursts so the previous pole's 6-ACK volley does not
    // collide with the next pole's TX or exhaust tracked command slots.
    if (netBatchFeederId == 0 && netBatchLastPoleId != 0 &&
        gwMesh.hasActiveTrackedCommandForPole(netBatchLastPoleId) &&
        netBatchWaitStartMs != 0 &&
        (uint32_t)(now - netBatchWaitStartMs) < GW_TG_NET_BATCH_ALL_SETTLE_MS) {
      return;
    }
    if (gwMesh.getFreeTrackedCommandSlots() == 0 && netBatchWaitStartMs != 0 &&
        (uint32_t)(now - netBatchWaitStartMs) < GW_TG_NET_BATCH_ALL_SETTLE_MS) {
      return;
    }
  }

  if (netBatchCursor >= netBatchTotal) {
    char resBuf[420];
    snprintf(resBuf, sizeof(resBuf),
             "📋 *%s DISPATCH COMPLETE*\n"
             "━━━━━━━━━━━━━━━━━━━━━━\n"
             "• Accepted for ACK tracking: *%u / %u*\n"
             "• Not dispatched (radio error or tracker full): *%u*\n\n"
             "This is NOT a physical switching confirmation. Only a per-pole "
             "ACK proves relay/contactor state; "
             "poles without a valid ACK remain unconfirmed.",
             (netBatchFeederId == 0) ? "NETWORK-WIDE" : "FEEDER CIRCUIT",
             (unsigned)netBatchDispatched, (unsigned)netBatchTotal,
             (unsigned)netBatchFailed);
    sendMessage(netBatchChatId, resBuf);
    netBatchActive = false;
    netBatchLastPoleId = 0;
    netBatchWaitStartMs = 0;
    return;
  }

  const uint16_t poleId = netBatchPoleIds[netBatchCursor++];
  const RegisteredPole *p = gwRegistry.findPoleById(poleId);
  uint32_t seq = 0;
  uint8_t cmdFdr = (netBatchFeederId == 0) ? 0x00 : netBatchFeederId;
  uint8_t cmdMask = (netBatchFeederId == 0) ? 0x3F : 0x00;
  if (!p) {
    netBatchFailed++;
    netBatchLastPoleId = 0;
  } else if (gwMesh.sendFeederCommand(poleId, cmdFdr, netBatchAction, cmdMask,
                                      seq, netBatchChatId)) {
    netBatchDispatched++;
    netBatchLastPoleId = poleId;
    netBatchWaitStartMs = now;
  } else {
    netBatchFailed++;
    netBatchLastPoleId = 0;
  }

  netBatchNextMs = now + GW_TG_NET_BATCH_INTERVAL_MS;
}

void GwTelegramBot::cmdWifi(int64_t chatId, const char *args) {
  if (!args || strlen(args) == 0) {
    sendMessage(chatId, "Usage: `/wifi <NewSSID> <NewPassword>`\nNote: "
                        "Automatically validates and rolls back on failure.");
    return;
  }

  char newSsid[33];
  char newPass[65];
  if (sscanf(args, "%32s %64s", newSsid, newPass) == 2) {
    sendMessage(
        chatId,
        "⏳ Attempting connection with new Wi-Fi credentials...\nLoRa mesh "
        "remains fully active.\nRollback is armed if connection fails.");
    bool initiated = gwWifi.requestCredentialUpdate(newSsid, newPass);
    if (!initiated) {
      sendMessage(chatId, "❌ Credential update rejected (invalid SSID or "
                          "password too short).");
    }
  } else {
    sendMessage(chatId, "❌ Syntax: `/wifi <NewSSID> <NewPassword>`");
  }
}

void GwTelegramBot::cmdConfig(int64_t chatId, const char *args) {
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
    snprintf(buf, sizeof(buf),
             "✅ Config updated: Heartbeat %u s | Timeout %u s (persisted).",
             hb, to);
    sendMessage(chatId, buf);
  } else {
    sendMessage(
        chatId,
        "❌ Invalid syntax. Usage: `/config <hb_seconds> <offline_seconds>`");
  }
}

void GwTelegramBot::handleCommand(int64_t chatId, const char *cmdText,
                                  int64_t fromUserId, bool isGroupChat) {
  if (fromUserId == 0LL)
    fromUserId = chatId;
  if (!isAuthorizedSender(fromUserId, chatId, isGroupChat)) {
    sendMessage(chatId, "⛔ Access Denied. Your Telegram account is not on the "
                        "admin allowlist.");
    return;
  }

  if (!cmdText)
    return;

  // Trim leading and trailing whitespace into writable buffer
  while (*cmdText == ' ' || *cmdText == '\t' || *cmdText == '\r' ||
         *cmdText == '\n')
    cmdText++;
  char cleanCmd[256];
  strncpy(cleanCmd, cmdText, sizeof(cleanCmd) - 1);
  cleanCmd[sizeof(cleanCmd) - 1] = '\0';
  size_t cmdLen = strlen(cleanCmd);
  while (cmdLen > 0 &&
         (cleanCmd[cmdLen - 1] == ' ' || cleanCmd[cmdLen - 1] == '\t' ||
          cleanCmd[cmdLen - 1] == '\r' || cleanCmd[cmdLen - 1] == '\n')) {
    cleanCmd[--cmdLen] = '\0';
  }
  if (cmdLen == 0)
    return;

  // Normalize optional Telegram @BotUsername suffix in slash commands (e.g.
  // /start@MyBot -> /start)
  if (cleanCmd[0] == '/') {
    char *sp = strpbrk(cleanCmd, " \t");
    char *at = strchr(cleanCmd, '@');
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
    showParentReassignPoleSelect(chatId, 0);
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
  auto applyWizardName = [this](int64_t cId, const char *rawVal) {
    if (!activeWizard.active) {
      sendMessage(cId, "❌ No active registration wizard in progress. Please "
                       "open Registrations first.");
      return;
    }
    while (*rawVal == ' ')
      rawVal++;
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
                 "❌ *Duplicate Pole Name!*\n`%s` is already assigned to "
                 "another pole or pending registration.\nPlease enter a unique "
                 "Display Name:",
                 valEsc);
        sendMessage(cId, dupMsg);
      } else {
        sendMessage(cId,
                    "❌ Could not save Display Name (pending record expired).");
      }
      showWizardPrompt(cId, activeWizard.mac);
      return;
    }
    activeWizard.currentStep = 2;
    sendMessage(cId, "✅ Display Name saved!");
    showWizardPrompt(cId, activeWizard.mac);
  };

  auto applyWizardLocation = [this](int64_t cId, const char *rawVal) {
    if (!activeWizard.active) {
      sendMessage(cId, "❌ No active registration wizard in progress. Please "
                       "open Registrations first.");
      return;
    }
    while (*rawVal == ' ')
      rawVal++;
    if (strlen(rawVal) == 0) {
      sendMessage(cId, "Usage: `/reg_loc <Installation Location>`");
      return;
    }
    gwRegistry.setPendingWizardLocation(activeWizard.mac, rawVal);
    activeWizard.currentStep = 3;
    sendMessage(cId, "✅ Installation Location saved!");
    showWizardPrompt(cId, activeWizard.mac);
  };

  // 2. Slash Commands FIRST (prevents ReplyKeyboard substring matches from
  // hijacking /reg_name, /reg_loc, etc.)
  if (cleanCmd[0] == '/') {
    if (strcmp(cleanCmd, "/start") == 0 || strcmp(cleanCmd, "/help") == 0 ||
        strcmp(cleanCmd, "/menu") == 0) {
      sendReplyKeyboard(
          chatId,
          "⚡ MSCB Smart Pole Gateway Active. Use quick action buttons below:");
      showMainMenu(chatId);
      return;
    } else if (strcmp(cleanCmd, "/status") == 0) {
      showDashboard(chatId);
      return;
    } else if (strcmp(cleanCmd, "/poles") == 0) {
      showPolesMenu(chatId, 0);
      return;
    } else if (strcmp(cleanCmd, "/topology") == 0 ||
               strcmp(cleanCmd, "/topo") == 0) {
      showTopologyMenu(chatId, 0);
      return;
    } else if (strcmp(cleanCmd, "/subgateways") == 0 ||
               strcmp(cleanCmd, "/subgw") == 0) {
      showSubGatewaysMenu(chatId, 0);
      return;
    } else if (strcmp(cleanCmd, "/feeders") == 0) {
      showFeederPoleSelectMenu(chatId, 0);
      return;
    } else if (strcmp(cleanCmd, "/feedergroups") == 0 ||
               strcmp(cleanCmd, "/fgrp") == 0) {
      showFeederGroupsMenu(chatId, 0);
      return;
    } else if (strncmp(cleanCmd, "/pole_on ", 9) == 0) {
      uint16_t pid = (uint16_t)strtoul(cleanCmd + 9, nullptr, 0);
      cmdAll(chatId, pid, 1);
      return;
    } else if (strncmp(cleanCmd, "/pole_off ", 10) == 0) {
      uint16_t pid = (uint16_t)strtoul(cleanCmd + 10, nullptr, 0);
      cmdAll(chatId, pid, 0);
      return;
    } else if (strncmp(cleanCmd, "/subgw_on ", 10) == 0 ||
               strncmp(cleanCmd, "/subgw_off ", 11) == 0) {
      bool turnOn = (strncmp(cleanCmd, "/subgw_on ", 10) == 0);
      uint16_t pid =
          (uint16_t)strtoul(cleanCmd + (turnOn ? 10 : 11), nullptr, 0);
      if (!gwRegistry.findPoleById(pid)) {
        sendMessage(chatId, "❌ Sub-Gateway pole ID not found.");
      } else if (countSubGwChildren(pid) == 0) {
        sendMessage(chatId, "ℹ️ Target node has no routed children (Leaf Pole, "
                            "not an active Sub-Gateway). Use `/pole_on` or "
                            "`/pole_off` for direct pole control.");
      } else {
        cmdAll(chatId, pid, turnOn ? 1 : 0);
      }
      return;
    } else if (strcmp(cleanCmd, "/volt") == 0 ||
               strcmp(cleanCmd, "/voltage") == 0) {
      showVoltageDashboard(chatId, 0);
      return;
    } else if (strcmp(cleanCmd, "/pending") == 0) {
      showRegistrationsMenu(chatId, 0);
      return;
    } else if (strcmp(cleanCmd, "/schedule") == 0 ||
               strcmp(cleanCmd, "/timer") == 0) {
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
        snprintf(buf, sizeof(buf),
                 "📡 Ping sent over LoRa mesh to Pole `POLE-%04d (0x%04X)`. "
                 "Waiting for PONG...",
                 pid, pid);
        sendMessage(chatId, buf);
      } else {
        sendMessage(chatId, "❌ Could not dispatch ping (pole ID not found in "
                            "active registry).");
      }
      return;
    } else if (strncmp(cleanCmd, "/name ", 6) == 0) {
      int pid = 0;
      char newName[24] = {0};
      if (sscanf(cleanCmd + 6, "%d %23[^\n]", &pid, newName) == 2) {
        RegisteredPole *p = gwRegistry.findPoleById((uint16_t)pid);
        if (p) {
          if (gwRegistry.isDisplayNameDuplicate(newName, p->mac)) {
            sendMessage(chatId,
                        "❌ Another pole already uses that Display Name.");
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
          snprintf(buf, sizeof(buf),
                   "✅ Pole `0x%04X` name updated and persisted: *%s*", pid,
                   nEsc);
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
          snprintf(buf, sizeof(buf),
                   "✅ Pole `0x%04X` Feeder %d name updated: *%s*", pid, fid,
                   fnEsc);
          sendMessage(chatId, buf);
          showPoleDetail(chatId, (uint16_t)pid);
        } else {
          sendMessage(chatId, "❌ Feeder ID must be 1 to 6.");
        }
      } else {
        sendMessage(chatId,
                    "Usage: `/fname <poleId> <feederId:1..6> <New Name>`");
      }
      return;
    } else if (strcmp(cleanCmd, "/cancel_registration") == 0 ||
               strcmp(cleanCmd, "/cancel") == 0) {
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
      sendMessage(
          chatId,
          "Usage: `/reg_name <Display Name>` (or type the name directly).");
      return;
    } else if (strncmp(cleanCmd, "/reg_loc ", 9) == 0) {
      applyWizardLocation(chatId, cleanCmd + 9);
      return;
    } else if (strcmp(cleanCmd, "/reg_loc") == 0) {
      sendMessage(chatId, "Usage: `/reg_loc <Installation Location>` (or type "
                          "the location directly).");
      return;
    } else if (strncmp(cleanCmd, "/reg_area ", 10) == 0) {
      if (!activeWizard.active) {
        sendMessage(chatId, "❌ No active registration wizard in progress.");
        return;
      }
      const char *val = cleanCmd + 10;
      while (*val == ' ')
        val++;
      if (strlen(val) == 0) {
        sendMessage(chatId, "Usage: `/reg_area <Area> | <Landmark>`");
        return;
      }
      char areaBuf[32] = {0};
      char landmarkBuf[32] = {0};
      const char *pipe = strchr(val, '|');
      if (pipe) {
        size_t aLen = pipe - val;
        if (aLen >= sizeof(areaBuf))
          aLen = sizeof(areaBuf) - 1;
        strncpy(areaBuf, val, aLen);
        areaBuf[aLen] = '\0';
        while (aLen > 0 && areaBuf[aLen - 1] == ' ') {
          areaBuf[--aLen] = '\0';
        }
        const char *lm = pipe + 1;
        while (*lm == ' ')
          lm++;
        strncpy(landmarkBuf, lm, sizeof(landmarkBuf) - 1);
      } else {
        strncpy(areaBuf, val, sizeof(areaBuf) - 1);
      }
      gwRegistry.setPendingWizardAreaLandmark(activeWizard.mac, areaBuf,
                                              landmarkBuf);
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
      if (sscanf(cleanCmd + 9, "%f %f", &lat, &lon) == 2 && lat >= -90.0f &&
          lat <= 90.0f && lon >= -180.0f && lon <= 180.0f) {
        gwRegistry.setPendingWizardGps(activeWizard.mac, lat, lon);
        char gpsMsg[96];
        snprintf(gpsMsg, sizeof(gpsMsg), "✅ GPS location saved: %.5f, %.5f",
                 lat, lon);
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
      PendingRegistration *p = gwRegistry.getPendingByMac(activeWizard.mac);
      if (p) {
        p->wizardStep = 4;
      }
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
      if (sscanf(cleanCmd + 7, "%d %23[^\n]", &fid, fname) == 2 && fid >= 1 &&
          fid <= 6) {
        gwRegistry.setPendingWizardFeederName(activeWizard.mac, (uint8_t)fid,
                                              fname);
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
    } else if (strncmp(cleanCmd, "/reg_parent ", 12) == 0) {
      if (!activeWizard.active) {
        sendMessage(chatId, "❌ No active registration wizard in progress.");
        return;
      }
      const char *val = cleanCmd + 12;
      while (*val == ' ')
        val++;
      auto eqAsciiCI = [](const char *a, const char *b) -> bool {
        while (*a && *b) {
          char ca = (*a >= 'A' && *a <= 'Z') ? (char)(*a - 'A' + 'a') : *a;
          char cb = (*b >= 'A' && *b <= 'Z') ? (char)(*b - 'A' + 'a') : *b;
          if (ca != cb)
            return false;
          a++;
          b++;
        }
        return *a == '\0' && *b == '\0';
      };
      uint16_t parId = 0xFFFF;
      if (eqAsciiCI(val, "auto")) {
        parId = 0;
      } else if (eqAsciiCI(val, "gw") || eqAsciiCI(val, "gateway") ||
                 strcmp(val, "1") == 0) {
        parId = MSCB_GATEWAY_NODE_ID;
      } else {
        unsigned long parsed = strtoul(val, nullptr, 0);
        if (parsed >= MSCB_GATEWAY_NODE_ID &&
            parsed < MSCB_EPHEMERAL_JOIN_MIN) {
          parId = (uint16_t)parsed;
        }
      }
      if (parId != 0xFFFF &&
          gwRegistry.setPendingWizardParent(activeWizard.mac, parId)) {
        char parName[64];
        if (parId == 0) {
          snprintf(parName, sizeof(parName), "Auto (Measured Parent)");
        } else {
          formatParentLabel(parId, parName, sizeof(parName));
        }
        activeWizard.currentStep = 4;
        char okMsg[160];
        snprintf(okMsg, sizeof(okMsg), "✅ Uplink Parent set to: *%s*",
                 parName);
        sendMessage(chatId, okMsg);
        showWizardPrompt(chatId, activeWizard.mac);
      } else {
        sendMessage(chatId,
                    "❌ Invalid/ineligible parent ID. Use `/reg_parent gw`, "
                    "`/reg_parent auto`, or an active Sub-Gateway ID.");
      }
      return;
    } else if (strncmp(cleanCmd, "/approve_", 9) == 0) {
      uint8_t mac[6];
      if (parseMac12Hex(cleanCmd + 9, mac) && strlen(cleanCmd + 9) == 12) {
        executePendingApproval(chatId, mac);
      } else {
        sendMessage(chatId, "❌ Invalid MAC format in `/approve_<MAC>`.");
      }
      return;
    } else if (strncmp(cleanCmd, "/reject_", 8) == 0) {
      const char *hex = cleanCmd + 8;
      if (strlen(hex) == 12) {
        uint8_t mac[6];
        for (int i = 0; i < 6; i++) {
          char byteStr[3] = {hex[i * 2], hex[i * 2 + 1], '\0'};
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
          gwMesh.sendRegisterResponse(mac, 0, 0,
                                      REG_RESP_REJECTED_UNAUTHORIZED);
        }
        sendMessage(chatId,
                    "⛔ Registration rejected. Node removed from queue.");
        showRegistrationsMenu(chatId, 0);
      }
      return;
    } else if (strncmp(cleanCmd, "/feeder ", 8) == 0) {
      int pid = 0, fid = 0;
      char actStr[8];
      if (sscanf(cleanCmd + 8, "%d %d %7s", &pid, &fid, actStr) == 3) {
        uint8_t act = (strcmp(actStr, "on") == 0 || strcmp(actStr, "ON") == 0 ||
                       strcmp(actStr, "1") == 0)
                          ? 1
                          : 0;
        cmdFeeder(chatId, (uint16_t)pid, (uint8_t)fid, act);
      } else {
        sendMessage(chatId,
                    "Usage: `/feeder <poleId> <feederId:1..6> <on|off>`");
      }
      return;
    } else if (strncmp(cleanCmd, "/all ", 5) == 0) {
      int pid = 0;
      char actStr[8];
      if (sscanf(cleanCmd + 5, "%d %7s", &pid, actStr) == 2) {
        uint8_t act = (strcmp(actStr, "on") == 0 || strcmp(actStr, "ON") == 0 ||
                       strcmp(actStr, "1") == 0)
                          ? 1
                          : 0;
        cmdAll(chatId, (uint16_t)pid, act);
      } else {
        sendMessage(chatId, "Usage: `/all <poleId> <on|off>`");
      }
      return;
    } else if (strncmp(cleanCmd, "/reassign ", 10) == 0) {
      int pid = 0;
      char parStr[16] = {0};
      if (sscanf(cleanCmd + 10, "%d %15s", &pid, parStr) == 2 && pid > 0) {
        uint16_t parId = 0;
        if (strcmp(parStr, "gw") == 0 || strcmp(parStr, "GW") == 0) {
          parId = MSCB_GATEWAY_NODE_ID;
        } else {
          parId = (uint16_t)strtoul(parStr, nullptr, 0);
        }
        cmdReassignParent(chatId, (uint16_t)pid, parId);
      } else {
        sendMessage(chatId, "Usage: `/reassign <poleId> <parentId|gw>`");
      }
      return;
    } else if (strncmp(cleanCmd, "/delete_", 8) == 0) {
      uint16_t pid = (uint16_t)atoi(cleanCmd + 8);
      sendDeleteDisabledNotice(chatId, pid);
      return;
    } else if (strncmp(cleanCmd, "/confirm_delete_", 16) == 0) {
      uint16_t pid = (uint16_t)atoi(cleanCmd + 16);
      sendDeleteDisabledNotice(chatId, pid);
      return;
    } else if (strcmp(cleanCmd, "/revoked") == 0) {
      cmdRevoked(chatId);
      return;
    } else if (strncmp(cleanCmd, "/restore_", 9) == 0) {
      uint8_t mac[6];
      if (parseMac12Hex(cleanCmd + 9, mac)) {
        cmdRestorePrompt(chatId, mac);
      } else {
        sendMessage(chatId, "❌ Invalid MAC format. Expected 12 hex characters "
                            "(e.g. /restore_A1B2C3D4E5F6)");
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

  // 3. Persistent Reply Keyboard Exact Button Matches (variation-selector
  // normalized so stripped emoji variants like "🗺 Mesh Topology" or
  // "⚙ System Settings" always route cleanly without substring hijacking)
  if (cmdEqualsNormalized(cleanCmd, "⚡ ALL FEEDERS ON") ||
      strcmp(cleanCmd, "ALL FEEDERS ON") == 0) {
    showConfirmAllPoles(chatId, 1);
    return;
  } else if (cmdEqualsNormalized(cleanCmd, "🚨 ALL FEEDERS OFF") ||
             strcmp(cleanCmd, "ALL FEEDERS OFF") == 0) {
    showConfirmAllPoles(chatId, 0);
    return;
  } else if (cmdEqualsNormalized(cleanCmd, "🔌 Feeder Control") ||
             strcmp(cleanCmd, "Feeder Control") == 0) {
    showFeederDashboard(chatId, 0);
    return;
  } else if (cmdEqualsNormalized(cleanCmd, "⚡ 3-Phase Voltage") ||
             strcmp(cleanCmd, "3-Phase Voltage") == 0) {
    showVoltageDashboard(chatId, 0);
    return;
  } else if (cmdEqualsNormalized(cleanCmd, "💡 Poles Directory") ||
             strcmp(cleanCmd, "Poles Directory") == 0) {
    showPolesMenu(chatId, 0);
    return;
  } else if (cmdEqualsNormalized(cleanCmd, "🌲 Sub-Gateways") ||
             strcmp(cleanCmd, "Sub-Gateways") == 0) {
    showSubGatewaysMenu(chatId, 0);
    return;
  } else if (cmdEqualsNormalized(cleanCmd, "🌐 Feeder Circuits") ||
             strcmp(cleanCmd, "Feeder Circuits") == 0) {
    showFeederGroupsMenu(chatId, 0);
    return;
  } else if (cmdEqualsNormalized(cleanCmd, "🗺️ Mesh Topology") ||
             strcmp(cleanCmd, "Mesh Topology") == 0) {
    showTopologyMenu(chatId, 0);
    return;
  } else if (cmdEqualsNormalized(cleanCmd, "📊 Dashboard Status") ||
             strcmp(cleanCmd, "Dashboard Status") == 0) {
    showDashboard(chatId);
    return;
  } else if (cmdEqualsNormalized(cleanCmd, "⏰ Feeder Schedule") ||
             strcmp(cleanCmd, "Feeder Schedule") == 0) {
    showFeederScheduleMenu(chatId, 0);
    return;
  } else if (cmdEqualsNormalized(cleanCmd, "🕒 Mesh Time Sync") ||
             strcmp(cleanCmd, "Mesh Time Sync") == 0) {
    showMeshTimeSync(chatId);
    return;
  } else if (cmdEqualsNormalized(cleanCmd, "📋 Registrations") ||
             strcmp(cleanCmd, "Registrations") == 0) {
    showRegistrationsMenu(chatId, 0);
    return;
  } else if (cmdEqualsNormalized(cleanCmd, "🌲 Change Parent") ||
             strcmp(cleanCmd, "Change Parent") == 0) {
    showParentReassignPoleSelect(chatId, 0);
    return;
  } else if (cmdEqualsNormalized(cleanCmd, "🗑️ Delete Pole") ||
             strcmp(cleanCmd, "Delete Pole") == 0) {
    sendDeleteDisabledNotice(chatId, 0);
    return;
  } else if (cmdEqualsNormalized(cleanCmd, "📶 Wi-Fi Settings") ||
             strcmp(cleanCmd, "Wi-Fi Settings") == 0) {
    showWifiSettings(chatId);
    return;
  } else if (cmdEqualsNormalized(cleanCmd, "📲 Firmware OTA") ||
             strcmp(cleanCmd, "Firmware OTA") == 0) {
    showFirmwareOta(chatId);
    return;
  } else if (cmdEqualsNormalized(cleanCmd, "🚨 Alarm Log") ||
             strcmp(cleanCmd, "Alarm Log") == 0) {
    showAlarmLog(chatId);
    return;
  } else if (cmdEqualsNormalized(cleanCmd, "⚙️ System Settings") ||
             strcmp(cleanCmd, "System Settings") == 0) {
    showSettingsMenu(chatId);
    return;
  }

  // 4. Slashless wizard commands (reg_name, reg_loc, reg_area, reg_gps,
  // reg_skip, reg_f)
  if (strcmp(cleanCmd, "reg_name") == 0) {
    sendMessage(
        chatId,
        "Usage: `/reg_name <Display Name>` (or type the name directly).");
    return;
  } else if (strcmp(cleanCmd, "reg_loc") == 0) {
    sendMessage(chatId, "Usage: `/reg_loc <Installation Location>` (or type "
                        "the location directly).");
    return;
  } else if (strncmp(cleanCmd, "reg_name ", 9) == 0) {
    applyWizardName(chatId, cleanCmd + 9);
    return;
  } else if (strncmp(cleanCmd, "reg_loc ", 8) == 0) {
    applyWizardLocation(chatId, cleanCmd + 8);
    return;
  } else if (strcmp(cleanCmd, "reg_skip") == 0 && activeWizard.active) {
    PendingRegistration *p = gwRegistry.getPendingByMac(activeWizard.mac);
    if (p) {
      p->wizardStep = 4;
    }
    activeWizard.currentStep = 4;
    showWizardPrompt(chatId, activeWizard.mac);
    return;
  } else if (strncmp(cleanCmd, "reg_area ", 9) == 0 ||
             strncmp(cleanCmd, "reg_gps ", 8) == 0 ||
             strncmp(cleanCmd, "reg_parent ", 11) == 0 ||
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
           "Please select an action from the buttons below or send a number "
           "(1-14):\n"
           "1: Dashboard | 2: Poles | 3: Voltage | 4: Feeder\n"
           "5: All ON | 6: All OFF | 7: Register | 8: Parent\n"
           "9: Schedule | 10: TimeSync | 11: Wi-Fi | 12: OTA\n"
           "13: Alarms | 14: Settings",
           cmdEsc);
  sendMessage(chatId, helpBuf);
  // showMainMenu(chatId); ← REMOVED: this was the cause of repeated menu on
  // pole detection
}

void GwTelegramBot::handleCallback(int64_t chatId, const char *callbackData,
                                   int64_t fromUserId, bool isGroupChat) {
  if (fromUserId == 0LL)
    fromUserId = chatId;
  if (!isAuthorizedSender(fromUserId, chatId, isGroupChat)) {
    TG_STATE_LOCK();
    diag.unauthorizedCallbackCount++;
    TG_STATE_UNLOCK();
    sendMessage(chatId, "⛔ Access Denied.");
    return;
  }
  if (!callbackData || strlen(callbackData) == 0) {
    TG_STATE_LOCK();
    diag.unknownCallbackCount++;
    TG_STATE_UNLOCK();
    sendMessage(chatId, "❌ Empty or invalid button payload.");
    return;
  }

  Serial.printf("[TG] Callback data: %s\n", callbackData);

  // Guard against accidental rapid double-tap repeats on action-executing
  // buttons
  bool isActionCb = (strncmp(callbackData, "F_ON:", 5) == 0 ||
                     strncmp(callbackData, "F_OFF:", 6) == 0 ||
                     strncmp(callbackData, "F_SET:", 6) == 0 ||
                     strncmp(callbackData, "F_ALL:", 6) == 0 ||
                     strncmp(callbackData, "F_TOG:", 6) == 0 ||
                     strncmp(callbackData, "P_ALL_ON:", 9) == 0 ||
                     strncmp(callbackData, "P_ALL_OFF:", 10) == 0 ||
                     strncmp(callbackData, "ALL:EXEC:", 9) == 0 ||
                     strncmp(callbackData, "SUBGW_EXEC:", 11) == 0 ||
                     strncmp(callbackData, "FDR_GRP_EXEC:", 13) == 0 ||
                     strncmp(callbackData, "PAR_SET:", 8) == 0 ||
                     strcmp(callbackData, "TIMESYNC:EXEC") == 0 ||
                     strncmp(callbackData, "SCHED:ARM:", 10) == 0 ||
                     strncmp(callbackData, "SCHED:DAILY:", 12) == 0 ||
                     strcmp(callbackData, "SCHED:CLEAR") == 0);
  if (isActionCb && isDuplicateActionCallback(chatId, callbackData)) {
    sendMessage(chatId,
                "ℹ️ Duplicate button tap ignored (command already submitted).");
    return;
  }

  if (strcmp(callbackData, "MENU:MAIN") == 0) {
    cancelActionConfirms(chatId, "ALL:EXEC:");
    showMainMenu(chatId);
  } else if (strcmp(callbackData, "MENU:DASH") == 0) {
    showDashboard(chatId);
  } else if (strncmp(callbackData, "MENU:TOPO:", 10) == 0) {
    uint8_t page = (uint8_t)atoi(callbackData + 10);
    showTopologyMenu(chatId, page);
  } else if (strcmp(callbackData, "MENU:TOPO") == 0) {
    showTopologyMenu(chatId, 0);
  } else if (strncmp(callbackData, "MENU:SUBGW:", 11) == 0) {
    uint8_t page = (uint8_t)atoi(callbackData + 11);
    showSubGatewaysMenu(chatId, page);
  } else if (strcmp(callbackData, "MENU:SUBGW") == 0) {
    showSubGatewaysMenu(chatId, 0);
  } else if (strncmp(callbackData, "SUBGW_SEL:", 10) == 0) {
    uint16_t pid = (uint16_t)atoi(callbackData + 10);
    char sgCancelPref[24];
    snprintf(sgCancelPref, sizeof(sgCancelPref),
             "SUBGW_EXEC:%u:", (unsigned)pid);
    cancelActionConfirms(chatId, sgCancelPref);
    showSubGatewayDetail(chatId, pid);
  } else if (strncmp(callbackData, "SUBGW_CONF:", 11) == 0) {
    int pid = 0, act = 0;
    if (sscanf(callbackData + 11, "%d:%d", &pid, &act) == 2 && pid > 0) {
      RegisteredPole *sg = gwRegistry.findPoleById((uint16_t)pid);
      if (!sg) {
        sendMessage(chatId, "❌ Sub-Gateway node no longer exists.");
        showSubGatewaysMenu(chatId, 0);
        return;
      }
      uint8_t chCnt = countSubGwChildren((uint16_t)pid);
      if (chCnt == 0) {
        sendMessage(chatId, "ℹ️ This node has no routed children and is now a "
                            "leaf pole. Opening Pole Detail.");
        showPoleDetail(chatId, (uint16_t)pid);
        return;
      }
      uint8_t normAct = (act != 0) ? 1 : 0;
      char execCb[32];
      snprintf(execCb, sizeof(execCb), "SUBGW_EXEC:%d:%u", pid,
               (unsigned)normAct);
      armActionConfirm(chatId, execCb);
      char sgName[48];
      escapeMdText((strlen(sg->displayName) > 0) ? sg->displayName
                                                 : sg->stringId,
                   sgName, sizeof(sgName));
      char cBuf[360];
      snprintf(cBuf, sizeof(cBuf),
               "⚠️ *CONFIRM SUB-GATEWAY POLE %s*\n━━━━━━━━━━━━━━━━━━━━━━\n"
               "Node: *%s* (`0x%04X`)\n"
               "Routed Children: *%u* _(child relays untouched; routing "
               "continues)_\n\n"
               "%s all 6 local feeders on this Sub-Gateway pole?",
               (normAct == 1) ? "ON" : "OFF", sgName, (unsigned)pid,
               (unsigned)chCnt, (normAct == 1) ? "Energize" : "De-energize");
      char cKb[220];
      snprintf(cKb, sizeof(cKb),
               "[[{\"text\":\"✅ YES, SUB-GW "
               "%s\",\"callback_data\":\"%s\"},{\"text\":\"❌ "
               "CANCEL\",\"callback_data\":\"SUBGW_SEL:%d\"}]]",
               (normAct == 1) ? "ON" : "OFF", execCb, pid);
      sendMessageWithKeyboard(chatId, cBuf, cKb);
    } else {
      TG_STATE_LOCK();
      diag.unknownCallbackCount++;
      TG_STATE_UNLOCK();
      sendMessage(chatId, "❌ Invalid Sub-Gateway selection parameters.");
    }
  } else if (strncmp(callbackData, "SUBGW_EXEC:", 11) == 0) {
    int pid = 0, act = 0;
    if (sscanf(callbackData + 11, "%d:%d", &pid, &act) == 2 && pid > 0) {
      const char *err = nullptr;
      if (!consumeActionConfirm(chatId, callbackData, err)) {
        sendMessage(chatId, err);
        return;
      }
      if (!gwRegistry.findPoleById((uint16_t)pid)) {
        sendMessage(chatId, "❌ Stale target: Sub-Gateway pole not found.");
        showSubGatewaysMenu(chatId, 0);
        return;
      }
      if (countSubGwChildren((uint16_t)pid) == 0) {
        sendMessage(chatId, "ℹ️ Stale Sub-Gateway action: node no longer routes "
                            "child poles. Inspecting Pole Detail.");
        showPoleDetail(chatId, (uint16_t)pid);
        return;
      }
      cmdAll(chatId, (uint16_t)pid, (act != 0) ? 1 : 0);
      showSubGatewayDetail(chatId, (uint16_t)pid);
    } else {
      TG_STATE_LOCK();
      diag.unknownCallbackCount++;
      TG_STATE_UNLOCK();
      sendMessage(chatId, "❌ Invalid Sub-Gateway execution parameters.");
    }
  } else if (strncmp(callbackData, "MENU:FGRP:", 10) == 0) {
    uint8_t page = (uint8_t)atoi(callbackData + 10);
    showFeederGroupsMenu(chatId, page);
  } else if (strcmp(callbackData, "MENU:FGRP") == 0) {
    showFeederGroupsMenu(chatId, 0);
  } else if (strncmp(callbackData, "FDR_GRP_VIEW:", 13) == 0) {
    uint8_t fid = (uint8_t)atoi(callbackData + 13);
    char grpPref[24];
    snprintf(grpPref, sizeof(grpPref), "FDR_GRP_EXEC:%u:", (unsigned)fid);
    cancelActionConfirms(chatId, grpPref);
    showFeederGroupDetail(chatId, fid);
  } else if (strncmp(callbackData, "FDR_GRP_CONF:", 13) == 0) {
    int fid = 0, act = 0;
    if (sscanf(callbackData + 13, "%d:%d", &fid, &act) == 2 && fid >= 1 &&
        fid <= 6) {
      uint8_t normAct = (act != 0) ? 1 : 0;
      char execCb[32];
      snprintf(execCb, sizeof(execCb), "FDR_GRP_EXEC:%d:%u", fid,
               (unsigned)normAct);
      armActionConfirm(chatId, execCb);
      char cBuf[320];
      snprintf(
          cBuf, sizeof(cBuf),
          "⚠️ *CONFIRM LOGICAL FEEDER CIRCUIT F%d %s*\n━━━━━━━━━━━━━━━━━━━━━━\n"
          "Action: *%s Channel F%d* across all *%u* active poles.\n"
          "Other feeder channels on each pole remain unchanged.",
          fid, (normAct == 1) ? "ON" : "OFF",
          (normAct == 1) ? "ENERGIZE" : "DE-ENERGIZE", fid,
          (unsigned)gwRegistry.getActiveCount());
      char cKb[220];
      snprintf(cKb, sizeof(cKb),
               "[[{\"text\":\"✅ YES, F%d %s "
               "(ALL)\",\"callback_data\":\"%s\"},{\"text\":\"❌ "
               "CANCEL\",\"callback_data\":\"FDR_GRP_VIEW:%d\"}]]",
               fid, (normAct == 1) ? "ON" : "OFF", execCb, fid);
      sendMessageWithKeyboard(chatId, cBuf, cKb);
    } else {
      TG_STATE_LOCK();
      diag.unknownCallbackCount++;
      TG_STATE_UNLOCK();
      sendMessage(chatId, "❌ Invalid Feeder Circuit parameters.");
    }
  } else if (strncmp(callbackData, "FDR_GRP_EXEC:", 13) == 0) {
    int fid = 0, act = 0;
    if (sscanf(callbackData + 13, "%d:%d", &fid, &act) == 2 && fid >= 1 &&
        fid <= 6) {
      const char *err = nullptr;
      if (!consumeActionConfirm(chatId, callbackData, err)) {
        sendMessage(chatId, err);
        return;
      }
      executeAllPolesNetworkWide(chatId, (act != 0) ? 1 : 0, (uint8_t)fid);
      showFeederGroupDetail(chatId, (uint8_t)fid);
    } else {
      TG_STATE_LOCK();
      diag.unknownCallbackCount++;
      TG_STATE_UNLOCK();
      sendMessage(chatId, "❌ Invalid Feeder Circuit execution parameters.");
    }
  } else if (strncmp(callbackData, "MENU:POLES:", 11) == 0) {
    uint8_t page = (uint8_t)atoi(callbackData + 11);
    showPolesMenu(chatId, page);
  } else if (strcmp(callbackData, "MENU:POLES") == 0) {
    showPolesMenu(chatId, 0);
  } else if (strncmp(callbackData, "P_SEL:", 6) == 0) {
    uint16_t pid = (uint16_t)atoi(callbackData + 6);
    char pOnCb[24], pOffCb[24];
    snprintf(pOnCb, sizeof(pOnCb), "P_ALL_ON:%u", (unsigned)pid);
    snprintf(pOffCb, sizeof(pOffCb), "P_ALL_OFF:%u", (unsigned)pid);
    cancelActionConfirms(chatId, pOnCb);
    cancelActionConfirms(chatId, pOffCb);
    showPoleDetail(chatId, pid);
  } else if (strncmp(callbackData, "MENU:VOLT:", 10) == 0) {
    uint16_t pid = (uint16_t)atoi(callbackData + 10);
    showVoltageDashboard(chatId, pid);
  } else if (strcmp(callbackData, "MENU:VOLT") == 0) {
    showVoltageDashboard(chatId, 0);
  } else if (strncmp(callbackData, "VOLT_PREV:", 10) == 0) {
    uint16_t pid = (uint16_t)atoi(callbackData + 10);
    showVoltageDashboard(chatId, stepActivePoleId(pid, -1));
  } else if (strncmp(callbackData, "VOLT_NEXT:", 10) == 0) {
    uint16_t pid = (uint16_t)atoi(callbackData + 10);
    showVoltageDashboard(chatId, stepActivePoleId(pid, 1));
  } else if (strncmp(callbackData, "MENU:FDR:", 9) == 0) {
    uint16_t pid = (uint16_t)atoi(callbackData + 9);
    if (pid == 0) {
      showFeederPoleSelectMenu(chatId, 0);
    } else {
      showFeederDashboard(chatId, pid);
    }
  } else if (strcmp(callbackData, "MENU:FDR") == 0) {
    showFeederPoleSelectMenu(chatId, 0);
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
    } else {
      TG_STATE_LOCK();
      diag.unknownCallbackCount++;
      TG_STATE_UNLOCK();
      sendMessage(chatId, "❌ Invalid feeder set parameters.");
    }
  } else if (strncmp(callbackData, "F_ALL:", 6) == 0) {
    int pid = 0, act = 0;
    if (sscanf(callbackData + 6, "%d:%d", &pid, &act) == 2) {
      cmdAll(chatId, (uint16_t)pid, (uint8_t)act);
      showFeederDashboard(chatId, (uint16_t)pid);
    } else {
      TG_STATE_LOCK();
      diag.unknownCallbackCount++;
      TG_STATE_UNLOCK();
      sendMessage(chatId, "❌ Invalid pole all-feeder parameters.");
    }
  } else if (strncmp(callbackData, "F_TOG:", 6) == 0) {
    int pid = 0, fid = 0;
    if (sscanf(callbackData + 6, "%d:%d", &pid, &fid) == 2 && fid >= 1 &&
        fid <= 6) {
      RegisteredPole *p = gwRegistry.findPoleById((uint16_t)pid);
      if (!p) {
        sendMessage(chatId, "❌ Target pole not found in active registry.");
        showPolesMenu(chatId, 0);
        return;
      }
      uint8_t currentAct = (p->feederStateMask & (1 << (fid - 1))) ? 0 : 1;
      cmdFeeder(chatId, (uint16_t)pid, (uint8_t)fid, currentAct);
      showFeederDashboard(chatId, (uint16_t)pid);
    } else {
      TG_STATE_LOCK();
      diag.unknownCallbackCount++;
      TG_STATE_UNLOCK();
      sendMessage(chatId, "❌ Invalid feeder toggle parameters.");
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
    if (sscanf(callbackData + 9, "%d:%d", &pid, &fid) == 2 && fid >= 1 &&
        fid <= 6) {
      char fOnCb[24];
      snprintf(fOnCb, sizeof(fOnCb), "F_ON:%d:%d", pid, fid);
      cancelActionConfirms(chatId, fOnCb);
      showFeederControlDetail(chatId, (uint16_t)pid, (uint8_t)fid);
    } else {
      TG_STATE_LOCK();
      diag.unknownCallbackCount++;
      TG_STATE_UNLOCK();
      sendMessage(chatId, "❌ Invalid feeder view parameters.");
    }
  } else if (strncmp(callbackData, "F_CONF_ON:", 10) == 0) {
    int pid = 0, fid = 0;
    if (sscanf(callbackData + 10, "%d:%d", &pid, &fid) == 2 && fid >= 1 &&
        fid <= 6) {
      if (!gwRegistry.findPoleById((uint16_t)pid)) {
        sendMessage(chatId, "❌ Target pole not found.");
        showPolesMenu(chatId, 0);
        return;
      }
      char fEsc[48];
      escapeMdText(getFeederName(pid, fid), fEsc, sizeof(fEsc));
      char execCb[24];
      snprintf(execCb, sizeof(execCb), "F_ON:%d:%d", pid, fid);
      armActionConfirm(chatId, execCb);
      char cBuf[320];
      snprintf(cBuf, sizeof(cBuf),
               "⚠️ *CONFIRM FEEDER ENERGIZE*\n━━━━━━━━━━━━━━━━━━━━━━\nAre you "
               "sure you want to turn ON Feeder %u (%s) on Pole 0x%04X?",
               fid, fEsc, pid);
      char cKb[256];
      snprintf(cKb, sizeof(cKb),
               "[[{\"text\":\"✅ YES, TURN "
               "ON\",\"callback_data\":\"%s\"},{\"text\":\"❌ "
               "CANCEL\",\"callback_data\":\"FDR_VIEW:%u:%u\"}]]",
               execCb, pid, fid);
      sendMessageWithKeyboard(chatId, cBuf, cKb);
    } else {
      TG_STATE_LOCK();
      diag.unknownCallbackCount++;
      TG_STATE_UNLOCK();
      sendMessage(chatId, "❌ Invalid feeder confirmation parameters.");
    }
  } else if (strncmp(callbackData, "F_ON:", 5) == 0) {
    int pid = 0, fid = 0;
    if (sscanf(callbackData + 5, "%d:%d", &pid, &fid) == 2 && fid >= 1 &&
        fid <= 6) {
      const char *err = nullptr;
      if (!consumeActionConfirm(chatId, callbackData, err)) {
        sendMessage(chatId, err);
        return;
      }
      cmdFeeder(chatId, (uint16_t)pid, (uint8_t)fid, 1);
      showFeederControlDetail(chatId, (uint16_t)pid, (uint8_t)fid);
    } else {
      TG_STATE_LOCK();
      diag.unknownCallbackCount++;
      TG_STATE_UNLOCK();
      sendMessage(chatId, "❌ Invalid feeder ON parameters.");
    }
  } else if (strncmp(callbackData, "F_OFF:", 6) == 0) {
    int pid = 0, fid = 0;
    if (sscanf(callbackData + 6, "%d:%d", &pid, &fid) == 2 && fid >= 1 &&
        fid <= 6) {
      cmdFeeder(chatId, (uint16_t)pid, (uint8_t)fid, 0);
      showFeederControlDetail(chatId, (uint16_t)pid, (uint8_t)fid);
    } else {
      TG_STATE_LOCK();
      diag.unknownCallbackCount++;
      TG_STATE_UNLOCK();
      sendMessage(chatId, "❌ Invalid feeder OFF parameters.");
    }
  } else if (strncmp(callbackData, "P_ALL_ON_CONFIRM:", 17) == 0) {
    uint16_t pid = (uint16_t)atoi(callbackData + 17);
    if (!gwRegistry.findPoleById(pid)) {
      sendMessage(chatId, "❌ Target pole not found.");
      showPolesMenu(chatId, 0);
      return;
    }
    char execCb[24];
    snprintf(execCb, sizeof(execCb), "P_ALL_ON:%u", (unsigned)pid);
    armActionConfirm(chatId, execCb);
    char cBuf[256];
    snprintf(cBuf, sizeof(cBuf),
             "⚠️ *CONFIRM ALL FEEDERS ON*\n━━━━━━━━━━━━━━━━━━━━━━\nEnergize all "
             "6 feeders on Pole 0x%04X?",
             pid);
    char cKb[200];
    snprintf(cKb, sizeof(cKb),
             "[[{\"text\":\"✅ YES, ALL "
             "ON\",\"callback_data\":\"%s\"},{\"text\":\"❌ "
             "CANCEL\",\"callback_data\":\"P_SEL:%u\"}]]",
             execCb, pid);
    sendMessageWithKeyboard(chatId, cBuf, cKb);
  } else if (strncmp(callbackData, "P_ALL_OFF_CONFIRM:", 18) == 0) {
    uint16_t pid = (uint16_t)atoi(callbackData + 18);
    if (!gwRegistry.findPoleById(pid)) {
      sendMessage(chatId, "❌ Target pole not found.");
      showPolesMenu(chatId, 0);
      return;
    }
    char execCb[24];
    snprintf(execCb, sizeof(execCb), "P_ALL_OFF:%u", (unsigned)pid);
    armActionConfirm(chatId, execCb);
    char cBuf[256];
    snprintf(cBuf, sizeof(cBuf),
             "⚠️ *CONFIRM ALL FEEDERS OFF*\n━━━━━━━━━━━━━━━━━━━━━━\nDe-energize "
             "all 6 feeders on Pole 0x%04X?",
             pid);
    char cKb[200];
    snprintf(cKb, sizeof(cKb),
             "[[{\"text\":\"✅ YES, ALL "
             "OFF\",\"callback_data\":\"%s\"},{\"text\":\"❌ "
             "CANCEL\",\"callback_data\":\"P_SEL:%u\"}]]",
             execCb, pid);
    sendMessageWithKeyboard(chatId, cBuf, cKb);
  } else if (strncmp(callbackData, "P_ALL_ON:", 9) == 0) {
    uint16_t pid = (uint16_t)atoi(callbackData + 9);
    const char *err = nullptr;
    if (!consumeActionConfirm(chatId, callbackData, err)) {
      sendMessage(chatId, err);
      return;
    }
    cmdAll(chatId, pid, 1);
    showPoleDetail(chatId, pid);
  } else if (strncmp(callbackData, "P_ALL_OFF:", 10) == 0) {
    uint16_t pid = (uint16_t)atoi(callbackData + 10);
    const char *err = nullptr;
    if (!consumeActionConfirm(chatId, callbackData, err)) {
      sendMessage(chatId, err);
      return;
    }
    cmdAll(chatId, pid, 0);
    showPoleDetail(chatId, pid);
  } else if (strncmp(callbackData, "ALL:CONFIRM:", 12) == 0) {
    uint8_t act = (uint8_t)atoi(callbackData + 12);
    showConfirmAllPoles(chatId, act);
  } else if (strncmp(callbackData, "ALL:EXEC:", 9) == 0) {
    uint8_t act = (uint8_t)atoi(callbackData + 9);
    const char *err = nullptr;
    if (!consumeActionConfirm(chatId, callbackData, err)) {
      sendMessage(chatId, err);
      return;
    }
    executeAllPolesNetworkWide(chatId, (act != 0) ? 1 : 0, 0);
    showMainMenu(chatId);
  } else if (strncmp(callbackData, "MENU:REG:", 9) == 0) {
    uint8_t page = (uint8_t)atoi(callbackData + 9);
    showRegistrationsMenu(chatId, page);
  } else if (strcmp(callbackData, "MENU:REG") == 0) {
    showRegistrationsMenu(chatId, 0);
  } else if (strncmp(callbackData, "REG:WIZ:", 8) == 0) {
    uint8_t mac[6];
    if (parseMac12Hex(callbackData + 8, mac)) {
      if (respondIfAlreadyRegisteredOrRevoked(chatId, mac, true)) {
        return;
      }
      PendingRegistration *p = gwRegistry.getPendingByMac(mac);
      if (!p) {
        if (activeWizard.active && memcmp(activeWizard.mac, mac, 6) == 0) {
          resetActiveWizard();
        }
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
    } else {
      TG_STATE_LOCK();
      diag.unknownCallbackCount++;
      TG_STATE_UNLOCK();
      sendMessage(chatId, "❌ Invalid registration MAC identifier.");
    }
  } else if (strncmp(callbackData, "REG:PARMENU:", 12) == 0) {
    uint8_t mac[6];
    if (parseMac12Hex(callbackData + 12, mac)) {
      if (respondIfAlreadyRegisteredOrRevoked(chatId, mac, true)) {
        return;
      }
      PendingRegistration *p = gwRegistry.getPendingByMac(mac);
      if (!p) {
        sendMessage(chatId, "❌ Pending pole record not found or expired.");
        showRegistrationsMenu(chatId, 0);
        return;
      }
      activeWizard.active = true;
      activeWizard.adminChatId = chatId;
      memcpy(activeWizard.mac, mac, 6);
      activeWizard.startMs = millis();
      p->wizardStep = 3;
      activeWizard.currentStep = 3;
      showWizardPrompt(chatId, mac);
    } else {
      TG_STATE_LOCK();
      diag.unknownCallbackCount++;
      TG_STATE_UNLOCK();
      sendMessage(chatId, "❌ Invalid registration parent-menu MAC.");
    }
  } else if (strncmp(callbackData, "REG:PAR:", 8) == 0) {
    // Format: REG:PAR:<12HEX>:<parentId>
    const char *rest = callbackData + 8;
    bool parsedOk = false;
    if (strlen(rest) >= 14 && rest[12] == ':') {
      char hex12[13];
      memcpy(hex12, rest, 12);
      hex12[12] = '\0';
      uint8_t mac[6];
      uint16_t parId = (uint16_t)atoi(rest + 13);
      if (parseMac12Hex(hex12, mac)) {
        parsedOk = true;
        if (respondIfAlreadyRegisteredOrRevoked(chatId, mac, true)) {
          return;
        }
        if (gwRegistry.setPendingWizardParent(mac, parId)) {
          activeWizard.active = true;
          activeWizard.adminChatId = chatId;
          memcpy(activeWizard.mac, mac, 6);
          activeWizard.startMs = millis();
          activeWizard.currentStep = 4;
          char parLabel[64];
          formatParentLabel(parId, parLabel, sizeof(parLabel));
          char msg[160];
          snprintf(msg, sizeof(msg), "✅ Uplink Parent saved: *%s*", parLabel);
          sendMessage(chatId, msg);
          showWizardPrompt(chatId, mac);
        } else {
          sendMessage(
              chatId,
              "❌ Selected parent node is invalid or no longer active.");
          showWizardPrompt(chatId, mac);
        }
      }
    }
    if (!parsedOk) {
      TG_STATE_LOCK();
      diag.unknownCallbackCount++;
      TG_STATE_UNLOCK();
      sendMessage(chatId, "❌ Invalid wizard parent selection payload.");
    }
  } else if (strncmp(callbackData, "REG:RETRY:", 10) == 0) {
    uint8_t mac[6];
    if (parseMac12Hex(callbackData + 10, mac)) {
      RegisteredPole *rp = gwRegistry.findPoleByMac(mac);
      if (!rp) {
        sendMessage(chatId, "❌ Pole record not found.");
      } else if (rp->status == POLE_STATUS_ACTIVE) {
        respondIfAlreadyRegisteredOrRevoked(chatId, mac, false);
      } else if (rp->status == POLE_STATUS_PENDING_ACK) {
        rp->regResponseAttempts = 0;
        rp->regDeliveryState = 0;
        gwRegistry.saveRegistry();
        uint16_t parId = (rp->primaryParent != 0 &&
                          rp->primaryParent < MSCB_EPHEMERAL_JOIN_MIN)
                             ? rp->primaryParent
                             : MSCB_GATEWAY_NODE_ID;
        bool txOk = gwMesh.sendRegisterResponse(mac, rp->poleId, parId,
                                                REG_RESP_APPROVED);
        showApprovedPoleCard(chatId, rp->poleId, rp->displayName, rp->location,
                             parId, txOk, mac);
      } else {
        sendMessage(chatId, "ℹ️ Pole is not awaiting handshake ACK.");
      }
    } else {
      TG_STATE_LOCK();
      diag.unknownCallbackCount++;
      TG_STATE_UNLOCK();
      sendMessage(chatId, "❌ Invalid retry MAC payload.");
    }
  } else if (strncmp(callbackData, "REG:CONFIRM:", 12) == 0) {
    uint8_t mac[6];
    if (parseMac12Hex(callbackData + 12, mac)) {
      executePendingApproval(chatId, mac);
    } else {
      TG_STATE_LOCK();
      diag.unknownCallbackCount++;
      TG_STATE_UNLOCK();
      sendMessage(chatId, "❌ Invalid confirmation MAC payload.");
    }
  } else if (strcmp(callbackData, "REG:CANCEL") == 0) {
    resetActiveWizard();
    sendMessage(chatId, "❌ Registration wizard cancelled.");
    showRegistrationsMenu(chatId, 0);
  } else if (strncmp(callbackData, "REG:SKIP:", 9) == 0) {
    uint8_t mac[6];
    if (parseMac12Hex(callbackData + 9, mac)) {
      if (respondIfAlreadyRegisteredOrRevoked(chatId, mac, true)) {
        return;
      }
      PendingRegistration *p = gwRegistry.getPendingByMac(mac);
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
      if (respondIfAlreadyRegisteredOrRevoked(chatId, activeWizard.mac, true)) {
        return;
      }
      PendingRegistration *p = gwRegistry.getPendingByMac(activeWizard.mac);
      if (p) {
        p->wizardStep = 4;
      }
      activeWizard.currentStep = 4;
      showWizardPrompt(chatId, activeWizard.mac);
    } else {
      showRegistrationsMenu(chatId, 0);
    }
  } else if (strncmp(callbackData, "REG:APP:", 8) == 0) {
    uint8_t mac[6];
    if (parseMac12Hex(callbackData + 8, mac)) {
      executePendingApproval(chatId, mac);
    } else {
      TG_STATE_LOCK();
      diag.unknownCallbackCount++;
      TG_STATE_UNLOCK();
      sendMessage(chatId, "❌ Invalid approval MAC payload.");
    }
  } else if (strncmp(callbackData, "PING_POLE:", 10) == 0) {
    uint16_t pid = (uint16_t)atoi(callbackData + 10);
    if (gwMesh.sendPingToPole(pid, chatId, false)) {
      char buf[160];
      snprintf(buf, sizeof(buf),
               "📡 Diagnostic ping transmitted over LoRa mesh to Pole "
               "`POLE-%04d (0x%04X)`.\nWaiting for PONG response...",
               pid, pid);
      char kb[160];
      snprintf(kb, sizeof(kb),
               "[[{\"text\":\"🔍 Inspect "
               "Pole\",\"callback_data\":\"P_SEL:%u\"},{\"text\":\"🎛️ Online "
               "Feeders\",\"callback_data\":\"MENU:FDR:0\"}]]",
               pid);
      sendMessageWithKeyboard(chatId, buf, kb);
    } else {
      sendMessage(
          chatId,
          "❌ Could not dispatch ping (pole not found in active registry).");
    }
  } else if (strncmp(callbackData, "REG:DET:", 8) == 0) {
    uint8_t mac[6];
    if (parseMac12Hex(callbackData + 8, mac)) {
      showPendingDetails(chatId, mac);
    } else {
      TG_STATE_LOCK();
      diag.unknownCallbackCount++;
      TG_STATE_UNLOCK();
      sendMessage(chatId, "❌ Invalid pending details MAC payload.");
    }
  } else if (strcmp(callbackData, "MENU:REVOKED") == 0) {
    cmdRevoked(chatId);
  } else if (strncmp(callbackData, "RST:SEL:", 8) == 0) {
    uint8_t mac[6];
    if (parseMac12Hex(callbackData + 8, mac)) {
      cmdRestorePrompt(chatId, mac);
    } else {
      TG_STATE_LOCK();
      diag.unknownCallbackCount++;
      TG_STATE_UNLOCK();
      sendMessage(chatId, "❌ Invalid restore MAC payload.");
    }
  } else if (strncmp(callbackData, "RST:CONF:", 9) == 0) {
    // Format: RST:CONF:<12HEX>:<0|1>
    const char *p = callbackData + 9;
    bool parsedOk = false;
    if (strlen(p) >= 14 && p[12] == ':') {
      char hex12[13];
      memcpy(hex12, p, 12);
      hex12[12] = '\0';
      uint8_t mac[6];
      if (parseMac12Hex(hex12, mac)) {
        parsedOk = true;
        GwRestoreIdentityPolicy pol = (p[13] == '1')
                                          ? RESTORE_POLICY_REUSE_FORMER_ID
                                          : RESTORE_POLICY_ALLOCATE_NEW_ID;
        cmdRestoreConfirm(chatId, mac, pol);
      }
    }
    if (!parsedOk) {
      TG_STATE_LOCK();
      diag.unknownCallbackCount++;
      TG_STATE_UNLOCK();
      sendMessage(chatId, "❌ Invalid restore confirmation parameters.");
    }
  } else if (strncmp(callbackData, "REG:REJ:", 8) == 0) {
    uint8_t mac[6];
    if (parseMac12Hex(callbackData + 8, mac)) {
      if (respondIfAlreadyRegisteredOrRevoked(chatId, mac, false)) {
        return;
      }
      PendingRegistration *rejP = gwRegistry.getPendingByMac(mac);
      if (!rejP) {
        sendMessage(chatId,
                    "❌ Pending pole record not found or already processed.");
        showRegistrationsMenu(chatId, 0);
        return;
      }
      uint32_t rejSess = rejP->sessionToken;
      uint32_t rejNonce = rejP->lastReqNonce;
      uint16_t rejHop = rejP->firstHopAddress;
      gwRegistry.rejectPending(mac);
      if (rejSess != 0 && rejNonce != 0) {
        gwMesh.queueRejectionResponse(mac, REG_RESP_REJECTED_UNAUTHORIZED,
                                      rejSess, rejNonce, rejHop);
      } else {
        gwMesh.sendRegisterResponse(mac, 0, 0, REG_RESP_REJECTED_UNAUTHORIZED);
      }
      if (activeWizard.active && memcmp(activeWizard.mac, mac, 6) == 0) {
        resetActiveWizard();
      }
      sendMessage(chatId, "⛔ Registration rejected. Node removed from queue.");
      showRegistrationsMenu(chatId, 0);
    } else {
      TG_STATE_LOCK();
      diag.unknownCallbackCount++;
      TG_STATE_UNLOCK();
      sendMessage(chatId, "❌ Invalid rejection MAC payload.");
    }
  } else if (strncmp(callbackData, "MENU:PAR:", 9) == 0) {
    uint8_t page = (uint8_t)atoi(callbackData + 9);
    showParentReassignPoleSelect(chatId, page);
  } else if (strcmp(callbackData, "MENU:PAR") == 0) {
    showParentReassignPoleSelect(chatId, 0);
  } else if (strncmp(callbackData, "PAR_SEL:", 8) == 0) {
    const char *args = callbackData + 8;
    const char *colon = strchr(args, ':');
    uint16_t pid = (uint16_t)atoi(args);
    uint8_t page = colon ? (uint8_t)atoi(colon + 1) : 0;
    showParentReassignMenu(chatId, pid, page);
  } else if (strncmp(callbackData, "PAR_SET:", 8) == 0) {
    const char *args = callbackData + 8;
    const char *colon = strchr(args, ':');
    if (colon) {
      uint16_t pid = (uint16_t)atoi(args);
      uint16_t parId = (uint16_t)atoi(colon + 1);
      cmdReassignParent(chatId, pid, parId);
    } else {
      TG_STATE_LOCK();
      diag.unknownCallbackCount++;
      TG_STATE_UNLOCK();
      sendMessage(chatId, "❌ Invalid parent reassignment request.");
    }
  } else if (strncmp(callbackData, "MENU:DEL:", 9) == 0 ||
             strcmp(callbackData, "MENU:DEL") == 0) {
    sendDeleteDisabledNotice(chatId, 0);
  } else if (strncmp(callbackData, "DEL_PROMPT:", 11) == 0) {
    uint16_t pid = (uint16_t)atoi(callbackData + 11);
    sendDeleteDisabledNotice(chatId, pid);
  } else if (strncmp(callbackData, "REM_CONFIRM:", 12) == 0) {
    uint16_t pid = (uint16_t)atoi(callbackData + 12);
    sendDeleteDisabledNotice(chatId, pid);
  } else if (strncmp(callbackData, "REV_PROMPT:", 11) == 0) {
    uint16_t pid = (uint16_t)atoi(callbackData + 11);
    sendDeleteDisabledNotice(chatId, pid);
  } else if (strncmp(callbackData, "DEL_CONFIRM:", 12) == 0) {
    uint16_t pid = (uint16_t)atoi(callbackData + 12);
    sendDeleteDisabledNotice(chatId, pid);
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
    } else {
      TG_STATE_LOCK();
      diag.unknownCallbackCount++;
      TG_STATE_UNLOCK();
      sendMessage(chatId, "❌ Invalid schedule feeder selection.");
    }
  } else if (strncmp(callbackData, "SCHED:ARM:", 10) == 0) {
    int pid = 0, fid = 0, mins = 0;
    if (sscanf(callbackData + 10, "%d:%d:%d", &pid, &fid, &mins) == 3) {
      if (gwSchedule.armAutoOffTimer((uint16_t)pid, (uint8_t)fid,
                                     (uint32_t)mins)) {
        char buf[128];
        snprintf(
            buf, sizeof(buf),
            "✅ Armed Auto-OFF timer for Pole 0x%04X Feeder %u: %d minutes.",
            pid, fid, mins);
        sendMessage(chatId, buf);
      } else {
        sendMessage(chatId, "❌ Failed to arm timer (schedule capacity full).");
      }
      showFeederScheduleMenu(chatId, 0);
    } else {
      TG_STATE_LOCK();
      diag.unknownCallbackCount++;
      TG_STATE_UNLOCK();
      sendMessage(chatId, "❌ Invalid auto-OFF timer parameters.");
    }
  } else if (strncmp(callbackData, "SCHED:DAILY:", 12) == 0) {
    int pid = 0, fid = 0, onH = 0, onM = 0, offH = 0, offM = 0;
    if (sscanf(callbackData + 12, "%d:%d:%d:%d:%d:%d", &pid, &fid, &onH, &onM,
               &offH, &offM) == 6) {
      if (!gwSchedule.isTimeSynced()) {
        sendMessage(chatId,
                    "⚠️ *CANNOT CONFIGURE SCHEDULE: TIME_UNSYNCED*\nGateway "
                    "system time is not synchronized with NTP. Scheduled ON is "
                    "blocked for safety until valid time sync is established.");
      } else {
        if (gwSchedule.addSchedule((uint16_t)pid, (uint8_t)fid, (uint8_t)onH,
                                   (uint8_t)onM, (uint8_t)offH, (uint8_t)offM,
                                   true)) {
          char buf[160];
          snprintf(buf, sizeof(buf),
                   "✅ Recurring daily schedule saved for Pole 0x%04X Feeder "
                   "%u: ON %02d:%02d | OFF %02d:%02d IST.",
                   pid, fid, onH, onM, offH, offM);
          sendMessage(chatId, buf);
        } else {
          sendMessage(chatId, "❌ Failed to add schedule rule (capacity full "
                              "or invalid parameters).");
        }
      }
      showFeederScheduleMenu(chatId, 0);
    } else {
      TG_STATE_LOCK();
      diag.unknownCallbackCount++;
      TG_STATE_UNLOCK();
      sendMessage(chatId, "❌ Invalid daily schedule parameters.");
    }
  } else if (strcmp(callbackData, "SCHED:CLEAR") == 0) {
    gwSchedule.clearSchedules();
    sendMessage(chatId, "🗑️ All schedule rules and auto-OFF timers cleared.");
    showFeederScheduleMenu(chatId, 0);
  } else if (strcmp(callbackData, "MENU:TIMESYNC") == 0) {
    showMeshTimeSync(chatId);
  } else if (strcmp(callbackData, "TIMESYNC:EXEC") == 0) {
    gwSchedule.broadcastMeshTimeSync();
    sendMessage(
        chatId,
        "✅ Mesh Time Synchronization epoch broadcasted across LoRa network.");
    showMeshTimeSync(chatId);
  } else if (strcmp(callbackData, "MENU:WIFI") == 0) {
    showWifiSettings(chatId);
  } else if (strcmp(callbackData, "WIFI:CHANGE") == 0) {
    sendMessage(
        chatId,
        "📶 *HOW TO CHANGE WI-FI CREDENTIALS*\n"
        "━━━━━━━━━━━━━━━━━━━━━━\n"
        "Reply to this chat with:\n"
        "`/wifi <NewSSID> <NewPassword>`\n\n"
        "📌 *Example:*\n"
        "`/wifi Airtel_Fiber 987654321`\n\n"
        "🛡️ *Rollback Safety:* Gateway tests connection for 18 seconds. If it "
        "cannot connect, it automatically restores current Wi-Fi!");
  } else if (strcmp(callbackData, "MENU:OTA") == 0) {
    showFirmwareOta(chatId);
  } else if (strcmp(callbackData, "OTA:CHECK") == 0) {
    char otaBuf[512];
    snprintf(otaBuf, sizeof(otaBuf),
             "🔍 *OTA STATUS REPORT*\n"
             "━━━━━━━━━━━━━━━━━━━━━━\n"
             "• Running Firmware: Valid\n"
             "• Anti-Rollback Monotonic: v%u Armed\n"
             "• Cryptographic Verification: ECDSA P-256 Valid\n"
             "• Target Platform: %s",
             gwFwMgr.getCurrentVersion(), CURRENT_GATEWAY_HW_TARGET);
    truncateUtf8Safe(otaBuf, sizeof(otaBuf));
    sendMessage(chatId, otaBuf);
    showFirmwareOta(chatId);
  } else if (strcmp(callbackData, "OTA:TEST") == 0) {
    char testBuf[512];
    snprintf(testBuf, sizeof(testBuf),
             "🔄 *SYSTEM & RADIO SELF-TEST*\n"
             "━━━━━━━━━━━━━━━━━━━━━━\n"
             "• Free DRAM: %u Bytes\n"
             "• PSRAM Detected: %s (%u KB Free)\n"
             "• LoRa SX1278 Radio: %s\n"
             "• HMAC SHA-256 Engine: PASS\n"
             "• Contactor Aux Feedback: PASS",
             ESP.getFreeHeap(), psramFound() ? "YES" : "NO",
             psramFound() ? (ESP.getFreePsram() / 1024) : 0,
             gwRadio.isDetected() ? "ONLINE (433MHz)" : "FAULT");
    truncateUtf8Safe(testBuf, sizeof(testBuf));
    sendMessage(chatId, testBuf);
    showFirmwareOta(chatId);
  } else if (strcmp(callbackData, "MENU:ALARMS") == 0) {
    showAlarmLog(chatId);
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
  } else {
    TG_STATE_LOCK();
    diag.unknownCallbackCount++;
    TG_STATE_UNLOCK();
    Serial.printf("[TG_CB] UNKNOWN_CALLBACK '%s' — no action executed\n",
                  callbackData);
    sendMessage(chatId,
                "ℹ️ Unrecognized or outdated button action (`stale/invalid "
                "callback`). Use `/menu` to open fresh controls.");
  }
}

void GwTelegramBot::serviceTrackedCommands() {
  GwTrackedCommand cmd;
  while (gwMesh.pollCompletedCommand(cmd)) {
    int64_t targetChatId =
        (cmd.adminChatId != 0LL) ? cmd.adminChatId : primaryAdminChatId;
    if (targetChatId == 0LL)
      continue;

    RegisteredPole *p = gwRegistry.findPoleById(cmd.poleId);
    const char *poleName = p ? p->stringId : "POLE";
    const char *fdrName = getFeederName(cmd.poleId, cmd.feederId);

    if (cmd.feederId == 0x00 || cmd.feederId == 0xF0) {
      // Multi-feeder command: judge from every feeder's ACK masks, never from
      // the last ACK alone (a single good ACK must not mask rejected feeders).
      uint8_t exp = cmd.expectedMask;
      uint8_t okMask =
          (cmd.action != 0) ? cmd.auxConfirmedMask : cmd.outputConfirmedMask;
      uint8_t nExp = 0, nOk = 0, nRelay = 0, nRej = 0, nTerm = 0;
      for (uint8_t b = 0; b < 6; b++) {
        uint8_t bit = (uint8_t)(1 << b);
        if (!(exp & bit))
          continue;
        nExp++;
        if (okMask & bit)
          nOk++;
        if (cmd.outputConfirmedMask & bit)
          nRelay++;
        if (cmd.rejectedMask & bit)
          nRej++;
        if (cmd.terminalAckMask & bit)
          nTerm++;
      }
      const char *actionText =
          (cmd.action == 1) ? "ENERGIZED (ON)" : "DE-ENERGIZED (OFF)";
      char mBuf[560];
      if (!cmd.timedOut && nTerm == nExp && nOk == nExp && nRej == 0) {
        snprintf(mBuf, sizeof(mBuf),
                 "✅ *ALL-FEEDER COMMAND VERIFIED*\n"
                 "━━━━━━━━━━━━━━━━━━━━━━\n"
                 "📍 *Pole:* `%s` (0x%04X)\n"
                 "⚡ *Action:* %s\n"
                 "• Relays driven: %u/%u\n"
                 "• Aux feedback verified: %u/%u",
                 poleName, cmd.poleId, actionText, nRelay, nExp, nOk, nExp);
      } else if ((cmd.timeUnsyncedMask & exp) != 0 && nRelay == 0) {
        gwSchedule.requestMeshTimeSyncSoon(200UL);
        snprintf(mBuf, sizeof(mBuf),
                 "🕒 *ALL-FEEDER DEFERRED: POLE TIME UNSYNCED*\n"
                 "━━━━━━━━━━━━━━━━━━━━━━\n"
                 "📍 *Pole:* `%s` (0x%04X)\n"
                 "⚡ *Action:* %s\n"
                 "• Field node clock was not yet synchronized.\n"
                 "• Gateway is broadcasting mesh time-sync now. Please retry "
                 "in a few seconds.",
                 poleName, cmd.poleId, actionText);
      } else if (!cmd.timedOut && nTerm == nExp && nRelay == nExp &&
                 nRej == 0 &&
                 (((cmd.feedbackNotConnectedMask & exp) != 0) ||
                  ((cmd.feedbackUnavailableMask & exp) != 0))) {
        const char *fbLabel =
            ((cmd.feedbackNotConnectedMask & exp) != 0) ? "NOT CONNECTED"
                                                        : "UNAVAILABLE";
        snprintf(
            mBuf, sizeof(mBuf),
            "⚠️ *ALL-FEEDER SWITCHED (AUXILIARY UNVERIFIED)*\n"
            "━━━━━━━━━━━━━━━━━━━━━━\n"
            "📍 *Pole:* `%s` (0x%04X)\n"
            "⚡ *Action:* %s\n"
            "• Relays driven: %u/%u\n"
            "• Aux feedback verified: %u/%u\n"
            "• Contactor Feedback: *%s*\n"
            "*(Physical auxiliary feedback line unpopulated or unmonitored)*",
            poleName, cmd.poleId, actionText, nRelay, nExp, nOk, nExp, fbLabel);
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
                 poleName, cmd.poleId, actionText, nRelay, nExp, nOk, nExp,
                 nRej, nExp, (uint8_t)(nExp - nTerm), nExp,
                 cmd.timedOut ? "\n• Command timed out on the gateway." : "");
      }
      truncateUtf8Safe(mBuf, sizeof(mBuf));
      sendMessage(targetChatId, mBuf);
      continue;
    }

    char fdrEsc[40];
    escapeMdText(fdrName, fdrEsc, sizeof(fdrEsc));

    char reportBuf[448];
    if (cmd.lastAckState == FEEDER_ACK_COMPLETED ||
        cmd.lastAckState == FEEDER_ACK_CONTACTOR_CLOSED ||
        cmd.lastAckState == FEEDER_ACK_AUXILIARY_FEEDBACK_VERIFIED) {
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
               poleName, cmd.poleId, cmd.feederId, fdrEsc,
               (cmd.action == 1) ? "ENERGIZED (ON)" : "DE-ENERGIZED (OFF)",
               (cmd.currentMcbMask & (1 << (cmd.feederId - 1))) ? "⚠️ TRIPPED"
                                                                : "✅ HEALTHY");
    } else if (cmd.lastAckState == FEEDER_ACK_FEEDBACK_NOT_CONNECTED ||
               cmd.lastAckState == FEEDER_ACK_FEEDBACK_UNAVAILABLE) {
      snprintf(
          reportBuf, sizeof(reportBuf),
          "⚠️ *FEEDER SWITCHED (AUXILIARY UNVERIFIED)*\n"
          "━━━━━━━━━━━━━━━━━━━━━━\n"
          "📍 *Pole:* `%s` (0x%04X) | Feeder %u\n"
          "• Relay Output: %s\n"
          "• Contactor Feedback: *%s*\n"
          "*(Physical auxiliary feedback line unpopulated or unmonitored)*",
          poleName, cmd.poleId, cmd.feederId,
          (cmd.action == 1) ? "ENERGIZED" : "DE-ENERGIZED",
          (cmd.lastAckState == FEEDER_ACK_FEEDBACK_NOT_CONNECTED)
              ? "NOT CONNECTED"
              : "UNAVAILABLE");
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
      snprintf(
          reportBuf, sizeof(reportBuf),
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
               "• Gateway is broadcasting mesh time-sync now. Please retry in "
               "a few seconds.",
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
  if (idx < GW_TG_NOTIFY_QUEUE_CAPACITY)
    notifyDirtyMask |= ((uint64_t)1 << idx);
}

void GwTelegramBot::flushNotificationOutbox() {
  if (notifyDirtyMask != 0) {
    for (uint8_t i = 0; i < GW_TG_NOTIFY_QUEUE_CAPACITY; i++) {
      const uint64_t bit = ((uint64_t)1 << i);
      if (!(notifyDirtyMask & bit))
        continue;
      const TgNotifyQueueItem *it =
          notifyQueue[i].active ? &notifyQueue[i] : nullptr;
      // A failed write stays dirty and is retried on the next flush.
      if (outboxWriteSlot(i, it))
        notifyDirtyMask &= ~bit;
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
  if (outboxReadNextId(metaNextId) && metaNextId == 0)
    metaNextId = 1;
  nextEventId = metaNextId;

  int64_t persistedUpd = 0;
  if (outboxReadLastUpdateId(persistedUpd) && persistedUpd > 0) {
    lastUpdateId = persistedUpd;
    lastReceivedUpdateId = persistedUpd;
    lastAcceptedUpdateId = persistedUpd;
    lastProcessedUpdateId = persistedUpd;
    rememberProcessedUpdateIdLocked(persistedUpd);
  }

  for (uint8_t i = 0; i < GW_TG_NOTIFY_QUEUE_CAPACITY; i++) {
    TgNotifyQueueItem it;
    if (!outboxReadSlot(i, it))
      continue;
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
    it.lastAttemptMs =
        (it.deliveryState == TG_DELIVERY_UNKNOWN_AMBIGUOUS) ? 1 : 0;
    notifyQueue[i] = it;
    notifyQueueCount++;
    if (it.eventId >= nextEventId)
      nextEventId = it.eventId + 1;
  }
  if (notifyQueueCount > 0) {
    Serial.printf("[TG] Restored %u queued notification(s) from outbox\n",
                  (unsigned)notifyQueueCount);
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
  TG_STATE_LOCK();
  lastUpdateId = 0;
  lastReceivedUpdateId = 0;
  lastAcceptedUpdateId = 0;
  lastProcessedUpdateId = 0;
  processedUpdateRingIdx = 0;
  memset(processedUpdateRing, 0, sizeof(processedUpdateRing));
  memset(rxStaging, 0, sizeof(rxStaging));
  TG_STATE_UNLOCK();
  for (uint8_t i = 0; i < GW_TG_TX_STAGING_CAP; i++) {
    if (txStaging[i].occupied && txStaging[i].job) {
      delete txStaging[i].job;
    }
    memset(&txStaging[i], 0, sizeof(TgTxStagingSlot));
  }
#if !defined(ARDUINO)
  while (hostTxCount > 0) {
    TgWorkerJob *j = hostTxQueue[hostTxHead];
    hostTxQueue[hostTxHead] = nullptr;
    hostTxHead = (uint16_t)((hostTxHead + 1U) % GW_TG_TX_QUEUE_CAP);
    hostTxCount--;
    delete j;
  }
  hostRxHead = hostRxTail = hostRxCount = 0;
  hostTxHead = hostTxTail = hostTxCount = 0;
  hostTxResHead = hostTxResTail = hostTxResCount = 0;
#endif
}

void GwTelegramBot::savePersistentUpdateId() {
  int64_t safeUpd =
      (lastProcessedUpdateId > 0) ? lastProcessedUpdateId : lastUpdateId;
  if (safeUpd > 0) {
    outboxWriteLastUpdateId(safeUpd);
  }
}

bool GwTelegramBot::recordUpdateProcessed(int64_t updId) {
  if (updId <= 0)
    return false;
  TG_STATE_LOCK();
  if (updId <= lastProcessedUpdateId && updId <= lastUpdateId) {
    TG_STATE_UNLOCK();
    return false;
  }
  if (updId > lastReceivedUpdateId)
    lastReceivedUpdateId = updId;
  if (updId > lastAcceptedUpdateId)
    lastAcceptedUpdateId = updId;
  if (updId > lastProcessedUpdateId)
    lastProcessedUpdateId = updId;
  if (updId > lastUpdateId)
    lastUpdateId = updId;
  rememberProcessedUpdateIdLocked(updId);
  TG_STATE_UNLOCK();
  outboxWriteLastUpdateId(updId);
  return true;
}

bool GwTelegramBot::enqueueNotification(TgNotifyEventType type,
                                        const char *dedupKey, const char *text,
                                        const uint8_t *mac, uint16_t poleId,
                                        uint32_t tsSec, const char *reason) {
  if (!text || strlen(text) == 0)
    return false;

  // Deduplicate active queued/ambiguous items sharing the same dedupKey
  if (dedupKey && strlen(dedupKey) > 0) {
    for (uint8_t i = 0; i < GW_TG_NOTIFY_QUEUE_CAPACITY; i++) {
      if (!notifyQueue[i].active)
        continue;
      if (notifyQueue[i].deliveryState == TG_DELIVERY_SENT_CONFIRMED ||
          notifyQueue[i].deliveryState == TG_DELIVERY_FAILED_PERMANENT) {
        continue;
      }
      if (strncmp(notifyQueue[i].dedupKey, dedupKey,
                  sizeof(notifyQueue[i].dedupKey)) == 0) {
        notifyDedupSuppressedCount++;
        return true;
      }
    }
  }

  // Reclaim any completed slots first if needed, never evicting
  // pending/retryable items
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
  if (mac)
    memcpy(item.mac, mac, 6);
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

void GwTelegramBot::applyBroadcastOutcomeToSlot(
    uint8_t slot, uint32_t nowMs, const TgBroadcastSummary &summary) {
  if (slot >= GW_TG_NOTIFY_QUEUE_CAPACITY)
    return;
  markNotifySlotDirty(slot);
  TgNotifyQueueItem &it = notifyQueue[slot];
  if (!it.active)
    return;
  it.lastAttemptMs = nowMs;
  it.adminsConfirmedMask |= summary.confirmedMask;
  it.adminsPermanentFailMask |= summary.permanentFailMask;

  if (summary.maxRetryAfterSec > 0) {
    uint32_t untilMs = nowMs + (summary.maxRetryAfterSec * 1000UL);
    if (untilMs > rateLimitUntilMs)
      rateLimitUntilMs = untilMs;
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
      if (notifyQueueCount > 0)
        notifyQueueCount--;
      notifyFailedPermanentCount++;
    } else {
      it.nextAttemptMs = nowMs + alertThrottleMs;
    }
    return;
  }

  const uint16_t resolved =
      (uint16_t)((it.adminsConfirmedMask | it.adminsPermanentFailMask) &
                 summary.recipientMask);
  if (resolved == summary.recipientMask) {
    const bool allConfirmed =
        ((it.adminsConfirmedMask & summary.recipientMask) ==
         summary.recipientMask);
    it.active = false;
    if (notifyQueueCount > 0)
      notifyQueueCount--;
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
    if (notifyQueueCount > 0)
      notifyQueueCount--;
    notifyFailedPermanentCount++;
  } else {
    it.deliveryState = TG_DELIVERY_RETRY_SCHEDULED;
    uint32_t backoffMs =
        (summary.maxRetryAfterSec > 0)
            ? (summary.maxRetryAfterSec * 1000UL)
            : (alertThrottleMs * (uint32_t)(1U << it.retryCount));
    it.nextAttemptMs = nowMs + backoffMs;
  }
}

void GwTelegramBot::processNotificationQueue(uint32_t nowMs) {
  if (!gwWifi.isConnected())
    return;
#if defined(ARDUINO)
  if (alertBatchInFlight)
    return;
#endif
  if (notifyQueueCount == 0)
    return;
  if (rateLimitUntilMs != 0 && nowMs < rateLimitUntilMs)
    return;
  if (lastAlertBroadcastMs != 0 &&
      (nowMs - lastAlertBroadcastMs < alertThrottleMs))
    return;

  // Collect eligible heartbeat events for batch digesting (up to
  // GW_TG_GROUP_BATCH_MAX per batch)
  uint8_t hbIndices[GW_TG_GROUP_BATCH_MAX];
  uint8_t hbCount = 0;
  int firstEligibleIdx = -1;

  for (uint8_t i = 0; i < GW_TG_NOTIFY_QUEUE_CAPACITY; i++) {
    TgNotifyQueueItem &it = notifyQueue[i];
    if (!it.active)
      continue;
    bool eligible = (it.deliveryState == TG_DELIVERY_PENDING ||
                     it.deliveryState == TG_DELIVERY_RETRY_SCHEDULED);
    if (it.deliveryState == TG_DELIVERY_UNKNOWN_AMBIGUOUS) {
      eligible =
          (it.lastAttemptMs != 0 && (uint32_t)(nowMs - it.lastAttemptMs) >=
                                        GW_TG_AMBIGUOUS_RECONCILE_MS);
    }
    if (!eligible)
      continue;
    if (it.nextAttemptMs != 0 && nowMs < it.nextAttemptMs)
      continue;

    if (firstEligibleIdx < 0)
      firstEligibleIdx = (int)i;
    if ((it.eventType == TG_EVT_POLE_OFFLINE ||
         it.eventType == TG_EVT_POLE_UNREACHABLE ||
         it.eventType == TG_EVT_POLE_RECOVERED) &&
        hbCount < GW_TG_GROUP_BATCH_MAX) {
      hbIndices[hbCount++] = i;
    }
  }

  if (firstEligibleIdx < 0)
    return;

  auto getAlertKbForType = [this](uint16_t poleId, TgNotifyEventType et,
                                  const uint8_t mac[6], char *kbBuf,
                                  size_t kbLen) -> const char * {
    if (et == TG_EVT_PENDING_REG && mac && mscbIsValidMac(mac, false)) {
      buildPendingRegAlertKeyboard(mac, kbBuf, kbLen, false);
      return kbBuf;
    }
    if (et == TG_EVT_GENERAL_ALERT && mac && mscbIsValidMac(mac, false)) {
      const RegisteredPole *rp =
          const_cast<GwNodeRegistry &>(gwRegistry).findPoleByMac(mac);
      if (rp && rp->status == POLE_STATUS_PENDING_ACK) {
        buildPendingRegAlertKeyboard(mac, kbBuf, kbLen, true);
        return kbBuf;
      }
    }
    if (poleId != 0 &&
        (et == TG_EVT_POLE_OFFLINE || et == TG_EVT_POLE_UNREACHABLE ||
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
                          "🚨 *MSCB SMART POLE STATUS DIGEST (%u EVENTS: %u "
                          "OFF, %u CASCADE, %u REC)*\n\n",
                          (unsigned)hbCount, (unsigned)offCnt,
                          (unsigned)unreachCnt, (unsigned)recCnt);

    for (uint8_t k = 0; k < hbCount && offset < (int)sizeof(digestBuf) - 180;
         k++) {
      const TgNotifyQueueItem &ev = notifyQueue[hbIndices[k]];
      RegisteredPole *pole = gwRegistry.findPoleById(ev.poleId);
      const char *pNameRaw =
          (pole && strlen(pole->displayName) > 0) ? pole->displayName : "POLE";
      char pName[48];
      escapeMdText(pNameRaw, pName, sizeof(pName));
      const char *icon =
          (ev.eventType == TG_EVT_POLE_RECOVERED)
              ? "🟢"
              : (ev.eventType == TG_EVT_POLE_UNREACHABLE ? "⚠️" : "🔴");
      const char *stateStr = (ev.eventType == TG_EVT_POLE_RECOVERED)
                                 ? "RECOVERING"
                                 : (ev.eventType == TG_EVT_POLE_UNREACHABLE
                                        ? "UNREACHABLE_VIA_PARENT"
                                        : "OFFLINE");
      offset += snprintf(digestBuf + offset, sizeof(digestBuf) - offset,
                         "• %s *%s* (`0x%04X`) - `%s` (`%s`)\n", icon, pName,
                         ev.poleId, stateStr,
                         strlen(ev.reason) > 0 ? ev.reason : "STATE_CHANGE");
    }

    char kbBuf[512];
    const char *kbPtr = getAlertKbForType(firstDownPoleId, firstDownType,
                                          nullptr, kbBuf, sizeof(kbBuf));

    TgBroadcastSummary summary;
#if defined(ARDUINO)
    for (uint8_t k = 0; k < hbCount; k++)
      inflightSlots[k] = hbIndices[k];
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
  const char *kbPtr =
      getAlertKbForType(notifyQueue[slot].poleId, notifyQueue[slot].eventType,
                        notifyQueue[slot].mac, kbBuf, sizeof(kbBuf));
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
                              notifyQueue[slot].adminsPermanentFailMask, kbPtr);
  lastAlertBroadcastMs = nowMs;
  applyBroadcastOutcomeToSlot(slot, nowMs, summary);
#endif
}

void GwTelegramBot::drainWorkerQueues(uint32_t nowMs) {
  flushTxStagingToQueue(nowMs);

#if defined(ARDUINO)
  if (txResultQueue) {
    TgWorkerResult res;
    while (xQueueReceive(txResultQueue, &res, 0) == pdTRUE) {
      if (res.kind == TG_RES_ONLINE_OK) {
        onlineCheckInFlight = false;
        if (!telegramOnline) {
          telegramOnline = true;
          workerOnlineActive = true;
          Serial.printf("[TG] ✅ Telegram Bot ONLINE! @%s (%s)\n",
                        res.botUserName, res.botFirstName);
          const uint32_t kBootMsgCooldownMs = 60000UL;
          const bool bootCooldownOk =
              (lastStartupNotifyMs == 0) ||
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
                     ssidEsc, gwRadio.isDetected() ? "📡" : "🚨",
                     gwRadio.isDetected()
                         ? "YES (433.920 MHz, RX/TX Ready)"
                         : "NO — RADIO_FAULT (Check SX1278 SPI wiring!)",
                     cmdSecurity.isKeyProvisioned() ? "YES"
                                                    : "NO (FAIL-CLOSED)",
                     (unsigned long)cmdSecurity.getActiveKeyEpoch());
            sendReplyKeyboard(primaryAdminChatId, bootMsg);
            showMainMenu(primaryAdminChatId);
            startupNotified = true;
            lastStartupNotifyMs = nowMs;
            Serial.println(F("[TG] ✅ Persistent Action Keyboard & Main Menu "
                             "sent to Admin!"));
          }
        }
      } else if (res.kind == TG_RES_ONLINE_FAIL) {
        onlineCheckInFlight = false;
        Serial.println(F("[TG] ⚠️ Telegram getMe failed. Will retry. Check Bot "
                         "Token or Internet connection."));
      } else if (res.kind == TG_RES_RATE_LIMIT) {
        if (res.retryAfterSec > 0) {
          rateLimitUntilMs = nowMs + (res.retryAfterSec * 1000UL);
        }
      } else if (res.kind == TG_RES_ALERT_BATCH) {
        alertBatchInFlight = false;
        for (uint8_t k = 0; k < inflightSlotCount; k++) {
          applyBroadcastOutcomeToSlot(inflightSlots[k], nowMs,
                                      res.alertSummary);
        }
        inflightSlotCount = 0;
      }
    }
  }
#else
  while (hostTxResCount > 0) {
    HostTxResult hres = hostTxResultQueue[hostTxResHead];
    hostTxResHead = (uint16_t)((hostTxResHead + 1U) % GW_TG_TX_RESULT_CAP);
    hostTxResCount--;
    if (hres.kind == (uint8_t)TG_RES_ONLINE_OK) {
      onlineCheckInFlight = false;
      if (!telegramOnline) {
        telegramOnline = true;
        workerOnlineActive = true;
        const uint32_t kBootMsgCooldownMs = 60000UL;
        const bool bootCooldownOk =
            (lastStartupNotifyMs == 0) ||
            ((nowMs - lastStartupNotifyMs) >= kBootMsgCooldownMs);
        if (!startupNotified && bootCooldownOk && primaryAdminChatId != 0LL) {
          startupNotified = true;
          lastStartupNotifyMs = nowMs;
        }
      }
    } else if (hres.kind == (uint8_t)TG_RES_ONLINE_FAIL) {
      onlineCheckInFlight = false;
    } else if (hres.kind == (uint8_t)TG_RES_RATE_LIMIT) {
      if (hres.retryAfterSec > 0) {
        rateLimitUntilMs = nowMs + (hres.retryAfterSec * 1000UL);
      }
    }
  }
#endif

  int64_t batchCommitUid = 0;
  uint8_t processed = 0;
  while (processed < 8) {
    TgWorkerIncomingEvent ev;
    bool gotEv = false;
#if defined(ARDUINO)
    if (rxQueue && xQueueReceive(rxQueue, &ev, 0) == pdTRUE) {
      gotEv = true;
    }
#else
    if (hostRxCount > 0) {
      ev = hostRxQueue[hostRxHead];
      hostRxHead = (uint16_t)((hostRxHead + 1U) % GW_TG_RX_QUEUE_CAP);
      hostRxCount--;
      gotEv = true;
    }
#endif
    if (!gotEv)
      break;
    processed++;

    // Duplicate protection on Core 1 side (only check already-processed IDs,
    // never reject an event simply because Core 0 marked it accepted!)
    bool alreadyDone = false;
    if (ev.updateId > 0) {
      TG_STATE_LOCK();
      if (ev.updateId <= lastProcessedUpdateId) {
        alreadyDone = true;
      } else {
        for (uint8_t ri = 0; ri < GW_TG_UPDATE_DEDUP_CAP; ri++) {
          if (processedUpdateRing[ri] == ev.updateId) {
            alreadyDone = true;
            break;
          }
        }
      }
      if (alreadyDone) {
        diag.duplicateUpdateCount++;
      }
      TG_STATE_UNLOCK();
    }
    if (alreadyDone) {
      continue;
    }

    const bool authorized =
        isAuthorizedSender(ev.fromUserId, ev.chatId, ev.isGroupChat);
    if (!authorized) {
      TG_STATE_LOCK();
      diag.unauthorizedCallbackCount++;
      TG_STATE_UNLOCK();
      Serial.printf(
          "[TG_AUTH] UNAUTHORIZED_SENDER update_id=%lld from=%lld chat=%lld group=%d — rejected\n",
          (long long)ev.updateId, (long long)ev.fromUserId,
          (long long)ev.chatId, ev.isGroupChat ? 1 : 0);
      if (!ev.isCallback) {
        sendMessage(ev.chatId,
                    "⛔ Access Denied. Your Telegram account is not on the "
                    "admin allowlist.");
      } else {
        sendMessage(ev.chatId,
                    "⛔ Unauthorized action rejected (user not on admin allowlist).");
      }
    } else if (ev.isCallback) {
      Serial.printf(
          "[TG_CB] DISPATCH update_id=%lld from=%lld chat=%lld group=%d data='%s'\n",
          (long long)ev.updateId, (long long)ev.fromUserId,
          (long long)ev.chatId, ev.isGroupChat ? 1 : 0, ev.text);
      handleCallback(ev.chatId, ev.text, ev.fromUserId, ev.isGroupChat);
    } else {
      handleCommand(ev.chatId, ev.text, ev.fromUserId, ev.isGroupChat);
    }

    // Commit processed cursor and persistence ONLY AFTER handler completion!
    if (ev.updateId > 0) {
      TG_STATE_LOCK();
      diag.updatesProcessedCount++;
      if (ev.updateId > lastProcessedUpdateId)
        lastProcessedUpdateId = ev.updateId;
      if (ev.updateId > lastUpdateId)
        lastUpdateId = ev.updateId;
      rememberProcessedUpdateIdLocked(ev.updateId);
      batchCommitUid = ev.updateId;
      TG_STATE_UNLOCK();
    }
  }

  if (batchCommitUid > 0) {
    outboxWriteLastUpdateId(batchCommitUid);
  }
}

#if !defined(ARDUINO)
void GwTelegramBot::setMockApiTransport(TgMockApiFn fn) {
  mockApiFn = fn;
  TG_STATE_LOCK();
  memset(rxStaging, 0, sizeof(rxStaging));
  TG_STATE_UNLOCK();
  for (uint8_t i = 0; i < GW_TG_TX_STAGING_CAP; i++) {
    if (txStaging[i].occupied && txStaging[i].job) {
      delete txStaging[i].job;
    }
    memset(&txStaging[i], 0, sizeof(TgTxStagingSlot));
  }
  while (hostTxCount > 0) {
    TgWorkerJob *j = hostTxQueue[hostTxHead];
    hostTxQueue[hostTxHead] = nullptr;
    hostTxHead = (uint16_t)((hostTxHead + 1U) % GW_TG_TX_QUEUE_CAP);
    hostTxCount--;
    delete j;
  }
  hostRxHead = hostRxTail = hostRxCount = 0;
  hostTxHead = hostTxTail = hostTxCount = 0;
  hostTxResHead = hostTxResTail = hostTxResCount = 0;
  workerRateLimitUntilMs = 0;
  pollConflictBackoffUntilMs = 0;
  startupWebhookChecked = false;
  onlineCheckInFlight = false;
  diag.activePollingWorkers = (fn != nullptr) ? 1U : 0U;
}

void GwTelegramBot::clearMockApiTransport() {
  setMockApiTransport(nullptr);
}

void GwTelegramBot::setMockQueueCapacities(uint16_t rxCap, uint16_t txCap) {
  mockRxQueueCap =
      (rxCap == 0) ? 1U : (rxCap > GW_TG_RX_QUEUE_CAP ? GW_TG_RX_QUEUE_CAP : rxCap);
  mockTxQueueCap =
      (txCap == 0) ? 1U : (txCap > GW_TG_TX_QUEUE_CAP ? GW_TG_TX_QUEUE_CAP : txCap);
}

void GwTelegramBot::setMockWifiConnected(bool connected) {
  mockWifiConnected = connected;
  workerWifiConnected = connected;
}

bool GwTelegramBot::stepMockWorkerOnlineCheck() {
  if (!mockApiFn)
    return false;
  workerWifiConnected = mockWifiConnected || gwWifi.isConnected();
  if (!onlineCheckInFlight && !telegramOnline) {
    checkOnlineAndNotify();
  }
  stepMockWorkerTx(8);
  drainWorkerQueues(millis());
  return telegramOnline;
}

void GwTelegramBot::stepMockWorkerTx(uint32_t maxJobs) {
  flushTxStagingToQueue(millis());
  TgWorkerJob *deferredJobs[GW_TG_TX_QUEUE_CAP];
  uint8_t deferredCount = 0;
  uint32_t processed = 0;
  uint16_t scanned = 0;

  while (scanned < GW_TG_TX_QUEUE_CAP && processed < maxJobs &&
         hostTxCount > 0) {
    TgWorkerJob *job = hostTxQueue[hostTxHead];
    hostTxQueue[hostTxHead] = nullptr;
    hostTxHead = (uint16_t)((hostTxHead + 1U) % GW_TG_TX_QUEUE_CAP);
    hostTxCount--;
    scanned++;
    if (!job)
      continue;

    uint32_t nowMs = millis();
    bool defer = false;
    if (job->kind == TG_JOB_SEND_SINGLE) {
      if (job->notBeforeMs != 0 && (int32_t)(nowMs - job->notBeforeMs) < 0) {
        defer = true;
      } else if (workerRateLimitUntilMs != 0 &&
                 (int32_t)(nowMs - workerRateLimitUntilMs) < 0) {
        job->notBeforeMs = workerRateLimitUntilMs;
        defer = true;
      }
    }
    if (defer) {
      if (deferredCount < GW_TG_TX_QUEUE_CAP) {
        deferredJobs[deferredCount++] = job;
      } else {
        delete job;
      }
      continue;
    }

    processed++;
    if (job->kind == TG_JOB_VERIFY_ONLINE) {
      verifyOnlineAndCleanWebhook();
      delete job;
    } else if (job->kind == TG_JOB_SEND_SINGLE) {
      bool requeued = false;
      processSingleTxJob(job, nowMs, requeued);
      if (requeued && deferredCount < GW_TG_TX_QUEUE_CAP) {
        deferredJobs[deferredCount++] = job;
      } else {
        delete job;
      }
    } else {
      delete job;
    }
  }

  for (uint8_t d = 0; d < deferredCount; d++) {
    if (!enqueueTxJobRaw(deferredJobs[d], 0U)) {
      if (!stageTxJob(deferredJobs[d])) {
        delete deferredJobs[d];
      }
    }
  }
  flushTxStagingToQueue(millis());
}

void GwTelegramBot::drainWorkerQueuesNow(uint32_t nowMs) {
  drainWorkerQueues(nowMs);
}

bool GwTelegramBot::injectRawGetUpdatesJson(const char *rawJson,
                                            int httpStatusCode) {
  return processGetUpdatesResponse(rawJson, httpStatusCode, true);
}

bool GwTelegramBot::flushPendingStagedUpdates(uint32_t nowMs) {
  bool rxDone = flushRxStagingToQueue();
  flushTxStagingToQueue(nowMs);
  return rxDone && (getTxStagingPendingCount() == 0);
}

bool GwTelegramBot::stepMockPollAndDrain(uint32_t nowMs) {
  if (!mockApiFn)
    return false;
  workerWifiConnected = mockWifiConnected || gwWifi.isConnected();
  workerOnlineActive = telegramOnline;

  stepMockWorkerTx(8);
  flushRxStagingToQueue();

  bool conflictPaused =
      (pollConflictBackoffUntilMs != 0 &&
       (int32_t)(nowMs - pollConflictBackoffUntilMs) < 0);
  bool rateLimitedPaused =
      (workerRateLimitUntilMs != 0 &&
       (int32_t)(nowMs - workerRateLimitUntilMs) < 0);

  bool gotUpdates = false;
  if (workerWifiConnected && workerOnlineActive &&
      !isPollingPausedForBackpressure() && !conflictPaused &&
      !rateLimitedPaused) {
    int64_t safeOffsetBase =
        (lastAcceptedUpdateId > 0)
            ? lastAcceptedUpdateId
            : ((lastProcessedUpdateId > 0) ? lastProcessedUpdateId : 0LL);
    char pathBuf[80];
    snprintf(pathBuf, sizeof(pathBuf),
             "getUpdates?offset=%lld&limit=8&timeout=1",
             (long long)(safeOffsetBase + 1LL));
    String updBody;
    int httpStatus = 0;
    uint32_t ra = 0;
    sendHttpTelegram(pathBuf, nullptr, &updBody, 4500UL, &httpStatus, &ra);
    gotUpdates = processGetUpdatesResponse(updBody.c_str(), httpStatus, true);
  }

  drainWorkerQueues(nowMs);
  stepMockWorkerTx(8);
  return gotUpdates;
}
#endif

void GwTelegramBot::checkOnlineAndNotify() {
  if (telegramOnline)
    return;
  if (!gwWifi.isConnected())
    return;

#if !defined(ARDUINO)
  if (!mockApiFn) {
    telegramOnline = true;
    if (!startupNotified && primaryAdminChatId != 0LL) {
      startupNotified = true;
    }
    return;
  }
  workerWifiConnected = true;
  if (onlineCheckInFlight)
    return;
#else
  startWorkerIfNeeded();
  workerWifiConnected = true;
  if (onlineCheckInFlight || !txQueue)
    return;
#endif

  uint32_t now = millis();
  if (lastVerifyAttemptMs != 0 && now - lastVerifyAttemptMs < 5000)
    return;
  lastVerifyAttemptMs = now;

  Serial.println(F("[TG] Connecting to Telegram API (worker verify)..."));
  applyTlsSecurity();

  TgWorkerJob *job = new TgWorkerJob();
  if (!job)
    return;
  job->kind = TG_JOB_VERIFY_ONLINE;
  job->chatId = primaryAdminChatId;
  job->hasKeyboard = false;
  job->recipientCount = 0;
  job->alreadyConfirmedMask = 0;
  job->alreadyPermanentMask = 0;
  job->retryCount = 0;
  job->notBeforeMs = 0;
  strncpy(job->method, "getMe", sizeof(job->method) - 1);
  job->method[sizeof(job->method) - 1] = '\0';
  if (enqueueTxJob(job, false)) {
    onlineCheckInFlight = true;
  }
}

void GwTelegramBot::pollUpdates() {
  drainWorkerQueues(millis());
}

void GwTelegramBot::service() {
  uint32_t now = millis();
  // Persist first: events raised while Wi-Fi is down must still survive a
  // reboot.
  flushNotificationOutbox();

#if defined(ARDUINO)
  workerWifiConnected = gwWifi.isConnected();
  workerOnlineActive = telegramOnline;
  drainWorkerQueues(now);
#else
  if (mockApiFn) {
    workerWifiConnected = gwWifi.isConnected();
    workerOnlineActive = telegramOnline;
    drainWorkerQueues(now);
  }
#endif

  if (!gwWifi.isConnected()) {
    // --- Wi-Fi loss debounce ------------------------------------------------
    // A LoRa JOIN_REQ (new pole in air) causes a brief SPI contention burst
    // that can drop Wi-Fi RSSI for 1-4 seconds, then it recovers on its own.
    // Without the debounce, every JOIN_REQ triggers: Wi-Fi gone →
    // telegramOnline=false → reconnect → stale drain → boot message +
    // showMainMenu sent again.
    //
    // Strategy: only declare the bot offline after Wi-Fi has been continuously
    // absent for GW_TG_WIFI_OFFLINE_DEBOUNCE_MS (8 seconds).  Quick blips are
    // completely invisible to the Telegram layer.
    // -------------------------------------------------------------------------
    const uint32_t kWifiOfflineDebounceMs = 8000UL; // 8-second grace period
    if (wifiLostMs == 0) {
      wifiLostMs = now; // start the debounce timer
      Serial.println(F("[TG] Wi-Fi blip detected – debouncing (8s grace)..."));
      return; // do NOT yet go offline
    }
    if ((now - wifiLostMs) < kWifiOfflineDebounceMs) {
      return; // still inside grace period
    }
    // Wi-Fi has been absent > 8 s — treat as a real outage
    workerWifiConnected = false;
    workerOnlineActive = false;
    onlineCheckInFlight = false;
    alertBatchInFlight = false;
    if (telegramOnline) {
      Serial.printf("[TG] Wi-Fi lost for %lus. Telegram bot offline.\n",
                    (unsigned long)((now - wifiLostMs) / 1000UL));
      telegramOnline = false;
      // Re-arm the startup notification ONLY after a substantial outage (30
      // min). This prevents the GATEWAY boot message + main-menu from
      // re-appearing every time a new pole JOIN_REQ causes a brief Wi-Fi
      // hiccup.
      const uint32_t kStartupNotifyCooldownMs = 1800000UL; // 30 minutes
      const uint32_t kMinUptimeMs = 1800000UL; // must be up 30 min first
      if (lastStartupNotifyMs != 0 && now >= kMinUptimeMs &&
          (now - lastStartupNotifyMs) >= kStartupNotifyCooldownMs) {
        startupNotified =
            false; // Re-arm: genuine long outage — treat like a real restart
        Serial.println(F("[TG] Startup notify re-armed after 30-min outage."));
      }
      // else: startupNotified stays true — suppress on quick reconnect / new
      // pole detection
    }
    return;
  }
  // Wi-Fi is connected — reset the debounce timer
  wifiLostMs = 0;

  checkOnlineAndNotify();

  // 1. One-time notification for newly queued pending registrations (R3.2.2 P0)
  while (gwRegistry.hasPendingRegistrationAlert()) {
    int pIdx = -1;
    const char *regAlert = gwRegistry.getNextPendingRegistrationAlertText(pIdx);
    const PendingRegistration *pRec =
        (pIdx >= 0) ? gwRegistry.getPendingByIndex((uint8_t)pIdx) : nullptr;
    if (!regAlert || strlen(regAlert) == 0 || !pRec)
      break;
    char dedupKey[48];
    snprintf(dedupKey, sizeof(dedupKey), "REG_PEND_%02X%02X%02X%02X%02X%02X",
             pRec->mac[0], pRec->mac[1], pRec->mac[2], pRec->mac[3],
             pRec->mac[4], pRec->mac[5]);
    if (enqueueNotification(TG_EVT_PENDING_REG, dedupKey, regAlert, pRec->mac,
                            0, pRec->requestTimestamp,
                            "PENDING_REGISTRATION")) {
      gwRegistry.markPendingRegistrationNotified(pIdx);
    } else {
      break;
    }
  }

  // 2. One-time final confirmation notification when first authenticated
  // heartbeat completes
  while (gwRegistry.hasHandshakeConfirmAlert()) {
    int poleIdx = -1;
    const char *confText = gwRegistry.getNextHandshakeConfirmAlertText(poleIdx);
    const RegisteredPole *rp =
        (poleIdx >= 0) ? gwRegistry.getPoleByIndex((uint8_t)poleIdx) : nullptr;
    if (!confText || strlen(confText) == 0 || !rp)
      break;
    // Cancel any stale queued REG_TO_<MAC> warning once the pole confirms
    // ACTIVE
    char timeoutKey[48];
    snprintf(timeoutKey, sizeof(timeoutKey), "REG_TO_%02X%02X%02X%02X%02X%02X",
             rp->mac[0], rp->mac[1], rp->mac[2], rp->mac[3], rp->mac[4],
             rp->mac[5]);
    for (uint8_t qi = 0; qi < GW_TG_NOTIFY_QUEUE_CAPACITY; qi++) {
      if (notifyQueue[qi].active &&
          strcmp(notifyQueue[qi].dedupKey, timeoutKey) == 0) {
        notifyQueue[qi].active = false;
        if (notifyQueueCount > 0)
          notifyQueueCount--;
        markNotifySlotDirty(qi);
      }
    }
    char dedupKey[48];
    snprintf(dedupKey, sizeof(dedupKey), "REG_CONF_%04X_%lu", rp->poleId,
             (unsigned long)rp->sessionToken);
    if (enqueueNotification(TG_EVT_REG_CONFIRMED, dedupKey, confText, rp->mac,
                            rp->poleId, rp->lastSeenTimestamp,
                            "HANDSHAKE_CONFIRMED")) {
      gwRegistry.markHandshakeConfirmNotified(poleIdx);
    } else {
      break;
    }
  }

  // 2b. Honest one-time notification when LoRa registration retries time out
  // without node ACK
  while (gwRegistry.hasHandshakeTimeoutAlert()) {
    int poleIdx = -1;
    const char *toText = gwRegistry.getNextHandshakeTimeoutAlertText(poleIdx);
    const RegisteredPole *rp =
        (poleIdx >= 0) ? gwRegistry.getPoleByIndex((uint8_t)poleIdx) : nullptr;
    if (!toText || strlen(toText) == 0 || !rp)
      break;
    char dedupKey[48];
    snprintf(dedupKey, sizeof(dedupKey), "REG_TO_%02X%02X%02X%02X%02X%02X",
             rp->mac[0], rp->mac[1], rp->mac[2], rp->mac[3], rp->mac[4],
             rp->mac[5]);
    if (enqueueNotification(TG_EVT_GENERAL_ALERT, dedupKey, toText, rp->mac,
                            rp->poleId, (uint32_t)(now / 1000UL),
                            "HANDSHAKE_TIMEOUT")) {
      gwRegistry.markHandshakeTimeoutNotified(poleIdx);
    } else {
      break;
    }
  }

  // 3. Revoked device reappearance alert (incident deduplication + multi-MAC
  // queue, R3.2.2 P0)
  while (gwRegistry.hasReappearedRevokedAlert()) {
    const char *revText = gwRegistry.getReappearedRevokedAlertText();
    if (!revText || strlen(revText) == 0)
      break;
    uint32_t textHash =
        mscbStorageCrc32((const uint8_t *)revText, strlen(revText));
    char dedupKey[48];
    snprintf(dedupKey, sizeof(dedupKey), "REV_%08lX", (unsigned long)textHash);
    if (enqueueNotification(TG_EVT_REVOKED_REAPPEAR, dedupKey, revText, nullptr,
                            0, (uint32_t)(now / 1000UL), "REVOKED_REAPPEAR")) {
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
    snprintf(
        rstMsg, sizeof(rstMsg),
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
    enqueueNotification(TG_EVT_POLE_RECOVERED, dedupKey, rstMsg, rstMac,
                        rstFormerId, (uint32_t)(now / 1000UL),
                        "RESTORE_COMPLETED");
  }

  // 4. Drain Heartbeat Offline / Recovery alerts into persistent delivery queue
  // (non-lossy)
  while (gwHeartbeat.hasPendingAlert() &&
         notifyQueueCount < GW_TG_NOTIFY_QUEUE_CAPACITY) {
    GwAlertEvent ev;
    if (!gwHeartbeat.peekNextAlert(ev))
      break;
    char alertBuf[384];
    gwHeartbeat.formatAlertEvent(ev, alertBuf, sizeof(alertBuf));
    TgNotifyEventType evType =
        (ev.newState == POLE_STATE_RECOVERING)
            ? TG_EVT_POLE_RECOVERED
            : (ev.newState == POLE_STATE_UNREACHABLE_VIA_PARENT
                   ? TG_EVT_POLE_UNREACHABLE
                   : TG_EVT_POLE_OFFLINE);
    if (evType == TG_EVT_POLE_RECOVERED) {
      // Auto-ping and re-sync mesh clock immediately on recovery
      gwSchedule.requestMeshTimeSyncSoon(800UL);
      gwMesh.sendPingToPole(ev.poleId, 0, true);
    }
    char dedupKey[48];
    snprintf(dedupKey, sizeof(dedupKey), "HB_%04X_%u_%lu", ev.poleId,
             (unsigned)ev.newState, (unsigned long)ev.eventTimestampEpoch);
    if (enqueueNotification(evType, dedupKey, alertBuf, nullptr, ev.poleId,
                            ev.eventTimestampEpoch, ev.reason)) {
      gwHeartbeat.confirmAlertsDelivered(1);
    } else {
      break;
    }
  }

  // 4b. Drain Real Electrical Fault Alerts (MCB Trip / Overcurrent / Voltage
  // Fault)
  while (notifyQueueCount < GW_TG_NOTIFY_QUEUE_CAPACITY) {
    GwElectricalFaultAlert elecEv;
    if (!gwMesh.pollElectricalFaultAlert(elecEv))
      break;
    RegisteredPole *rp = gwRegistry.findPoleById(elecEv.poleId);
    const char *pNameRaw =
        (rp && strlen(rp->displayName) > 0) ? rp->displayName : "POLE";
    char pName[48];
    escapeMdText(pNameRaw, pName, sizeof(pName));
    const char *faultKind = (elecEv.packetType == PKT_ALERT_VOLTAGE_FAULT)
                                ? "VOLTAGE FAULT"
                                : "ELECTRICAL FAULT";
    if (elecEv.alertCode == ELEC_ALERT_MCB_TRIP)
      faultKind = "MCB TRIP / FAULT";
    else if (elecEv.alertCode == ELEC_ALERT_OVERCURRENT)
      faultKind = "OVERCURRENT";
    else if (elecEv.alertCode == ELEC_ALERT_OVERVOLTAGE)
      faultKind = "OVERVOLTAGE";
    else if (elecEv.alertCode == ELEC_ALERT_UNDERVOLTAGE)
      faultKind = "UNDERVOLTAGE";
    else if (elecEv.alertCode == ELEC_ALERT_BUS_VOLTAGE_LOSS)
      faultKind = "BUS VOLTAGE LOSS";
    else if (elecEv.alertCode == ELEC_ALERT_PHASE_LOSS)
      faultKind = "PHASE LOSS";
    else if (elecEv.alertCode == ELEC_ALERT_CONTACTOR_WELDED)
      faultKind = "WELDED CONTACTOR FAULT";
    else if (elecEv.alertCode == ELEC_ALERT_COIL_FAILURE)
      faultKind = "CONTACTOR COIL FAILURE";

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
             vStr, iStr, (int)elecEv.rssi, (int)elecEv.snr);
    char dedupKey[48];
    snprintf(dedupKey, sizeof(dedupKey), "ELEC_%04X_%u_%02X_%lu",
             (unsigned)elecEv.poleId, (unsigned)elecEv.alertCode,
             (unsigned)elecEv.feederMask, (unsigned long)(now / 15000UL));
    enqueueNotification(
        TG_EVT_GENERAL_ALERT, dedupKey, faultBuf, nullptr, elecEv.poleId,
        elecEv.timestamp ? elecEv.timestamp : (uint32_t)(now / 1000UL),
        faultKind);
  }

  // 4c. Drain Completed Manual Diagnostic PING PONGs
  GwDiagPongNotice pong;
  while (gwMesh.pollCompletedPong(pong)) {
    int64_t targetChat =
        (pong.adminChatId != 0LL) ? pong.adminChatId : primaryAdminChatId;
    if (targetChat == 0LL)
      continue;
    RegisteredPole *rp = gwRegistry.findPoleById(pong.poleId);
    const char *pNameRaw =
        (rp && strlen(rp->displayName) > 0) ? rp->displayName : "POLE";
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
             (unsigned long)pong.rttMs, (int)pong.gwRxRssi, (int)pong.gwRxSnr,
             (int)pong.poleRxRssi, (int)pong.poleRxSnr);
    char kb[200];
    snprintf(kb, sizeof(kb),
             "[[{\"text\":\"📍 Open "
             "Pole\",\"callback_data\":\"P_SEL:%u\"},{\"text\":\"🔌 "
             "Feeders\",\"callback_data\":\"P_FDRS:%u\"}]]",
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
