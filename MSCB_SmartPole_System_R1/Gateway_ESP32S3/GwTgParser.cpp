/**
 * @file GwTgParser.cpp
 * @brief MSCB Smart Pole Gateway - Reusable Telegram Parsing, UTF-8, Escaping & Normalization (R3.4)
 */

#include "GwTgParser.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

bool tgParseMac12Hex(const char* hex, uint8_t mac[6]) {
  if (!hex || strlen(hex) < 12) return false;
  for (int i = 0; i < 6; i++) {
    char byteStr[3] = {hex[i * 2], hex[i * 2 + 1], '\0'};
    char* endptr = nullptr;
    mac[i] = (uint8_t)strtoul(byteStr, &endptr, 16);
    if (endptr == byteStr) return false;
  }
  return true;
}

void tgFormatMacHex12(const uint8_t mac[6], char out[13]) {
  static const char kHex[] = "0123456789ABCDEF";
  for (int i = 0; i < 6; i++) {
    out[i * 2]     = kHex[(mac[i] >> 4) & 0x0F];
    out[i * 2 + 1] = kHex[mac[i] & 0x0F];
  }
  out[12] = '\0';
}

void tgFormatMacColon(const uint8_t mac[6], char out[18]) {
  static const char kHex[] = "0123456789ABCDEF";
  int pos = 0;
  for (int i = 0; i < 6; i++) {
    if (i > 0) out[pos++] = ':';
    out[pos++] = kHex[(mac[i] >> 4) & 0x0F];
    out[pos++] = kHex[mac[i] & 0x0F];
  }
  out[pos] = '\0';
}

const char* tgSkipWs(const char* p) {
  while (p && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) p++;
  return p;
}

bool tgParseInt(const char*& p, int& outVal) {
  if (!p) return false;
  p = tgSkipWs(p);
  if (*p == '\0') return false;
  char* endptr = nullptr;
  long v = strtol(p, &endptr, 10);
  if (endptr == p) return false;
  outVal = (int)v;
  p = endptr;
  return true;
}

bool tgParseSepInts(const char* s, char sep, int* outVals, int count) {
  if (!s || !outVals || count <= 0) return false;
  const char* p = s;
  for (int i = 0; i < count; i++) {
    if (i > 0 && sep != ' ') {
      if (*p != sep) return false;
      p++;
    }
    if (!tgParseInt(p, outVals[i])) return false;
  }
  return true;
}

bool tgParseWord(const char*& p, char* out, size_t cap) {
  if (!p || !out || cap == 0) return false;
  p = tgSkipWs(p);
  size_t j = 0;
  while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') {
    if (j + 1 < cap) out[j++] = *p;
    p++;
  }
  out[j] = '\0';
  return j > 0;
}

bool tgParseRestLine(const char*& p, char* out, size_t cap) {
  if (!p || !out || cap == 0) return false;
  p = tgSkipWs(p);
  size_t j = 0;
  while (*p && *p != '\n') {
    if (j + 1 < cap) out[j++] = *p;
    p++;
  }
  out[j] = '\0';
  return j > 0;
}

bool tgParseCoordFloat(const char*& p, float& outVal) {
  if (!p) return false;
  p = tgSkipWs(p);
  bool neg = false;
  if (*p == '-') {
    neg = true;
    p++;
  } else if (*p == '+') {
    p++;
  }
  bool hasDigit = false;
  double val = 0.0;
  while (*p >= '0' && *p <= '9') {
    hasDigit = true;
    val = val * 10.0 + (double)(*p - '0');
    p++;
  }
  if (*p == '.') {
    p++;
    double scale = 0.1;
    while (*p >= '0' && *p <= '9') {
      hasDigit = true;
      val += (double)(*p - '0') * scale;
      scale *= 0.1;
      p++;
    }
  }
  if (!hasDigit) return false;
  outVal = (float)(neg ? -val : val);
  return true;
}

size_t tgUtf8ByteLength(const char* str) {
  return str ? strlen(str) : 0U;
}

