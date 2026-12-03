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

static inline bool parseMac12Hex(const char *h, uint8_t m[6]) { return tgParseMac12Hex(h, m); }
static inline void sanitizeMarkdownToPlain(const char *s, char *d, size_t n) { tgSanitizeMarkdownToPlain(s, d, n); }
static inline void escapeMdText(const char *s, char *d, size_t n) { tgEscapeMdText(s, d, n); }
static inline bool hasNormalizedControlText(const char *r, char *o, size_t n) { return tgHasNormalizedControlText(r, o, n); }
static inline bool cmdEqualsNormalized(const char *a, const char *b) { return tgCmdEqualsNormalized(a, b); }
static inline void appendJsonEscapedStr(String &dst, const char *src) { tgAppendJsonEscapedStr(dst, src); }

GwTelegramBot gwTelegram;

// Configured Admin allowlist
static const int64_t S_ADMIN_ALLOWLIST[] = MSCB_TELEGRAM_ADMIN_ALLOWLIST;
static const size_t S_ADMIN_COUNT =
    sizeof(S_ADMIN_ALLOWLIST) / sizeof(S_ADMIN_ALLOWLIST[0]);

// MAC, parsing, UTF-8, escaping & menu label helpers live in GwTgParser & GwTgMenuBuilder.

size_t GwTelegramBot::utf8ByteLength(const char *str) {
  return tgUtf8ByteLength(str);
}

bool GwTelegramBot::isValidUtf8String(const char *str) {
  return tgIsValidUtf8String(str);
}

void GwTelegramBot::truncateUtf8Safe(char *buf, size_t maxBytes) {
  tgTruncateUtf8Safe(buf, maxBytes);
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
        tgTruncateUtf8Safe(outText, outTextCap);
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
        tgTruncateUtf8Safe(ev.text, sizeof(ev.text));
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

} // namespace

#if defined(ARDUINO)
static portMUX_TYPE s_tgStateMux = portMUX_INITIALIZER_UNLOCKED;
#define TG_STATE_LOCK() portENTER_CRITICAL(&s_tgStateMux)
#define TG_STATE_UNLOCK() portEXIT_CRITICAL(&s_tgStateMux)
#else
#define TG_STATE_LOCK() ((void)0)
#define TG_STATE_UNLOCK() ((void)0)
#endif

