/**
 * @file GwTgParser.h
 * @brief MSCB Smart Pole Gateway - Reusable Telegram Parsing, UTF-8, Escaping & Normalization (R3.4)
 */

#ifndef GW_TG_PARSER_H
#define GW_TG_PARSER_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#if defined(ARDUINO)
  #include <Arduino.h>
#else
  #include "../Tests/ArduinoMock.h"
#endif

// MAC formatting & parsing
bool tgParseMac12Hex(const char* hex, uint8_t mac[6]);
void tgFormatMacHex12(const uint8_t mac[6], char out[13]);
void tgFormatMacColon(const uint8_t mac[6], char out[18]);

// Text token & integer parsers
const char* tgSkipWs(const char* p);
bool tgParseInt(const char*& p, int& outVal);
bool tgParseSepInts(const char* s, char sep, int* outVals, int count);
bool tgParseWord(const char*& p, char* out, size_t cap);
bool tgParseRestLine(const char*& p, char* out, size_t cap);
bool tgParseCoordFloat(const char*& p, float& outVal);

// UTF-8 integrity & escaping
size_t tgUtf8ByteLength(const char* str);
bool tgIsValidUtf8String(const char* str);
void tgTruncateUtf8Safe(char* buf, size_t bufSize);
void tgSanitizeMarkdownToPlain(const char* src, char* dst, size_t maxLen);
void tgEscapeMdText(const char* src, char* dst, size_t maxLen);
void tgEscapeJsonText(const char* src, char* dst, size_t maxLen);
void tgAppendJsonEscapedStr(String& dst, const char* src);

// Reply keyboard / command normalization & callback validation
bool tgHasNormalizedControlText(const char* raw, char* outBuf, size_t outCap);
bool tgCmdEqualsNormalized(const char* cmdText, const char* targetWithOrWithoutEmoji);
bool tgValidateCallbackData(const char* cbData);

#endif // GW_TG_PARSER_H
