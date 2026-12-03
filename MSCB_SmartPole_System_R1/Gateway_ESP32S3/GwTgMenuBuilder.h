/**
 * @file GwTgMenuBuilder.h
 * @brief MSCB Smart Pole Gateway - Reusable Inline Keyboard & Pole Label Builder (R3.4)
 */

#ifndef GW_TG_MENU_BUILDER_H
#define GW_TG_MENU_BUILDER_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#if defined(ARDUINO)
  #include <Arduino.h>
#else
  #include "../Tests/ArduinoMock.h"
#endif

#include "GwNodeRegistry.h"

#define GW_TG_MAX_MENU_BUTTONS 6

const char* tgPoleDisplayName(const RegisteredPole* p);
void tgFormatVoltLabel(const RegisteredPole* p, char* out, size_t cap,
                       const char* unavailText = "SENSOR UNAVAILABLE");
void tgFormatLastSeenLabel(const RegisteredPole* p, uint32_t nowUptimeSec,
                           char* out, size_t cap);

void tgAppendKbBtn(String& kb, const char* text, const char* cb,
                   bool trailingComma = false);
void tgAppendKbNavRow(String& kb, const char* cbPrefix, uint8_t page,
                      uint8_t totalPages, const char* midText,
                      const char* midCb, const char* backText,
                      const char* backCb);

class GwTgKeyboardBuilder {
public:
  GwTgKeyboardBuilder();

  void begin(size_t reserveBytes = 512);
  bool beginRow();
  bool addButton(const char* text, const char* cb);
  void endRow();
  bool addPaginationRow(const char* cbPrefix, uint8_t page, uint8_t totalPages,
                        const char* midText, const char* midCb,
                        const char* backText, const char* backCb);
  void finish();

  const char* c_str() const { return kb.c_str(); }
  uint8_t getButtonCount() const { return buttonCount; }

private:
  String  kb;
  bool    inRow;
  uint8_t rowBtnCount;
  uint8_t rowCount;
  uint8_t buttonCount;
  bool    finished;
};

#endif // GW_TG_MENU_BUILDER_H
