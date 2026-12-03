/**
 * @file GwTgMenuBuilder.cpp
 * @brief MSCB Smart Pole Gateway - Reusable Inline Keyboard & Pole Label Builder (R3.4)
 */

#include "GwTgMenuBuilder.h"
#include "GwTgParser.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

const char* tgPoleDisplayName(const RegisteredPole* p) {
  if (!p) return "POLE";
  return (strlen(p->displayName) > 0) ? p->displayName : p->stringId;
}

void tgFormatVoltLabel(const RegisteredPole* p, char* out, size_t cap,
                       const char* unavailText) {
  if (!out || cap == 0) return;
  if (p && p->voltageValid == MEAS_VALID && !std::isnan(p->lastBusVoltage) &&
      p->lastBusVoltage >= 0.0f) {
    snprintf(out, cap, "%0.1f VAC", p->lastBusVoltage);
  } else {
    snprintf(out, cap, "%s", unavailText ? unavailText : "SENSOR UNAVAILABLE");
  }
}

void tgFormatLastSeenLabel(const RegisteredPole* p, uint32_t nowUptimeSec,
                           char* out, size_t cap) {
  if (!out || cap == 0) return;
  if (!p || p->lastSeenTimestamp == 0) {
    snprintf(out, cap, "Awaiting packet after reboot");
    return;
  }
  if (nowUptimeSec >= p->lastSeenTimestamp) {
    uint32_t age = nowUptimeSec - p->lastSeenTimestamp;
    snprintf(out, cap, "%lus ago", (unsigned long)age);
  } else {
    snprintf(out, cap, "Awaiting packet after reboot");
  }
}

void tgAppendKbBtn(String& kb, const char* text, const char* cb, bool trailingComma) {
  char safeText[96];
  char safeCb[68];
  tgEscapeJsonText(text ? text : "?", safeText, sizeof(safeText));
  tgEscapeJsonText(cb ? cb : "MENU:MAIN", safeCb, sizeof(safeCb));
  kb += "{\"text\":\"";
  kb += safeText;
  kb += "\",\"callback_data\":\"";
  kb += safeCb;
  kb += "\"}";
  if (trailingComma) kb += ",";
}

void tgAppendKbNavRow(String& kb, const char* cbPrefix, uint8_t page,
                      uint8_t totalPages, const char* midText,
                      const char* midCb, const char* backText,
                      const char* backCb) {
  kb += "[";
  char cbBuf[48];
  if (page > 0) {
    snprintf(cbBuf, sizeof(cbBuf), "%s:%u", cbPrefix, (unsigned)(page - 1));
    tgAppendKbBtn(kb, "◀ Prev", cbBuf, true);
  }
  if (page + 1 < totalPages) {
    snprintf(cbBuf, sizeof(cbBuf), "%s:%u", cbPrefix, (unsigned)(page + 1));
    tgAppendKbBtn(kb, "Next ▶", cbBuf, true);
  }
  if (midText && midCb && !(page > 0 && page + 1 < totalPages)) {
    tgAppendKbBtn(kb, midText, midCb, true);
  }
  tgAppendKbBtn(kb, backText, backCb, false);
  kb += "]]";
}

GwTgKeyboardBuilder::GwTgKeyboardBuilder()
  : inRow(false), rowBtnCount(0), rowCount(0), buttonCount(0), finished(false) {}

void GwTgKeyboardBuilder::begin(size_t reserveBytes) {
  kb = "[";
  kb.reserve(reserveBytes);
  inRow = false;
  rowBtnCount = 0;
  rowCount = 0;
  buttonCount = 0;
  finished = false;
}

bool GwTgKeyboardBuilder::beginRow() {
  if (finished || inRow) return false;
  if (rowCount > 0) kb += ",";
  kb += "[";
  inRow = true;
  rowBtnCount = 0;
  return true;
}

bool GwTgKeyboardBuilder::addButton(const char* text, const char* cb) {
  if (finished || buttonCount >= GW_TG_MAX_MENU_BUTTONS) return false;
  if (!tgValidateCallbackData(cb)) return false;
  if (!inRow) {
    if (!beginRow()) return false;
  }
  if (rowBtnCount > 0) kb += ",";
  tgAppendKbBtn(kb, text, cb, false);
  rowBtnCount++;
  buttonCount++;
  return true;
}

void GwTgKeyboardBuilder::endRow() {
  if (!inRow) return;
  kb += "]";
  inRow = false;
  rowBtnCount = 0;
  rowCount++;
}

bool GwTgKeyboardBuilder::addPaginationRow(const char* cbPrefix, uint8_t page,
                                           uint8_t totalPages, const char* midText,
                                           const char* midCb, const char* backText,
                                           const char* backCb) {
  if (inRow) endRow();
  if (!beginRow()) return false;
  char cbBuf[48];
  if (page > 0) {
    snprintf(cbBuf, sizeof(cbBuf), "%s:%u", cbPrefix, (unsigned)(page - 1));
    addButton("◀ Prev", cbBuf);
  }
  if (page + 1 < totalPages) {
    snprintf(cbBuf, sizeof(cbBuf), "%s:%u", cbPrefix, (unsigned)(page + 1));
    addButton("Next ▶", cbBuf);
  }
  if (midText && midCb && !(page > 0 && page + 1 < totalPages) &&
      buttonCount + 1 < GW_TG_MAX_MENU_BUTTONS) {
    addButton(midText, midCb);
  }
  addButton(backText, backCb);
  endRow();
  return true;
}

void GwTgKeyboardBuilder::finish() {
  if (inRow) endRow();
  if (!finished) {
    kb += "]";
    finished = true;
  }
}