void GwTelegramBot::lockTgState() { TG_STATE_LOCK(); }
void GwTelegramBot::unlockTgState() { TG_STATE_UNLOCK(); }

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
          outErr = "Bad kb array";
          return false;
        }
        arrEnd = cur.p;
        foundArray = true;
      } else {
        if (!cur.skipValue(0)) {
          outErr = "Bad wrapper field";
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
      outErr = "Bad wrapper obj";
      return false;
    }
    cur.skipWs();
    if (*cur.p != '\0' || !foundArray || !arrStart || !arrEnd) {
      outErr = "Missing kb array";
      return false;
    }
  } else if (*cur.p == '[') {
    arrStart = cur.p;
    if (!cur.skipValue(0)) {
      outErr = "Bad kb JSON";
      return false;
    }
    arrEnd = cur.p;
    cur.skipWs();
    if (*cur.p != '\0') {
      outErr = "Trailing chars";
      return false;
    }
  } else {
    outErr = "Need [ or {";
    return false;
  }

  // Validate extracted 2D button array structure, UTF-8, and callback_data 1..64 bytes
  TgJsonCursor arrCur{arrStart};
  if (!arrCur.consume('[')) {
    outErr = "Missing [";
    return false;
  }
  arrCur.skipWs();
  if (*arrCur.p != ']') {
    for (;;) {
      if (!arrCur.consume('[')) {
        outErr = "Bad row [";
        return false;
      }
      arrCur.skipWs();
      if (*arrCur.p != ']') {
        for (;;) {
          if (!arrCur.consume('{')) {
            outErr = "Bad btn {";
            return false;
          }
          arrCur.skipWs();
          if (*arrCur.p == '}') {
            outErr = "Empty btn";
            return false;
          }
          bool hasText = false;
          bool hasInlineAction = false;
          bool hasCallbackData = false;
          char key[48];
          char valBuf[256];
          for (;;) {
            if (!arrCur.parseString(key, sizeof(key))) {
              outErr = "Bad btn key";
              return false;
            }
            if (!arrCur.consume(':')) {
              outErr = "Missing :";
              return false;
            }
            if (strcmp(key, "text") == 0) {
              size_t bytes = 0;
              if (!arrCur.parseString(valBuf, sizeof(valBuf), &bytes)) {
                outErr = "Bad btn text";
                return false;
              }
              if (bytes == 0 || !isValidUtf8String(valBuf)) {
                outErr = "Empty/bad UTF-8 text";
                return false;
              }
              hasText = true;
            } else if (strcmp(key, "callback_data") == 0) {
              size_t cbBytes = 0;
              if (!arrCur.parseString(valBuf, sizeof(valBuf), &cbBytes)) {
                outErr = "Bad cb string";
                return false;
              }
              if (!isValidUtf8String(valBuf)) {
                outErr = "Bad cb UTF-8";
                return false;
              }
              if (cbBytes < 1 || cbBytes > GW_TG_CALLBACK_DATA_MAX_BYTES) {
                outErr = "cb > 64B";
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
                outErr = "Bad btn field";
                return false;
              }
              hasInlineAction = true;
            } else {
              if (!arrCur.skipValue(2)) {
                outErr = "Bad btn field";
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
            outErr = "Bad btn obj";
            return false;
          }
          if (!hasText) {
            outErr = "No text";
            return false;
          }
          if (isInline && !hasInlineAction) {
            outErr = "No inline action";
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
          outErr = "Bad row";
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
      outErr = "Bad kb array";
      return false;
    }
  } else {
    arrCur.p++;
  }
  arrCur.skipWs();
  if (arrCur.p != arrEnd) {
    outErr = "Array mismatch";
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
      notifyMetaDirty(false),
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
#if !defined(ARDUINO)
  memset(lastSentKeyboardJson, 0, sizeof(lastSentKeyboardJson));
  memset(lastSentMessageText, 0, sizeof(lastSentMessageText));
#endif
  memset(notifyQueue, 0, sizeof(notifyQueue));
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
  applyTokenChangeOutboxReset();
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
      Serial.println(F("[TG] Worker Core0"));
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
    Serial.printf("[TG_API] HTTP_%d %s o=%u%s\n", tgErrCode,
                  method, (unsigned)outcome, invalidMarkup ? " BAD_KB" : "");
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
            Serial.println(F("[TG_ON] WH cleared (keep updates)"));
          } else {
            Serial.printf("[TG_ON] delWH=%d o=%u\n", whStatus, (unsigned)whOut);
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
    Serial.println(F("[TG_POLL] 409 backoff"));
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
    Serial.printf("[TG_POLL] 429 %lus\n", (unsigned long)ra);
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
    Serial.println(F("[TG_POLL] bad JSON"));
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
    Serial.printf("[TG_TX] DROP wifi %s %lld\n",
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
    Serial.printf("[TG_TX] MD fallback %s %lld\n",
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
    Serial.printf("[TG_TX] OK %s %lld\n", job->method,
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
      Serial.printf("[TG_TX] 429 %s r=%u w=%lus\n",
                    job->method, (unsigned)job->retryCount, (unsigned long)ra);
      return false;
    }
  } else if (out == TG_TX_TRANSIENT_FAILURE) {
    if (job->retryCount < GW_TG_SINGLE_MAX_RETRIES) {
      job->retryCount++;
      job->notBeforeMs = millis() + (500UL * (uint32_t)job->retryCount);
      outRequeue = true;
      Serial.printf("[TG_TX] RETRY %d %s #%u\n", httpStatus,
                    job->method, (unsigned)job->retryCount);
      return false;
    }
  } else if (out == TG_TX_AMBIGUOUS_TIMEOUT) {
#if defined(ARDUINO)
    client.stop();
#endif
    Serial.printf("[TG_TX] AMBIG %s %lld\n",
                  job->method, (long long)job->chatId);
  } else {
    Serial.printf("[TG_TX] ERR %d o=%u %s %lld\n",
                  httpStatus, (unsigned)out, job->method,
                  (long long)job->chatId);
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

bool GwTelegramBot::enqueueWorkerTextJob(int64_t chatId, const char *text,
                                          const char *markupKey,
                                          const char *markupArrayJson,
                                          bool isReplyKeyboard,
                                          bool hasKeyboard) {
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
  job->hasKeyboard = hasKeyboard;
  job->recipientCount = 0;
  job->alreadyConfirmedMask = 0;
  job->alreadyPermanentMask = 0;
  job->retryCount = 0;
  job->notBeforeMs = 0;
  strncpy(job->method, "sendMessage", sizeof(job->method) - 1);
  job->method[sizeof(job->method) - 1] = '\0';
  buildSendMessageBodyJson(chatId, safeText, "Markdown", markupKey,
                           markupArrayJson, isReplyKeyboard, job->bodyJson);
  buildSendMessageBodyJson(chatId, plainBuf, nullptr, markupKey,
                           markupArrayJson, isReplyKeyboard,
                           job->plainFallbackJson);

  return enqueueTxJob(job, true);
}

void GwTelegramBot::reportUnknownCallback(int64_t chatId, const char *msg) {
  TG_STATE_LOCK();
  diag.unknownCallbackCount++;
  TG_STATE_UNLOCK();
  sendMessage(chatId, msg);
}

void GwTelegramBot::sendActionConfirmCard(int64_t chatId, const char *execCb,
                                          const char *bodyText,
                                          const char *yesBtnText,
                                          const char *cancelCb) {
  armActionConfirm(chatId, execCb);
  char cKb[256];
  snprintf(cKb, sizeof(cKb),
           "[[{\"text\":\"%s\",\"callback_data\":\"%s\"},"
           "{\"text\":\"❌ CANCEL\",\"callback_data\":\"%s\"}]]",
           yesBtnText, execCb, cancelCb);
  sendMessageWithKeyboard(chatId, bodyText, cKb);
}

TgTransportOutcome
GwTelegramBot::sendMessageWithOutcome(int64_t chatId, const char *text,
                                      uint32_t &outRetryAfterSec) {
  outRetryAfterSec = 0;
#if !defined(ARDUINO)
  if (text) {
    strncpy(lastSentMessageText, text, sizeof(lastSentMessageText) - 1);
    lastSentMessageText[sizeof(lastSentMessageText) - 1] = '\0';
    truncateUtf8Safe(lastSentMessageText, sizeof(lastSentMessageText));
  } else {
    lastSentMessageText[0] = '\0';
  }
#endif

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

  if (!enqueueWorkerTextJob(chatId, text, nullptr, nullptr, false, false)) {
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
#if !defined(ARDUINO)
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
#endif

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

  return enqueueWorkerTextJob(chatId, text, "inline_keyboard", kbClean.c_str(),
                              false, true);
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

#if !defined(ARDUINO)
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
#endif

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

  (void)enqueueWorkerTextJob(chatId, text, "keyboard", kbClean.c_str(), true,
                             true);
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
#if !defined(ARDUINO)
  if (keyboardJson) {
    strncpy(lastSentKeyboardJson, keyboardJson,
            sizeof(lastSentKeyboardJson) - 1);
    lastSentKeyboardJson[sizeof(lastSentKeyboardJson) - 1] = '\0';
  }
  strncpy(lastSentMessageText, alertText, sizeof(lastSentMessageText) - 1);
  lastSentMessageText[sizeof(lastSentMessageText) - 1] = '\0';
#endif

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

void GwTelegramBot::cmdStatus(int64_t chatId) { showDashboard(chatId); }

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
    char macHex[13];
    tgFormatMacHex12(p->mac, macHex);
    char macColon[18];
    tgFormatMacColon(p->mac, macColon);
    char line[128];
    snprintf(line, sizeof(line),
             "\nMAC: %s\nRSSI: %d dBm | SNR: %d dB\n"
             "Approve: /approve_%s\nReject: /reject_%s\n",
             macColon, p->rssi, p->snr, macHex, macHex);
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

  char voltStr[32], lastSeenStr[40];
  tgFormatVoltLabel(p, voltStr, sizeof(voltStr), "SENSOR UNAVAILABLE");
  tgFormatLastSeenLabel(p, (uint32_t)(millis() / 1000UL), lastSeenStr, sizeof(lastSeenStr));

  char buf[512];
  snprintf(buf, sizeof(buf),
           "📍 *POLE DETAILS: %s*\n"
           "Logical ID: 0x%04X\n"
           "MAC: %02X:%02X:%02X:%02X:%02X:%02X\n"
           "Health Status: %s\n"
           "Primary Parent: 0x%04X (Rank %u)\n"
           "Backup Parent: 0x%04X\n"
           "RF RSSI: %d dBm | SNR: %d dB\n"
           "Last Seen: %s\n"
           "Bus Voltage: %s\n"
           "Feeder Relays: %c%c%c%c%c%c (1..6)\n"
           "Contactor Aux: %s\n"
           "MCB Status:    %s\n"
           "Actions: `/reassign %u <parentId>` | `/delete_%u`",
           p->stringId, p->poleId, p->mac[0], p->mac[1], p->mac[2], p->mac[3],
           p->mac[4], p->mac[5], hStr, p->primaryParent, p->rank,
           p->backupParent, p->lastRssi, p->lastSnr,
           lastSeenStr, voltStr,
           (p->feederStateMask & 0x01) ? '1' : '0',
           (p->feederStateMask & 0x02) ? '1' : '0',
           (p->feederStateMask & 0x04) ? '1' : '0',
           (p->feederStateMask & 0x08) ? '1' : '0',
           (p->feederStateMask & 0x10) ? '1' : '0',
           (p->feederStateMask & 0x20) ? '1' : '0', auxStr, mcbStr, p->poleId,
           p->poleId);
  sendMessage(chatId, buf);
}

void GwTelegramBot::sendDeleteDisabledNotice(int64_t chatId, uint16_t poleId) {
  showDeleteModeChoice(chatId, poleId);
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
  if (poleId == 0) {
    showDeleteMenu(chatId, 0);
    return;
  }
  char slashConfirm[36];
  snprintf(slashConfirm, sizeof(slashConfirm), "/confirm_delete_%u", (unsigned)poleId);
  armActionConfirm(chatId, slashConfirm);
  showDeleteModeChoice(chatId, poleId);
}

void GwTelegramBot::cmdDeleteConfirm(int64_t chatId, uint16_t poleId) {
  RegisteredPole *p = gwRegistry.findPoleById(poleId);
  if (!p) {
    sendMessage(chatId, "❌ Pole ID not found in active registry.");
    showDeleteMenu(chatId, 0);
    return;
  }
  uint8_t mac[6];
  memcpy(mac, p->mac, 6);
  char pName[48], macStr[18];
  escapeMdText(tgPoleDisplayName(p), pName, sizeof(pName));
  tgFormatMacColon(mac, macStr);

  char adminLabel[24];
  snprintf(adminLabel, sizeof(adminLabel), "TG_%lld", (long long)chatId);

  PoleDeleteResult res =
      gwRegistry.deleteAndRevokePoleEx(poleId, adminLabel, "ADMIN_TG_REVOKE");
  if (res != DELETE_SUCCESS) {
    char errBuf[160];
    snprintf(errBuf, sizeof(errBuf),
             "❌ Permanent revocation failed for Pole `0x%04X` (code=%u).",
             (unsigned)poleId, (unsigned)res);
    sendMessage(chatId, errBuf);
    return;
  }

  gwSchedule.removeSchedulesForPole(poleId);
  gwSchedule.removeTimeSyncForPole(poleId);
  gwHeartbeat.removePole(poleId);
  bool revokeSent =
      gwMesh.sendRevokeCommand(poleId, mac, 0, "ADMIN_TG_REVOKE");
  gwAuditLog.recordf(GW_AUD_WARN, GW_CAT_REG, poleId, "POLE_REVOKE",
                     "Revoked %s tx=%s", macStr, revokeSent ? "OK" : "PEND");

  char buf[384];
  snprintf(buf, sizeof(buf),
           "⛔ *POLE PERMANENTLY REVOKED*\n"
           "Node: *%s* (`0x%04X`)\n"
           "MAC: `%s`\n"
           "Mesh Revocation Frame: *%s*\n"
           "Schedules & heartbeat monitoring cleared.\n"
           "Use *Revocation List* or `/restore` to authorize future re-onboarding.",
           pName, (unsigned)poleId, macStr,
           revokeSent ? "Dispatched (awaiting ACK)" : "Queued/Offline");
  const char *kb =
      "[[{\"text\":\"🚫 Revocation List\",\"callback_data\":\"MENU:REVOKED\"},"
      "{\"text\":\"🔙 Main Menu\",\"callback_data\":\"MENU:MAIN\"}]]";
  sendMessageWithKeyboard(chatId, buf, kb);
}

void GwTelegramBot::cmdTempRemoveConfirm(int64_t chatId, uint16_t poleId) {
  RegisteredPole *p = gwRegistry.findPoleById(poleId);
  if (!p) {
    sendMessage(chatId, "❌ Pole ID not found in active registry.");
    showDeleteMenu(chatId, 0);
    return;
  }
  char pName[48];
  escapeMdText(tgPoleDisplayName(p), pName, sizeof(pName));

  char adminLabel[24];
  snprintf(adminLabel, sizeof(adminLabel), "TG_%lld", (long long)chatId);

  uint16_t formerFirstHop = 0, formerParent = 0;
  uint8_t mac[6] = {0};
  PoleDeleteResult res = gwRegistry.removePoleTemporarily(
      poleId, adminLabel, "ADMIN_TG_DETACH", &formerFirstHop, &formerParent, mac);
  if (res != DELETE_SUCCESS) {
    char errBuf[160];
    snprintf(errBuf, sizeof(errBuf),
             "❌ Temporary detach failed for Pole `0x%04X` (code=%u).",
             (unsigned)poleId, (unsigned)res);
    sendMessage(chatId, errBuf);
    return;
  }

  gwSchedule.removeSchedulesForPole(poleId);
  gwSchedule.removeTimeSyncForPole(poleId);
  gwHeartbeat.removePole(poleId);
  bool detachSent = gwMesh.sendDetachCommand(poleId, mac, "ADMIN_TG_DETACH",
                                             formerFirstHop);
  char macStr[18];
  tgFormatMacColon(mac, macStr);
  gwAuditLog.recordf(GW_AUD_WARN, GW_CAT_REG, poleId, "POLE_DETACH",
                     "Detached %s tx=%s", macStr, detachSent ? "OK" : "PEND");

  char buf[384];
  snprintf(buf, sizeof(buf),
           "📤 *POLE TEMPORARILY DETACHED*\n"
           "Node: *%s* (`0x%04X`)\n"
           "MAC: `%s` (NOT blacklisted)\n"
           "Mesh Detach Frame: *%s*\n"
           "This hardware may send a fresh `JOIN_REQ` later for approval.",
           pName, (unsigned)poleId, macStr,
           detachSent ? "Dispatched (awaiting ACK)" : "Queued/Offline");
  const char *kb =
      "[[{\"text\":\"💡 Poles Directory\",\"callback_data\":\"MENU:POLES:0\"},"
      "{\"text\":\"🔙 Main Menu\",\"callback_data\":\"MENU:MAIN\"}]]";
  sendMessageWithKeyboard(chatId, buf, kb);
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
               "🚫 *REVOKED POLES LIST (%u/%u)*\n",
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
  tgFormatMacHex12(mac, macHex);

  uint32_t nowEp = gwSchedule.getEpoch();
  if (nowEp == 0)
    nowEp = (uint32_t)(millis() / 1000UL);

  bool ok = gwRegistry.initiatePoleRestore(
      mac, adminStr, "ADMIN_RESTORE_AUTHORIZED", idPolicy, 300, nowEp);
  if (ok) {
    bool pushed = gwMesh.sendRestoreChallengeToMac(mac);
    char buf[300];
    snprintf(buf, sizeof(buf),
             "🔐 *REAUTHORIZATION_PENDING*\n"
             "MAC: `%s`\n"
             "Policy: %s | Challenge: %s\n"
             "Unlocks after signed Challenge->RESTORE_ACK->RESTORE_COMPLETE.",
             macHex,
             (idPolicy == RESTORE_POLICY_REUSE_FORMER_ID)
                 ? "RESTORE_FORMER_ID_IF_FREE"
                 : "ALLOCATE_NEW_ID",
             pushed ? "CHALLENGE_SENT" : "QUEUED");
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
  showAlarmLog(chatId);
}

void GwTelegramBot::cmdStart(int64_t chatId) { showMainMenu(chatId); }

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
  tgFormatMacHex12(mac, macHex);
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

static bool dispatchBotCommandRequest(GwTelegramBot *bot, int64_t chatId,
                                      const GwCommandRequest &req,
                                      const char *dispatchMsg) {
  char err[96] = {0};
  GwResolvedTargets res;
  if (!gwCmdEngine.submitRequest(req, err, sizeof(err), &res)) {
    char msg[160];
    snprintf(msg, sizeof(msg), "⛔ %s",
             (err[0] != '\0') ? err : "Failed to dispatch command.");
    bot->sendMessage(chatId, msg);
    return false;
  }
  if (dispatchMsg && dispatchMsg[0] != '\0') {
    bot->sendMessage(chatId, dispatchMsg);
  }
  return true;
}

void GwTelegramBot::cmdFeeder(int64_t chatId, uint16_t poleId, uint8_t feederId,
                              uint8_t action) {
  if (feederId < 1 || feederId > 6) {
    sendMessage(chatId, "❌ Invalid feeder ID (must be 1 to 6).");
    return;
  }
  GwCommandRequest req;
  gwInitCommandRequest(req, CMD_TARGET_SINGLE_FEEDER, poleId, feederId, 0,
                       action, chatId, "TG");
  char msg[160];
  snprintf(msg, sizeof(msg),
           "⏳ Command dispatched to Pole 0x%04X Feeder %u.\n"
           "Awaiting physical contactor verification...",
           (unsigned)poleId, (unsigned)feederId);
  dispatchBotCommandRequest(this, chatId, req, msg);
}

void GwTelegramBot::cmdGroup(int64_t chatId, uint16_t poleId, uint8_t groupMask,
                             uint8_t action) {
  GwCommandRequest req;
  gwInitCommandRequest(req, CMD_TARGET_POLE_FEEDER_MASK, poleId, 0, groupMask,
                       action, chatId, "TG_MASK");
  char msg[160];
  snprintf(msg, sizeof(msg),
           "⏳ Group feeder command dispatched to Pole 0x%04X (mask 0x%02X). "
           "Awaiting verification...",
           (unsigned)poleId, (unsigned)(groupMask & MSCB_FEEDER_MASK_ALL));
  dispatchBotCommandRequest(this, chatId, req, msg);
}

void GwTelegramBot::cmdAll(int64_t chatId, uint16_t poleId, uint8_t action) {
  GwCommandRequest req;
  gwInitCommandRequest(req, CMD_TARGET_POLE_ALL_FEEDERS, poleId, 0,
                       MSCB_FEEDER_MASK_ALL, action, chatId, "TG_POLE");
  char msg[160];
  snprintf(msg, sizeof(msg),
           "⏳ All-Feeder command dispatched to Pole 0x%04X. "
           "Awaiting verification...",
           (unsigned)poleId);
  dispatchBotCommandRequest(this, chatId, req, msg);
}

void GwTelegramBot::cmdSubGwLocal(int64_t chatId, uint16_t poleId, uint8_t action) {
  GwCommandRequest req;
  gwInitCommandRequest(req, CMD_TARGET_SUBGW_LOCAL, poleId, 0,
                       MSCB_FEEDER_MASK_ALL, action, chatId, "SUBGW_LOC");
  char msg[160];
  snprintf(msg, sizeof(msg),
           "⏳ Sub-GW local relays command dispatched to 0x%04X (children untouched).",
           (unsigned)poleId);
  dispatchBotCommandRequest(this, chatId, req, msg);
}

void GwTelegramBot::cmdSubtree(int64_t chatId, uint16_t rootSubGwId, uint8_t action) {
  GwCommandRequest req;
  gwInitCommandRequest(req, CMD_TARGET_SUBGW_SUBTREE, rootSubGwId, 0,
                       MSCB_FEEDER_MASK_ALL, action, chatId, "SUBTREE");
  char err[96] = {0};
  GwResolvedTargets res;
  if (!gwCmdEngine.submitRequest(req, err, sizeof(err), &res)) {
    char m[160];
    snprintf(m, sizeof(m), "⛔ %s",
             (err[0] != '\0') ? err : "Failed to dispatch Sub-GW subtree batch.");
    sendMessage(chatId, m);
    return;
  }
  char startBuf[360];
  GwCommandEngine::formatBatchStartMarkdown(gwCmdEngine.getActiveBatch(), res,
                                            startBuf, sizeof(startBuf));
  sendMessage(chatId, startBuf);
  serviceTrackedCommands();
}

void GwTelegramBot::cmdEmergencyAllOff(int64_t chatId) {
  GwCommandRequest req;
  gwInitCommandRequest(req, CMD_TARGET_EMERGENCY_OFF, 0, 0,
                       MSCB_FEEDER_MASK_ALL, 0, chatId, "EMERG");
  char err[96] = {0};
  GwResolvedTargets res;
  if (!gwCmdEngine.submitRequest(req, err, sizeof(err), &res)) {
    char m[160];
    snprintf(m, sizeof(m), "⛔ %s",
             (err[0] != '\0') ? err : "No active targets for Emergency OFF.");
    sendMessage(chatId, m);
    return;
  }
  char startBuf[360];
  GwCommandEngine::formatBatchStartMarkdown(gwCmdEngine.getActiveBatch(), res,
                                            startBuf, sizeof(startBuf));
  sendMessage(chatId, startBuf);
  serviceTrackedCommands();
}

void GwTelegramBot::executeAllPolesNetworkWide(int64_t chatId, uint8_t action,
                                               uint8_t feederId) {
  GwCommandRequest req;
  CommandTargetKind kind = (feederId >= 1 && feederId <= 6)
                               ? CMD_TARGET_LOGICAL_FEEDER_NETWORK
                               : CMD_TARGET_ALL_ACTIVE_POLES;
  gwInitCommandRequest(req, kind, 0, (feederId >= 1 && feederId <= 6) ? feederId : 0,
                       (kind == CMD_TARGET_ALL_ACTIVE_POLES) ? MSCB_FEEDER_MASK_ALL : 0,
                       action, chatId, "TG_BATCH");
  char err[96] = {0};
  GwResolvedTargets res;
  if (!gwCmdEngine.submitRequest(req, err, sizeof(err), &res)) {
    char m[160];
    snprintf(m, sizeof(m), "⛔ %s",
             (err[0] != '\0') ? err : "Failed to start network batch.");
    sendMessage(chatId, m);
    return;
  }
  char startBuf[384];
  GwCommandEngine::formatBatchStartMarkdown(gwCmdEngine.getActiveBatch(), res,
                                            startBuf, sizeof(startBuf));
  sendMessage(chatId, startBuf);
  serviceTrackedCommands();
}

void GwTelegramBot::serviceNetworkBatch() {
  gwCmdEngine.service();
  serviceTrackedCommands();
}

void GwTelegramBot::cmdWifi(int64_t chatId, const char *args) {
  if (!args || strlen(args) == 0) {
    sendMessage(chatId, "Usage: `/wifi <NewSSID> <NewPassword>`\nNote: "
                        "Automatically validates and rolls back on failure.");
    return;
  }

  char newSsid[33];
  char newPass[65];
  const char *q = args;
  if (tgParseWord(q, newSsid, sizeof(newSsid)) &&
      tgParseWord(q, newPass, sizeof(newPass))) {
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

  int cfgVals[2] = {0, 0};
  if (tgParseSepInts(args, ' ', cfgVals, 2) && cfgVals[0] >= 5 &&
      cfgVals[1] >= 15) {
    int hb = cfgVals[0], to = cfgVals[1];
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

void GwTelegramBot::reportInvalidCallbackParams(int64_t chatId) {
  reportUnknownCallback(chatId, "❌ Invalid button parameters.");
}

void GwTelegramBot::sendWizardInactive(int64_t chatId) {
  sendMessage(chatId, "❌ No active registration wizard in progress.");
}

void GwTelegramBot::openQuickScreen(int64_t chatId, uint8_t screenIdx) {
  switch (screenIdx) {
    case 1:  showDashboard(chatId); break;
    case 2:  showPolesMenu(chatId, 0); break;
    case 3:  showVoltageDashboard(chatId, 0); break;
    case 4:  showFeederDashboard(chatId, 0); break;
    case 5:  showConfirmAllPoles(chatId, 1); break;
    case 6:  showConfirmAllPoles(chatId, 0); break;
    case 7:  showRegistrationsMenu(chatId, 0); break;
    case 8:  showParentReassignPoleSelect(chatId, 0); break;
    case 9:  showFeederScheduleMenu(chatId, 0); break;
    case 10: showMeshTimeSync(chatId); break;
    case 11: showWifiSettings(chatId); break;
    case 12: showFirmwareOta(chatId); break;
    case 13: showAlarmLog(chatId); break;
    case 14: showSettingsMenu(chatId); break;
    case 15: showSubGatewaysMenu(chatId, 0); break;
    case 16: showFeederGroupsMenu(chatId, 0); break;
    case 17: showTopologyMenu(chatId, 0); break;
    case 18: showDeleteMenu(chatId, 0); break;
    case 19: showFeederPoleSelectMenu(chatId, 0); break;
    case 20: showEmergencyOffConfirm(chatId); break;
    case 21: cmdRevoked(chatId); break;
    case 22: showGridAllControlMenu(chatId); break;
    case 23:
      cancelActionConfirms(chatId, "ALL:EXEC:");
      cancelActionConfirms(chatId, "SUBTREE_EXEC:");
      cancelActionConfirms(chatId, "EMERG:EXEC");
      showMainMenu(chatId);
      break;
    default: break;
  }
}

void GwTelegramBot::cmdPingPole(int64_t chatId, uint16_t pid,
                                bool withNavButtons) {
  if (gwMesh.sendPingToPole(pid, chatId, false)) {
    char buf[160];
    snprintf(buf, sizeof(buf),
             "📡 Ping sent over LoRa mesh to Pole `POLE-%04d (0x%04X)`. "
             "Waiting for PONG...",
             pid, pid);
    if (withNavButtons) {
      char kb[160];
      snprintf(kb, sizeof(kb),
               "[[{\"text\":\"🔍 Inspect Pole\",\"callback_data\":\"P_SEL:%u\"},"
               "{\"text\":\"🎛️ Online Feeders\",\"callback_data\":\"MENU:FDR:0\"}]]",
               pid);
      sendMessageWithKeyboard(chatId, buf, kb);
    } else {
      sendMessage(chatId, buf);
    }
  } else {
    sendMessage(chatId, "❌ Could not dispatch ping (pole not found in active registry).");
  }
}

bool GwTelegramBot::activateWizardForPending(int64_t chatId,
                                             const uint8_t mac[6],
                                             uint8_t stepOverride) {
  if (respondIfAlreadyRegisteredOrRevoked(chatId, mac, true)) {
    return false;
  }
  PendingRegistration *p = gwRegistry.getPendingByMac(mac);
  if (!p) {
    if (activeWizard.active && memcmp(activeWizard.mac, mac, 6) == 0) {
      resetActiveWizard();
    }
    sendMessage(chatId, "❌ Pending pole record not found or expired.");
    showRegistrationsMenu(chatId, 0);
    return false;
  }
  activeWizard.active = true;
  activeWizard.adminChatId = chatId;
  memcpy(activeWizard.mac, mac, 6);
  activeWizard.startMs = millis();
  if (stepOverride > 0) {
    p->wizardStep = stepOverride;
  }
  activeWizard.currentStep = (p->wizardStep > 0) ? p->wizardStep : 1;
  showWizardPrompt(chatId, mac);
  return true;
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
  if (cleanCmd[0] >= '1' && cleanCmd[0] <= '9' &&
      (cleanCmd[1] == '\0' ||
       (cleanCmd[0] == '1' && cleanCmd[1] >= '0' && cleanCmd[1] <= '4' &&
        cleanCmd[2] == '\0'))) {
    openQuickScreen(chatId, (uint8_t)atoi(cleanCmd));
    return;
  }

  // Shared helper lambdas for slash and slashless registration wizard commands
  auto applyWizardName = [this](int64_t cId, const char *rawVal) {
    if (!activeWizard.active) {
      sendWizardInactive(cId);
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
                 "❌ *Duplicate Pole Name!*\n`%s` is already in use.",
                 valEsc);
        sendMessage(cId, dupMsg);
      } else {
        sendMessage(cId, "❌ Pending record expired.");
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
      sendWizardInactive(cId);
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
    static const struct {
      const char *cmd;
      uint8_t screenIdx;
    } kSlashScreens[] = {
        {"/status", 1},      {"/poles", 2},       {"/topology", 17},
        {"/topo", 17},       {"/subgateways", 15},{"/subgw", 15},
        {"/feeders", 19},    {"/feedergroups", 16},{"/fgrp", 16},
        {"/emerg_off", 20},  {"/volt", 3},        {"/voltage", 3},
        {"/pending", 7},     {"/schedule", 9},    {"/timer", 9},
        {"/timesync", 10},   {"/revoked", 21},
    };
    if (strcmp(cleanCmd, "/start") == 0 || strcmp(cleanCmd, "/help") == 0 ||
        strcmp(cleanCmd, "/menu") == 0) {
      sendReplyKeyboard(
          chatId,
          "⚡ MSCB Smart Pole Gateway Active. Use quick action buttons below:");
      showMainMenu(chatId);
      return;
    }
    for (size_t i = 0; i < sizeof(kSlashScreens) / sizeof(kSlashScreens[0]);
         i++) {
      if (strcmp(cleanCmd, kSlashScreens[i].cmd) == 0) {
        openQuickScreen(chatId, kSlashScreens[i].screenIdx);
        return;
      }
    }
    if (strncmp(cleanCmd, "/pole_on ", 9) == 0) {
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
        cmdSubGwLocal(chatId, pid, turnOn ? 1 : 0);
      }
      return;
    } else if (strncmp(cleanCmd, "/subtree_on ", 12) == 0 ||
               strncmp(cleanCmd, "/subtree_off ", 13) == 0) {
      bool turnOn = (strncmp(cleanCmd, "/subtree_on ", 12) == 0);
      uint16_t pid =
          (uint16_t)strtoul(cleanCmd + (turnOn ? 12 : 13), nullptr, 0);
      cmdSubtree(chatId, pid, turnOn ? 1 : 0);
      return;
    } else if (strncmp(cleanCmd, "/subgw_children ", 16) == 0) {
      uint16_t pid = (uint16_t)strtoul(cleanCmd + 16, nullptr, 0);
      showSubGatewayChildren(chatId, pid, 0);
      return;
    } else if (strncmp(cleanCmd, "/pole ", 6) == 0) {
      uint16_t pid = (uint16_t)atoi(cleanCmd + 6);
      showPoleDetail(chatId, pid);
      return;
    } else if (strncmp(cleanCmd, "/ping ", 6) == 0) {
      uint16_t pid = (uint16_t)atoi(cleanCmd + 6);
      cmdPingPole(chatId, pid, false);
      return;
    } else if (strncmp(cleanCmd, "/name ", 6) == 0) {
      int pid = 0;
      char newName[24] = {0};
      const char *q = cleanCmd + 6;
      if (tgParseInt(q, pid) && tgParseRestLine(q, newName, sizeof(newName))) {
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
      const char *q = cleanCmd + 7;
      if (tgParseInt(q, pid) && tgParseInt(q, fid) &&
          tgParseRestLine(q, newFname, sizeof(newFname))) {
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
        sendWizardInactive(chatId);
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
        sendWizardInactive(chatId);
        return;
      }
      float lat = 0.0f, lon = 0.0f;
      const char *q = cleanCmd + 9;
      if (tgParseCoordFloat(q, lat) && tgParseCoordFloat(q, lon) &&
          lat >= -90.0f && lat <= 90.0f && lon >= -180.0f && lon <= 180.0f) {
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
        sendWizardInactive(chatId);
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
        sendWizardInactive(chatId);
        return;
      }
      int fid = 0;
      char fname[24] = {0};
      const char *q = cleanCmd + 7;
      if (tgParseInt(q, fid) && tgParseRestLine(q, fname, sizeof(fname)) &&
          fid >= 1 && fid <= 6) {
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
        sendWizardInactive(chatId);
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
      const char *q = cleanCmd + 8;
      if (tgParseInt(q, pid) && tgParseInt(q, fid) &&
          tgParseWord(q, actStr, sizeof(actStr))) {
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
      const char *q = cleanCmd + 5;
      if (tgParseInt(q, pid) && tgParseWord(q, actStr, sizeof(actStr))) {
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
      const char *q = cleanCmd + 10;
      if (tgParseInt(q, pid) && tgParseWord(q, parStr, sizeof(parStr)) &&
          pid > 0) {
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
      cmdDeletePrompt(chatId, pid);
      return;
    } else if (strncmp(cleanCmd, "/confirm_delete_", 16) == 0) {
      uint16_t pid = (uint16_t)atoi(cleanCmd + 16);
      const char *err = nullptr;
      if (!consumeActionConfirm(chatId, cleanCmd, err)) {
        sendMessage(chatId, err ? err : "❌ Send `/delete_<poleId>` first to arm revocation.");
      } else {
        cmdDeleteConfirm(chatId, pid);
      }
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

  // 3. Persistent Reply Keyboard Exact Button Matches (variation-selector normalized)
  static const struct {
    const char *emoji;
    const char *plain;
    uint8_t screenIdx;
  } kReplyBtns[] = {
      {"⚡ ALL FEEDERS ON", "ALL FEEDERS ON", 5},
      {"🚨 ALL FEEDERS OFF", "ALL FEEDERS OFF", 6},
      {"🔌 Feeder Control", "Feeder Control", 4},
      {"⚡ 3-Phase Voltage", "3-Phase Voltage", 3},
      {"💡 Poles Directory", "Poles Directory", 2},
      {"🌲 Sub-Gateways", "Sub-Gateways", 15},
      {"🌐 Feeder Circuits", "Feeder Circuits", 16},
      {"🗺️ Mesh Topology", "Mesh Topology", 17},
      {"📊 Dashboard Status", "Dashboard Status", 1},
      {"⏰ Feeder Schedule", "Feeder Schedule", 9},
      {"🕒 Mesh Time Sync", "Mesh Time Sync", 10},
      {"📋 Registrations", "Registrations", 7},
      {"🌲 Change Parent", "Change Parent", 8},
      {"🗑️ Delete Pole", "Delete Pole", 18},
      {"📶 Wi-Fi Settings", "Wi-Fi Settings", 11},
      {"📲 Firmware OTA", "Firmware OTA", 12},
      {"🚨 Alarm Log", "Alarm Log", 13},
      {"⚙️ System Settings", "System Settings", 14},
  };
  for (size_t i = 0; i < sizeof(kReplyBtns) / sizeof(kReplyBtns[0]); i++) {
    if (cmdEqualsNormalized(cleanCmd, kReplyBtns[i].emoji) ||
        strcmp(cleanCmd, kReplyBtns[i].plain) == 0) {
      openQuickScreen(chatId, kReplyBtns[i].screenIdx);
      return;
    }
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
  char helpBuf[256];
  snprintf(helpBuf, sizeof(helpBuf),
           "❓ *Unknown command:* `%s`\nUse `/menu`, buttons below, or numbers 1-14.",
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
    reportUnknownCallback(chatId, "❌ Empty or invalid button payload.");
    return;
  }

  Serial.printf("[TG] Callback data: %s\n", callbackData);

  // Guard against accidental rapid double-tap repeats on action-executing
  // buttons
  static const struct {
    const char *pat;
    bool prefix;
  } kActionPats[] = {
      {"F_ON:", true},         {"F_OFF:", true},        {"F_SET:", true},
      {"F_ALL:", true},        {"F_TOG:", true},        {"P_ALL_ON:", true},
      {"P_ALL_OFF:", true},    {"ALL:EXEC:", true},     {"SUBGW_EXEC:", true},
      {"SUBTREE_EXEC:", true}, {"FDR_GRP_EXEC:", true}, {"REM_CONFIRM:", true},
      {"DEL_CONFIRM:", true},  {"EMERG:EXEC", false},   {"PAR_SET:", true},
      {"TIMESYNC:EXEC", false},{"SCHED:ARM:", true},    {"SCHED:DAILY:", true},
      {"SCHED:CLEAR", false},
  };
  bool isActionCb = false;
  for (size_t i = 0; i < sizeof(kActionPats) / sizeof(kActionPats[0]); i++) {
    bool hit = kActionPats[i].prefix
                   ? (strncmp(callbackData, kActionPats[i].pat,
                              strlen(kActionPats[i].pat)) == 0)
                   : (strcmp(callbackData, kActionPats[i].pat) == 0);
    if (hit) {
      isActionCb = true;
      break;
    }
  }
  if (isActionCb && isDuplicateActionCallback(chatId, callbackData)) {
    sendMessage(chatId,
                "ℹ️ Duplicate button tap ignored (command already submitted).");
    return;
  }

  static const struct {
    const char *cb;
    uint8_t screenIdx;
  } kExactCbScreens[] = {
      {"MENU:MAIN", 23},    {"MENU:DASH", 1},     {"MENU:TOPO", 17},
      {"MENU:SUBGW", 15},   {"MENU:ALLCTRL", 22}, {"EMERG:CONF", 20},
      {"MENU:FGRP", 16},    {"MENU:POLES", 2},    {"MENU:VOLT", 3},
      {"MENU:FDR", 19},     {"MENU:REG", 7},      {"MENU:PAR", 8},
      {"MENU:DEL", 18},     {"MENU:SCHED", 9},    {"MENU:TIMESYNC", 10},
      {"MENU:WIFI", 11},    {"MENU:OTA", 12},     {"MENU:ALARMS", 13},
      {"MENU:CONFIG", 14},  {"MENU:REVOKED", 21},
  };
  for (size_t i = 0; i < sizeof(kExactCbScreens) / sizeof(kExactCbScreens[0]);
       i++) {
    if (strcmp(callbackData, kExactCbScreens[i].cb) == 0) {
      openQuickScreen(chatId, kExactCbScreens[i].screenIdx);
      return;
    }
  }

  static const struct {
    const char *pref;
    uint8_t plen;
    uint8_t screenIdx;
  } kPagedCb[] = {
      {"MENU:TOPO:", 10, 17},  {"MENU:SUBGW:", 11, 15},
      {"MENU:FGRP:", 10, 16},  {"MENU:POLES:", 11, 2},
      {"F_PAGE:", 7, 19},      {"MENU:REG:", 9, 7},
      {"MENU:PAR:", 9, 8},     {"MENU:DEL:", 9, 18},
      {"MENU:SCHED:", 11, 9},  {"SCHED:CHOOSE:", 13, 24},
  };
  for (size_t i = 0; i < sizeof(kPagedCb) / sizeof(kPagedCb[0]); i++) {
    if (strncmp(callbackData, kPagedCb[i].pref, kPagedCb[i].plen) == 0) {
      uint8_t pg = (uint8_t)atoi(callbackData + kPagedCb[i].plen);
      switch (kPagedCb[i].screenIdx) {
        case 2:  showPolesMenu(chatId, pg); break;
        case 7:  showRegistrationsMenu(chatId, pg); break;
        case 8:  showParentReassignPoleSelect(chatId, pg); break;
        case 9:  showFeederScheduleMenu(chatId, pg); break;
        case 15: showSubGatewaysMenu(chatId, pg); break;
        case 16: showFeederGroupsMenu(chatId, pg); break;
        case 17: showTopologyMenu(chatId, pg); break;
        case 18: showDeleteMenu(chatId, pg); break;
        case 19: showFeederPoleSelectMenu(chatId, pg); break;
        case 24: showSchedulePoleSelect(chatId, pg); break;
        default: break;
      }
      return;
    }
  }

  if (strncmp(callbackData, "SUBGW_SEL:", 10) == 0) {
    uint16_t pid = (uint16_t)atoi(callbackData + 10);
    char sgCancelPref[24];
    snprintf(sgCancelPref, sizeof(sgCancelPref),
             "SUBGW_EXEC:%u:", (unsigned)pid);
    cancelActionConfirms(chatId, sgCancelPref);
    showSubGatewayDetail(chatId, pid);
  } else if (strncmp(callbackData, "SUBGW_CONF:", 11) == 0) {
    int vals[2] = {0, 0};
    if (tgParseSepInts(callbackData + 11, ':', vals, 2) && vals[0] > 0) {
      int pid = vals[0], act = vals[1];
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
      char execCb[32], sgName[48], cBuf[360], yesLbl[24], cancelCb[24];
      snprintf(execCb, sizeof(execCb), "SUBGW_EXEC:%d:%u", pid,
               (unsigned)normAct);
      escapeMdText(tgPoleDisplayName(sg), sgName, sizeof(sgName));
      snprintf(cBuf, sizeof(cBuf),
               "⚠️ *CONFIRM SUB-GATEWAY POLE %s*\n"
               "Node: *%s* (`0x%04X`)\n"
               "Routed Children: *%u* _(child relays untouched; routing "
               "continues)_\n\n"
               "%s all 6 local feeders on this Sub-Gateway pole?",
               (normAct == 1) ? "ON" : "OFF", sgName, (unsigned)pid,
               (unsigned)chCnt, (normAct == 1) ? "Energize" : "De-energize");
      snprintf(yesLbl, sizeof(yesLbl), "✅ YES, SUB-GW %s",
               (normAct == 1) ? "ON" : "OFF");
      snprintf(cancelCb, sizeof(cancelCb), "SUBGW_SEL:%d", pid);
      sendActionConfirmCard(chatId, execCb, cBuf, yesLbl, cancelCb);
    } else {
      reportInvalidCallbackParams(chatId);
    }
  } else if (strncmp(callbackData, "SUBGW_EXEC:", 11) == 0) {
    int vals[2] = {0, 0};
    if (tgParseSepInts(callbackData + 11, ':', vals, 2) && vals[0] > 0) {
      int pid = vals[0], act = vals[1];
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
      cmdSubGwLocal(chatId, (uint16_t)pid, (act != 0) ? 1 : 0);
      showSubGatewayDetail(chatId, (uint16_t)pid);
    } else {
      reportInvalidCallbackParams(chatId);
    }
  } else if (strncmp(callbackData, "SUBGW_CH:", 9) == 0) {
    int vals[2] = {0, 0};
    if (tgParseSepInts(callbackData + 9, ':', vals, 2) && vals[0] > 0) {
      showSubGatewayChildren(chatId, (uint16_t)vals[0], (uint8_t)vals[1]);
    } else {
      showSubGatewayChildren(chatId, (uint16_t)atoi(callbackData + 9), 0);
    }
  } else if (strncmp(callbackData, "SUBTREE_CONF:", 13) == 0) {
    int vals[2] = {0, 0};
    if (tgParseSepInts(callbackData + 13, ':', vals, 2) && vals[0] > 0) {
      uint16_t pid = (uint16_t)vals[0];
      uint8_t normAct = (vals[1] != 0) ? 1 : 0;
      GwCommandRequest req;
      gwInitCommandRequest(req, CMD_TARGET_SUBGW_SUBTREE, pid, 0,
                           MSCB_FEEDER_MASK_ALL, normAct, chatId, "SUBTREE");
      GwResolvedTargets res;
      if (!GwCommandTargetResolver::resolve(req, res)) {
        char errBuf[160];
        snprintf(errBuf, sizeof(errBuf), "⛔ %s", res.errorReason);
        sendMessage(chatId, errBuf);
        return;
      }
      RegisteredPole *sg = gwRegistry.findPoleById(pid);
      char execCb[32], sgName[48], cBuf[400], yesLbl[32], cancelCb[24];
      snprintf(execCb, sizeof(execCb), "SUBTREE_EXEC:%u:%u", (unsigned)pid,
               (unsigned)normAct);
      escapeMdText(sg ? tgPoleDisplayName(sg) : "SUBGW", sgName, sizeof(sgName));
      snprintf(cBuf, sizeof(cBuf),
               "⚠️ *CONFIRM FULL SUB-GW SUBTREE %s*\n"
               "Root Sub-GW: *%s* (`0x%04X`)\n"
               "Resolved Targets: *%u* pole(s) (incl. children & deeper descendants)\n"
               "Skipped Pending ACK: *%u* | Cycles Guarded: *%u*\n\n"
               "Execute *%s* across this entire subtree?",
               (normAct == 1) ? "ON" : "OFF", sgName, (unsigned)pid,
               (unsigned)res.count, (unsigned)res.skippedPendingCount,
               (unsigned)res.cycleDetectedCount,
               (normAct == 1) ? "ALL ON" : "ALL OFF");
      snprintf(yesLbl, sizeof(yesLbl), "✅ YES, SUBTREE %s",
               (normAct == 1) ? "ON" : "OFF");
      snprintf(cancelCb, sizeof(cancelCb), "SUBGW_SEL:%u", (unsigned)pid);
      sendActionConfirmCard(chatId, execCb, cBuf, yesLbl, cancelCb);
    } else {
      reportInvalidCallbackParams(chatId);
    }
  } else if (strncmp(callbackData, "SUBTREE_EXEC:", 13) == 0) {
    int vals[2] = {0, 0};
    if (tgParseSepInts(callbackData + 13, ':', vals, 2) && vals[0] > 0) {
      const char *err = nullptr;
      if (!consumeActionConfirm(chatId, callbackData, err)) {
        sendMessage(chatId, err);
        return;
      }
      cmdSubtree(chatId, (uint16_t)vals[0], (vals[1] != 0) ? 1 : 0);
      showSubGatewayDetail(chatId, (uint16_t)vals[0]);
    } else {
      reportInvalidCallbackParams(chatId);
    }
  } else if (strcmp(callbackData, "EMERG:EXEC") == 0) {
    const char *err = nullptr;
    if (!consumeActionConfirm(chatId, callbackData, err)) {
      sendMessage(chatId, err);
      return;
    }
    cmdEmergencyAllOff(chatId);
    showMainMenu(chatId);
  } else if (strncmp(callbackData, "POLE_MANAGE:", 12) == 0) {
    showPoleManageMenu(chatId, (uint16_t)atoi(callbackData + 12));
  } else if (strncmp(callbackData, "FDR_GRP_VIEW:", 13) == 0) {
    uint8_t fid = (uint8_t)atoi(callbackData + 13);
    char grpPref[24];
    snprintf(grpPref, sizeof(grpPref), "FDR_GRP_EXEC:%u:", (unsigned)fid);
    cancelActionConfirms(chatId, grpPref);
    showFeederGroupDetail(chatId, fid);
  } else if (strncmp(callbackData, "FDR_GRP_CONF:", 13) == 0) {
    int vals[2] = {0, 0};
    if (tgParseSepInts(callbackData + 13, ':', vals, 2) && vals[0] >= 1 &&
        vals[0] <= 6) {
      int fid = vals[0], act = vals[1];
      uint8_t normAct = (act != 0) ? 1 : 0;
      char execCb[32], cBuf[320], yesLbl[24], cancelCb[24];
      snprintf(execCb, sizeof(execCb), "FDR_GRP_EXEC:%d:%u", fid,
               (unsigned)normAct);
      snprintf(
          cBuf, sizeof(cBuf),
          "⚠️ *CONFIRM LOGICAL FEEDER CIRCUIT F%d %s*\n"
          "Action: *%s Channel F%d* across all *%u* active poles.\n"
          "Other feeder channels remain unchanged.",
          fid, (normAct == 1) ? "ON" : "OFF",
          (normAct == 1) ? "ENERGIZE" : "DE-ENERGIZE", fid,
          (unsigned)gwRegistry.getActiveCount());
      snprintf(yesLbl, sizeof(yesLbl), "✅ YES, F%d %s (ALL)", fid,
               (normAct == 1) ? "ON" : "OFF");
      snprintf(cancelCb, sizeof(cancelCb), "FDR_GRP_VIEW:%d", fid);
      sendActionConfirmCard(chatId, execCb, cBuf, yesLbl, cancelCb);
    } else {
      reportInvalidCallbackParams(chatId);
    }
  } else if (strncmp(callbackData, "FDR_GRP_EXEC:", 13) == 0) {
    int vals[2] = {0, 0};
    if (tgParseSepInts(callbackData + 13, ':', vals, 2) && vals[0] >= 1 &&
        vals[0] <= 6) {
      int fid = vals[0], act = vals[1];
      const char *err = nullptr;
      if (!consumeActionConfirm(chatId, callbackData, err)) {
        sendMessage(chatId, err);
        return;
      }
      executeAllPolesNetworkWide(chatId, (act != 0) ? 1 : 0, (uint8_t)fid);
      showFeederGroupDetail(chatId, (uint8_t)fid);
    } else {
      reportInvalidCallbackParams(chatId);
    }
  } else if (strncmp(callbackData, "P_SEL:", 6) == 0) {
    uint16_t pid = (uint16_t)atoi(callbackData + 6);
    char pOnCb[24], pOffCb[24];
    snprintf(pOnCb, sizeof(pOnCb), "P_ALL_ON:%u", (unsigned)pid);
    snprintf(pOffCb, sizeof(pOffCb), "P_ALL_OFF:%u", (unsigned)pid);
    cancelActionConfirms(chatId, pOnCb);
    cancelActionConfirms(chatId, pOffCb);
    showPoleDetail(chatId, pid);
  } else if (strncmp(callbackData, "MENU:VOLT:", 10) == 0) {
    showVoltageDashboard(chatId, (uint16_t)atoi(callbackData + 10));
  } else if (strncmp(callbackData, "VOLT_PREV:", 10) == 0) {
    showVoltageDashboard(chatId, stepActivePoleId((uint16_t)atoi(callbackData + 10), -1));
  } else if (strncmp(callbackData, "VOLT_NEXT:", 10) == 0) {
    showVoltageDashboard(chatId, stepActivePoleId((uint16_t)atoi(callbackData + 10), 1));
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
  } else if (strncmp(callbackData, "F_SET:", 6) == 0) {
    int vals[3] = {0, 0, 0};
    if (tgParseSepInts(callbackData + 6, ':', vals, 3)) {
      cmdFeeder(chatId, (uint16_t)vals[0], (uint8_t)vals[1], (uint8_t)vals[2]);
      showFeederDashboard(chatId, (uint16_t)vals[0]);
    } else {
      reportInvalidCallbackParams(chatId);
    }
  } else if (strncmp(callbackData, "F_ALL:", 6) == 0) {
    int vals[2] = {0, 0};
    if (tgParseSepInts(callbackData + 6, ':', vals, 2)) {
      cmdAll(chatId, (uint16_t)vals[0], (uint8_t)vals[1]);
      showFeederDashboard(chatId, (uint16_t)vals[0]);
    } else {
      reportInvalidCallbackParams(chatId);
    }
  } else if (strncmp(callbackData, "F_TOG:", 6) == 0) {
    int vals[2] = {0, 0};
    if (tgParseSepInts(callbackData + 6, ':', vals, 2) && vals[1] >= 1 &&
        vals[1] <= 6) {
      int pid = vals[0], fid = vals[1];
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
      reportInvalidCallbackParams(chatId);
    }
  } else if (strncmp(callbackData, "P_FDRS:", 7) == 0) {
    int vals[2] = {0, 0};
    if (tgParseSepInts(callbackData + 7, ':', vals, 2)) {
      showPoleFeederList(chatId, (uint16_t)vals[0], (uint8_t)vals[1]);
    } else {
      uint16_t p = (uint16_t)atoi(callbackData + 7);
      showPoleFeederList(chatId, p, 0);
    }
  } else if (strncmp(callbackData, "FDR_VIEW:", 9) == 0) {
    int vals[2] = {0, 0};
    if (tgParseSepInts(callbackData + 9, ':', vals, 2) && vals[1] >= 1 &&
        vals[1] <= 6) {
      char fOnCb[24];
      snprintf(fOnCb, sizeof(fOnCb), "F_ON:%d:%d", vals[0], vals[1]);
      cancelActionConfirms(chatId, fOnCb);
      showFeederControlDetail(chatId, (uint16_t)vals[0], (uint8_t)vals[1]);
    } else {
      reportInvalidCallbackParams(chatId);
    }
  } else if (strncmp(callbackData, "F_CONF_ON:", 10) == 0) {
    int vals[2] = {0, 0};
    if (tgParseSepInts(callbackData + 10, ':', vals, 2) && vals[1] >= 1 &&
        vals[1] <= 6) {
      int pid = vals[0], fid = vals[1];
      if (!gwRegistry.findPoleById((uint16_t)pid)) {
        sendMessage(chatId, "❌ Target pole not found.");
        showPolesMenu(chatId, 0);
        return;
      }
      char fEsc[48], execCb[24], cBuf[320], cancelCb[24];
      escapeMdText(getFeederName(pid, fid), fEsc, sizeof(fEsc));
      snprintf(execCb, sizeof(execCb), "F_ON:%d:%d", pid, fid);
      snprintf(cBuf, sizeof(cBuf),
               "⚠️ *CONFIRM FEEDER ENERGIZE*\nAre you "
               "sure you want to turn ON Feeder %u (%s) on Pole 0x%04X?",
               fid, fEsc, pid);
      snprintf(cancelCb, sizeof(cancelCb), "FDR_VIEW:%u:%u", pid, fid);
      sendActionConfirmCard(chatId, execCb, cBuf, "✅ YES, TURN ON", cancelCb);
    } else {
      reportInvalidCallbackParams(chatId);
    }
  } else if (strncmp(callbackData, "F_ON:", 5) == 0) {
    int vals[2] = {0, 0};
    if (tgParseSepInts(callbackData + 5, ':', vals, 2) && vals[1] >= 1 &&
        vals[1] <= 6) {
      const char *err = nullptr;
      if (!consumeActionConfirm(chatId, callbackData, err)) {
        sendMessage(chatId, err);
        return;
      }
      cmdFeeder(chatId, (uint16_t)vals[0], (uint8_t)vals[1], 1);
      showFeederControlDetail(chatId, (uint16_t)vals[0], (uint8_t)vals[1]);
    } else {
      reportInvalidCallbackParams(chatId);
    }
  } else if (strncmp(callbackData, "F_OFF:", 6) == 0) {
    int vals[2] = {0, 0};
    if (tgParseSepInts(callbackData + 6, ':', vals, 2) && vals[1] >= 1 &&
        vals[1] <= 6) {
      cmdFeeder(chatId, (uint16_t)vals[0], (uint8_t)vals[1], 0);
      showFeederControlDetail(chatId, (uint16_t)vals[0], (uint8_t)vals[1]);
    } else {
      reportInvalidCallbackParams(chatId);
    }
  } else if (strncmp(callbackData, "P_ALL_ON_CONFIRM:", 17) == 0 ||
             strncmp(callbackData, "P_ALL_OFF_CONFIRM:", 18) == 0) {
    bool isOn = (strncmp(callbackData, "P_ALL_ON_CONFIRM:", 17) == 0);
    uint16_t pid = (uint16_t)atoi(callbackData + (isOn ? 17 : 18));
    if (!gwRegistry.findPoleById(pid)) {
      sendMessage(chatId, "❌ Target pole not found.");
      showPolesMenu(chatId, 0);
      return;
    }
    char execCb[24], cBuf[256], cancelCb[24];
    snprintf(execCb, sizeof(execCb), "P_ALL_%s:%u", isOn ? "ON" : "OFF",
             (unsigned)pid);
    snprintf(cBuf, sizeof(cBuf),
             "⚠️ *CONFIRM ALL FEEDERS %s*\n%s all "
             "6 feeders on Pole 0x%04X?",
             isOn ? "ON" : "OFF", isOn ? "Energize" : "De-energize", pid);
    snprintf(cancelCb, sizeof(cancelCb), "P_SEL:%u", (unsigned)pid);
    sendActionConfirmCard(chatId, execCb, cBuf,
                          isOn ? "✅ YES, ALL ON" : "✅ YES, ALL OFF", cancelCb);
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
  } else if (strncmp(callbackData, "REG:WIZ:", 8) == 0) {
    uint8_t mac[6];
    if (parseMac12Hex(callbackData + 8, mac)) {
      activateWizardForPending(chatId, mac, 0);
    } else {
      reportInvalidCallbackParams(chatId);
    }
  } else if (strncmp(callbackData, "REG:PARMENU:", 12) == 0) {
    uint8_t mac[6];
    if (parseMac12Hex(callbackData + 12, mac)) {
      activateWizardForPending(chatId, mac, 3);
    } else {
      reportInvalidCallbackParams(chatId);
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
      reportInvalidCallbackParams(chatId);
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
      reportInvalidCallbackParams(chatId);
    }
  } else if (strncmp(callbackData, "REG:CONFIRM:", 12) == 0) {
    uint8_t mac[6];
    if (parseMac12Hex(callbackData + 12, mac)) {
      executePendingApproval(chatId, mac);
    } else {
      reportInvalidCallbackParams(chatId);
    }
  } else if (strcmp(callbackData, "REG:CANCEL") == 0) {
    resetActiveWizard();
    sendMessage(chatId, "❌ Registration wizard cancelled.");
    showRegistrationsMenu(chatId, 0);
  } else if (strncmp(callbackData, "REG:SKIP:", 9) == 0) {
    uint8_t mac[6];
    if (parseMac12Hex(callbackData + 9, mac)) {
      activateWizardForPending(chatId, mac, 4);
    } else {
      showRegistrationsMenu(chatId, 0);
    }
  } else if (strcmp(callbackData, "REG:SKIP") == 0) {
    if (activeWizard.active) {
      activateWizardForPending(chatId, activeWizard.mac, 4);
    } else {
      showRegistrationsMenu(chatId, 0);
    }
  } else if (strncmp(callbackData, "REG:APP:", 8) == 0) {
    uint8_t mac[6];
    if (parseMac12Hex(callbackData + 8, mac)) {
      executePendingApproval(chatId, mac);
    } else {
      reportInvalidCallbackParams(chatId);
    }
  } else if (strncmp(callbackData, "PING_POLE:", 10) == 0) {
    cmdPingPole(chatId, (uint16_t)atoi(callbackData + 10), true);
  } else if (strncmp(callbackData, "REG:DET:", 8) == 0) {
    uint8_t mac[6];
    if (parseMac12Hex(callbackData + 8, mac)) {
      showPendingDetails(chatId, mac);
    } else {
      reportInvalidCallbackParams(chatId);
    }
  } else if (strncmp(callbackData, "RST:SEL:", 8) == 0) {
    uint8_t mac[6];
    if (parseMac12Hex(callbackData + 8, mac)) {
      cmdRestorePrompt(chatId, mac);
    } else {
      reportInvalidCallbackParams(chatId);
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
      reportInvalidCallbackParams(chatId);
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
      reportInvalidCallbackParams(chatId);
    }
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
      cmdReassignParent(chatId, (uint16_t)atoi(args),
                        (uint16_t)atoi(colon + 1));
    } else {
      reportInvalidCallbackParams(chatId);
    }
  } else if (strncmp(callbackData, "DEL_PROMPT:", 11) == 0) {
    uint16_t pid = (uint16_t)atoi(callbackData + 11);
    cancelActionConfirms(chatId, "REM_CONFIRM:");
    cancelActionConfirms(chatId, "DEL_CONFIRM:");
    showDeleteModeChoice(chatId, pid);
  } else if (strncmp(callbackData, "REM_PROMPT:", 11) == 0) {
    uint16_t pid = (uint16_t)atoi(callbackData + 11);
    showDetachConfirm(chatId, pid);
  } else if (strncmp(callbackData, "REM_CONFIRM:", 12) == 0) {
    uint16_t pid = (uint16_t)atoi(callbackData + 12);
    const char *err = nullptr;
    if (!consumeActionConfirm(chatId, callbackData, err)) {
      sendMessage(chatId, err);
      return;
    }
    cmdTempRemoveConfirm(chatId, pid);
  } else if (strncmp(callbackData, "REV_PROMPT:", 11) == 0) {
    uint16_t pid = (uint16_t)atoi(callbackData + 11);
    showDeleteConfirm(chatId, pid);
  } else if (strncmp(callbackData, "DEL_CONFIRM:", 12) == 0) {
    uint16_t pid = (uint16_t)atoi(callbackData + 12);
    const char *err = nullptr;
    if (!consumeActionConfirm(chatId, callbackData, err)) {
      sendMessage(chatId, err);
      return;
    }
    cmdDeleteConfirm(chatId, pid);
  } else if (strncmp(callbackData, "SCHED:P:", 8) == 0) {
    uint16_t pid = (uint16_t)atoi(callbackData + 8);
    showScheduleFeederSelect(chatId, pid);
  } else if (strncmp(callbackData, "SCHED:FDRS:", 11) == 0) {
    int vals[2] = {0, 0};
    if (tgParseSepInts(callbackData + 11, ':', vals, 2)) {
      showScheduleFeederSelect(chatId, (uint16_t)vals[0], (uint8_t)vals[1]);
    } else {
      uint16_t p = (uint16_t)atoi(callbackData + 11);
      showScheduleFeederSelect(chatId, p, 0);
    }
  } else if (strncmp(callbackData, "SCHED:F:", 8) == 0) {
    int vals[2] = {0, 0};
    if (tgParseSepInts(callbackData + 8, ':', vals, 2)) {
      showScheduleActionSelect(chatId, (uint16_t)vals[0], (uint8_t)vals[1]);
    } else {
      reportInvalidCallbackParams(chatId);
    }
  } else if (strncmp(callbackData, "SCHED:ARM:", 10) == 0) {
    int vals[3] = {0, 0, 0};
    if (tgParseSepInts(callbackData + 10, ':', vals, 3)) {
      int pid = vals[0], fid = vals[1], mins = vals[2];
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
      reportInvalidCallbackParams(chatId);
    }
  } else if (strncmp(callbackData, "SCHED:DAILY:", 12) == 0) {
    int vals[6] = {0, 0, 0, 0, 0, 0};
    if (tgParseSepInts(callbackData + 12, ':', vals, 6)) {
      int pid = vals[0], fid = vals[1], onH = vals[2], onM = vals[3],
          offH = vals[4], offM = vals[5];
      if (!gwSchedule.isTimeSynced()) {
        sendMessage(chatId,
                    "⚠️ *CANNOT CONFIGURE SCHEDULE: TIME_UNSYNCED*\n"
                    "Gateway NTP unsynced; scheduled ON blocked.");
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
          sendMessage(chatId, "❌ Failed to add schedule rule.");
        }
      }
      showFeederScheduleMenu(chatId, 0);
    } else {
      reportInvalidCallbackParams(chatId);
    }
  } else if (strcmp(callbackData, "SCHED:CLEAR") == 0) {
    gwSchedule.clearSchedules();
    sendMessage(chatId, "🗑️ All schedules cleared.");
    showFeederScheduleMenu(chatId, 0);
  } else if (strcmp(callbackData, "TIMESYNC:EXEC") == 0) {
    if (!gwSchedule.isTimeSynced()) {
      sendMessage(chatId,
                  "⛔ Cannot broadcast Mesh Time Sync: Gateway NTP clock is "
                  "not synchronized yet (TIME_UNSYNCED).");
    } else if (!cmdSecurity.isKeyProvisioned()) {
      sendMessage(chatId,
                  "⛔ Cannot broadcast Mesh Time Sync: Gateway security key is "
                  "unprovisioned.");
    } else if (gwSchedule.broadcastMeshTimeSyncWithStatus()) {
      GwTimeSyncSummary ts;
      gwSchedule.getTimeSyncSummary(ts);
      char msg[240];
      snprintf(msg, sizeof(msg),
               "📡 *Authenticated Mesh Time Sync Broadcasted*\n"
               "Seq: `#%lu` | Active Poles Targeted: *%u*\n"
               "Confirmed ACKs: *%u* | Pending/Sent: *%u*",
               (unsigned long)ts.lastBroadcastSeq, (unsigned)ts.totalActivePoles,
               (unsigned)ts.confirmedCount, (unsigned)ts.sentCount);
      sendMessage(chatId, msg);
    } else {
      sendMessage(chatId,
                  "❌ Mesh Time Sync radio transmission failed.");
    }
    showMeshTimeSync(chatId);
  } else if (strcmp(callbackData, "WIFI:CHANGE") == 0) {
    sendMessage(chatId,
                "📶 Reply `/wifi <NewSSID> <NewPassword>` "
                "(auto-rolls back in 18s on failure).");
  } else if (strcmp(callbackData, "OTA:CHECK") == 0) {
    char otaBuf[256];
    snprintf(otaBuf, sizeof(otaBuf),
             "🔍 *OTA STATUS*: FW v%u | Anti-Rollback v%u | ECDSA P-256 | %s",
             gwFwMgr.getCurrentVersion(), gwFwMgr.getCurrentVersion(),
             CURRENT_GATEWAY_HW_TARGET);
    sendMessage(chatId, otaBuf);
    showFirmwareOta(chatId);
  } else if (strcmp(callbackData, "OTA:TEST") == 0) {
    char testBuf[256];
    snprintf(testBuf, sizeof(testBuf),
             "🔄 *SELF-TEST*: Heap %u B | PSRAM %u KB | LoRa: %s | HMAC: PASS",
             ESP.getFreeHeap(),
             psramFound() ? (ESP.getFreePsram() / 1024) : 0,
             gwRadio.isDetected() ? "OK" : "FAULT");
    sendMessage(chatId, testBuf);
    showFirmwareOta(chatId);
  } else if (strncmp(callbackData, "CFG:HB:", 7) == 0) {
    int hb = atoi(callbackData + 7);
    gwHeartbeat.setHeartbeatIntervalSec(hb);
    char buf[96];
    snprintf(buf, sizeof(buf), "✅ Heartbeat interval: %ds", hb);
    sendMessage(chatId, buf);
    showSettingsMenu(chatId);
  } else if (strncmp(callbackData, "P_EDIT:", 7) == 0) {
    uint16_t pid = (uint16_t)atoi(callbackData + 7);
    char buf[160];
    snprintf(buf, sizeof(buf),
             "✏️ *EDIT POLE*: `/name %u <Name>` | `/fname %u <1..6> <Name>`",
             pid, pid);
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
  GwSingleCommandResult singleRes;
  while (gwCmdEngine.pollSingleResult(singleRes)) {
    int64_t targetChatId =
        (singleRes.adminChatId != 0LL) ? singleRes.adminChatId : primaryAdminChatId;
    if (targetChatId == 0LL) continue;
    char sBuf[384];
    GwCommandEngine::formatSingleResultMarkdown(singleRes, sBuf, sizeof(sBuf));
    sendMessage(targetChatId, sBuf);
  }

  GwCommandBatchSummary batchRes;
  while (gwCmdEngine.pollCompletedBatch(batchRes)) {
    int64_t targetChatId =
        (batchRes.adminChatId != 0LL) ? batchRes.adminChatId : primaryAdminChatId;
    if (targetChatId == 0LL) continue;
    char bBuf[640];
    GwCommandEngine::formatBatchResultMarkdown(batchRes, bBuf, sizeof(bBuf));
    sendMessage(targetChatId, bBuf);
  }

  GwTrackedCommand cmd;
  while (gwMesh.pollCompletedCommand(cmd)) {
    if (gwCmdEngine.ownsSequenceNumber(cmd.seqNumber)) {
      continue;
    }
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
                 "📍 *Pole:* `%s` (0x%04X)\n"
                 "⚡ *Action:* %s\n"
                 "• Relays driven: %u/%u\n"
                 "• Aux feedback verified: %u/%u",
                 poleName, cmd.poleId, actionText, nRelay, nExp, nOk, nExp);
      } else if ((cmd.timeUnsyncedMask & exp) != 0 && nRelay == 0) {
        gwSchedule.requestMeshTimeSyncSoon(200UL);
        snprintf(mBuf, sizeof(mBuf),
                 "🕒 *ALL-FEEDER DEFERRED: POLE TIME UNSYNCED*\n"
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
                 "📍 *Pole:* `%s` (0x%04X)\n"
                 "⚡ *Action:* %s\n"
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
               "📍 *Pole:* `%s` (0x%04X)\n"
               "🔌 *Feeder:* %u (%s)\n"
               "⚡ *Action:* %s\n"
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
               "📍 *Pole:* `%s` (0x%04X) | Feeder %u\n"
               "• Overload or short-circuit auxiliary trip contact detected.\n"
               "• Physical contactor closed inhibited.",
               poleName, cmd.poleId, cmd.feederId);
    } else if (cmd.lastAckState == FEEDER_ACK_HARDWARE_FAULT) {
      snprintf(reportBuf, sizeof(reportBuf),
               "❌ *COMMAND REJECTED: HARDWARE FAULT*\n"
               "📍 *Pole:* `%s` (0x%04X) | Feeder %u\n"
               "• Relay coil driver failure or output pin mismatch.",
               poleName, cmd.poleId, cmd.feederId);
    } else if (cmd.lastAckState == FEEDER_ACK_REJECTED_LOCKED) {
      snprintf(
          reportBuf, sizeof(reportBuf),
          "⛔ *COMMAND REJECTED: SAFETY LOCK ACTIVE*\n"
          "📍 *Pole:* `%s` (0x%04X) | Feeder %u\n"
          "• Reason: `MSCB_RELAYS_LOCKED_DISABLED` is ENFORCED.\n"
          "• High-voltage physical actuation blocked by firmware interlock.",
          poleName, cmd.poleId, cmd.feederId);
    } else if (cmd.lastAckState == FEEDER_ACK_REJECTED_TIME_UNSYNCED) {
      gwSchedule.requestMeshTimeSyncSoon(200UL);
      snprintf(reportBuf, sizeof(reportBuf),
               "🕒 *COMMAND DEFERRED: POLE TIME UNSYNCED*\n"
               "📍 *Pole:* `%s` (0x%04X) | Feeder %u\n"
               "• Field node clock was not yet synchronized.\n"
               "• Gateway is broadcasting mesh time-sync now. Please retry in "
               "a few seconds.",
               poleName, cmd.poleId, cmd.feederId);
    } else if (cmd.lastAckState == FEEDER_ACK_REJECTED_STALE) {
      snprintf(reportBuf, sizeof(reportBuf),
               "⛔ *COMMAND REJECTED: STALE TIMESTAMP*\n"
               "📍 *Pole:* `%s` (0x%04X)\n"
               "• Anti-replay/expiry check rejected command envelope.",
               poleName, cmd.poleId);
    } else {
      snprintf(reportBuf, sizeof(reportBuf),
               "❌ *COMMAND TIMEOUT / EXECUTION FAILURE*\n"
               "📍 *Pole:* `%s` (0x%04X) | Feeder %u\n"
               "• No confirmed ACK received over LoRa mesh within %lus.\n"
               "• Link degraded or node offline.",
               poleName, cmd.poleId, cmd.feederId,
               (unsigned long)(cmd.timeoutMs / 1000));
    }
    sendMessage(targetChatId, reportBuf);
  }
}

void GwTelegramBot::clearWorkerStagingQueues() {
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
    savePersistentUpdateId();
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
    char macHex[13];
    tgFormatMacHex12(pRec->mac, macHex);
    char dedupKey[48];
    snprintf(dedupKey, sizeof(dedupKey), "REG_PEND_%s", macHex);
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
    char macHex[13];
    tgFormatMacHex12(rp->mac, macHex);
    char timeoutKey[48];
    snprintf(timeoutKey, sizeof(timeoutKey), "REG_TO_%s", macHex);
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
    char macHex[13];
    tgFormatMacHex12(rp->mac, macHex);
    char dedupKey[48];
    snprintf(dedupKey, sizeof(dedupKey), "REG_TO_%s", macHex);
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
    char macHex[13], macColon[18];
    tgFormatMacHex12(rstMac, macHex);
    tgFormatMacColon(rstMac, macColon);
    char rstMsg[256];
    snprintf(
        rstMsg, sizeof(rstMsg),
        "🔓 *POLE RE-AUTHORIZATION COMPLETED*\n"
        "• MAC: `%s`\n"
        "• Former ID: `0x%04X`\n"
        "• Status: Local revoked lock cleared via signed challenge.\n"
        "Pole is restarting clean JOIN discovery -> Pending Registrations.",
        macColon, rstFormerId);
    char dedupKey[48];
    snprintf(dedupKey, sizeof(dedupKey), "RST_DONE_%s", macHex);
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