bool tgIsValidUtf8String(const char* str) {
  if (!str) return false;
  const unsigned char* p = reinterpret_cast<const unsigned char*>(str);
  while (*p != 0) {
    unsigned char b0 = *p;
    if (b0 <= 0x7F) {
      p += 1;
    } else if ((b0 & 0xE0) == 0xC0) {
      unsigned char b1 = p[1];
      if (b0 < 0xC2 || (b1 & 0xC0) != 0x80) return false;
      p += 2;
    } else if ((b0 & 0xF0) == 0xE0) {
      unsigned char b1 = p[1], b2 = p[2];
      if ((b1 & 0xC0) != 0x80 || (b2 & 0xC0) != 0x80) return false;
      if (b0 == 0xE0 && b1 < 0xA0) return false;
      if (b0 == 0xED && b1 >= 0xA0) return false;
      p += 3;
    } else if ((b0 & 0xF8) == 0xF0) {
      unsigned char b1 = p[1], b2 = p[2], b3 = p[3];
      if (b0 > 0xF4 || (b1 & 0xC0) != 0x80 || (b2 & 0xC0) != 0x80 ||
          (b3 & 0xC0) != 0x80)
        return false;
      if (b0 == 0xF0 && b1 < 0x90) return false;
      if (b0 == 0xF4 && b1 > 0x8F) return false;
      p += 4;
    } else {
      return false;
    }
  }
  return true;
}

void tgTruncateUtf8Safe(char* buf, size_t bufSize) {
  if (!buf || bufSize == 0) return;
  buf[bufSize - 1] = '\0';
  size_t len = strlen(buf);
  if (len == 0) return;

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
  if ((lead & 0x80) == 0x00) expected = 1;
  else if ((lead & 0xE0) == 0xC0) expected = 2;
  else if ((lead & 0xF0) == 0xE0) expected = 3;
  else if ((lead & 0xF8) == 0xF0) expected = 4;
  else {
    buf[i - 1] = '\0';
    return;
  }
  size_t actual = len - (i - 1);
  if (actual < expected) {
    buf[i - 1] = '\0';
  }
}

void tgSanitizeMarkdownToPlain(const char* src, char* dst, size_t maxLen) {
  if (!src || !dst || maxLen == 0) return;
  size_t j = 0;
  for (size_t i = 0; src[i] != '\0' && j + 1 < maxLen; i++) {
    char c = src[i];
    if (c != '*' && c != '_' && c != '`') {
      dst[j++] = c;
    }
  }
  dst[j] = '\0';
  tgTruncateUtf8Safe(dst, maxLen);
}

void tgEscapeMdText(const char* src, char* dst, size_t maxLen) {
  if (!dst || maxLen == 0) return;
  if (!src) {
    dst[0] = '\0';
    return;
  }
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
  tgTruncateUtf8Safe(dst, maxLen);
}

void tgEscapeJsonText(const char* src, char* dst, size_t maxLen) {
  if (!dst || maxLen == 0) return;
  if (!src) {
    dst[0] = '\0';
    return;
  }
  size_t j = 0;
  for (size_t i = 0; src[i] != '\0' && j + 1 < maxLen; i++) {
    unsigned char c = (unsigned char)src[i];
    if (c == '"' || c == '\\') {
      if (j + 2 >= maxLen) break;
      dst[j++] = '\\';
      dst[j++] = (char)c;
    } else if (c < 0x20) {
      dst[j++] = ' ';
    } else {
      dst[j++] = (char)c;
    }
  }
  dst[j] = '\0';
  tgTruncateUtf8Safe(dst, maxLen);
}

void tgAppendJsonEscapedStr(String& dst, const char* src) {
  dst += "\"";
  if (src) {
    for (size_t i = 0; src[i] != '\0'; i++) {
      unsigned char c = (unsigned char)src[i];
      if (c == '"') dst += "\\\"";
      else if (c == '\\') dst += "\\\\";
      else if (c == '\n') dst += "\\n";
      else if (c == '\r') dst += "\\r";
      else if (c == '\t') dst += "\\t";
      else if (c < 0x20) {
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

bool tgHasNormalizedControlText(const char* raw, char* outBuf, size_t outCap) {
  if (!raw || !outBuf || outCap == 0) return false;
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

bool tgCmdEqualsNormalized(const char* cmdText, const char* targetWithOrWithoutEmoji) {
  if (!cmdText || !targetWithOrWithoutEmoji) return false;
  char a[96], b[96];
  tgHasNormalizedControlText(cmdText, a, sizeof(a));
  tgHasNormalizedControlText(targetWithOrWithoutEmoji, b, sizeof(b));
  return strcmp(a, b) == 0;
}

bool tgValidateCallbackData(const char* cbData) {
  if (!cbData) return false;
  size_t len = strlen(cbData);
  if (len == 0 || len > 64) return false;
  for (size_t i = 0; i < len; i++) {
    unsigned char c = (unsigned char)cbData[i];
    if (c < 0x20 || c > 0x7E) return false;
  }
  return true;
}
