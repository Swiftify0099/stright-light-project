/**
 * @file GwAuditLog.cpp
 * @brief MSCB Smart Pole Gateway - Bounded Real-Time System Audit & Alarm Log
 */

#include "GwAuditLog.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

GwAuditLog gwAuditLog;

const char* gwAuditSeverityTag(GwAuditSeverity sev) {
  switch (sev) {
    case GW_AUD_WARN:  return "WARN";
    case GW_AUD_ERROR: return "ERR";
    case GW_AUD_INFO:
    default:           return "INFO";
  }
}

const char* gwAuditCategoryTag(GwAuditCategory cat) {
  switch (cat) {
    case GW_CAT_REG:   return "REG";
    case GW_CAT_CMD:   return "CMD";
    case GW_CAT_ACK:   return "ACK";
    case GW_CAT_FAULT: return "FLT";
    case GW_CAT_MESH:  return "MESH";
    case GW_CAT_TIME:  return "TIME";
    case GW_CAT_ADMIN: return "ADM";
    case GW_CAT_SYSTEM:
    default:           return "SYS";
  }
}

GwAuditLog::GwAuditLog()
  : head(0), count(0), totalSeq(0) {
  memset(ring, 0, sizeof(ring));
}

void GwAuditLog::begin() {
  clear();
  record(GW_AUD_INFO, GW_CAT_SYSTEM, 0, "BOOT", "Gateway started in safe standby");
}

void GwAuditLog::clear() {
  memset(ring, 0, sizeof(ring));
  head = 0;
  count = 0;
  totalSeq = 0;
}

void GwAuditLog::record(GwAuditSeverity sev, GwAuditCategory cat, uint16_t poleId,
                        const char* code, const char* detail, uint32_t nowEpoch) {
  GwAuditEntry& slot = ring[head];
  memset(&slot, 0, sizeof(slot));
  slot.valid     = true;
  slot.seq       = ++totalSeq;
  slot.uptimeSec = (uint32_t)(millis() / 1000UL);
  slot.epochSec  = nowEpoch;
  slot.poleId    = poleId;
  slot.severity  = sev;
  slot.category  = cat;
  snprintf(slot.code, sizeof(slot.code), "%s", code ? code : "EVT");
  snprintf(slot.detail, sizeof(slot.detail), "%s", detail ? detail : "");

  head = (uint8_t)((head + 1U) % GW_AUDIT_RING_CAPACITY);
  if (count < GW_AUDIT_RING_CAPACITY) {
    count++;
  }
}

void GwAuditLog::recordf(GwAuditSeverity sev, GwAuditCategory cat, uint16_t poleId,
                         const char* code, const char* fmt, ...) {
  char buf[88];
  buf[0] = '\0';
  if (fmt) {
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
  }
  record(sev, cat, poleId, code, buf, 0);
}

uint8_t GwAuditLog::countWarningsAndErrors() const {
  uint8_t hits = 0;
  for (uint8_t i = 0; i < count; i++) {
    GwAuditEntry e;
    if (getRecentEntry(i, e) && (e.severity != GW_AUD_INFO)) {
      hits++;
    }
  }
  return hits;
}

bool GwAuditLog::getRecentEntry(uint8_t newestOffset, GwAuditEntry& outEntry) const {
  if (newestOffset >= count || count == 0) {
    return false;
  }
  int idx = (int)head - 1 - (int)newestOffset;
  while (idx < 0) {
    idx += GW_AUDIT_RING_CAPACITY;
  }
  const GwAuditEntry& e = ring[idx % GW_AUDIT_RING_CAPACITY];
  if (!e.valid) {
    return false;
  }
  outEntry = e;
  return true;
}

size_t GwAuditLog::formatReportMarkdown(char* outBuf, size_t maxLen, uint8_t maxEntries) const {
  if (!outBuf || maxLen == 0) {
    return 0;
  }
  size_t off = 0;
  int n = snprintf(outBuf, maxLen,
                   "*System Event & Alarm Log*\n"
                   "Stored: %u/%u | Warn/Err: %u | Total: %lu\n\n",
                   count, (unsigned)GW_AUDIT_RING_CAPACITY,
                   countWarningsAndErrors(), (unsigned long)totalSeq);
  if (n > 0) {
    off = ((size_t)n < maxLen) ? (size_t)n : (maxLen - 1);
  }
  if (count == 0) {
    snprintf(outBuf + off, maxLen - off, "No events recorded yet.");
    return strlen(outBuf);
  }

  uint8_t lim = (maxEntries == 0 || maxEntries > count) ? count : maxEntries;
  for (uint8_t i = 0; i < lim && (off + 8) < maxLen; i++) {
    GwAuditEntry e;
    if (!getRecentEntry(i, e)) {
      continue;
    }
    char poleTag[14];
    if (e.poleId > 0) {
      snprintf(poleTag, sizeof(poleTag), "P%u", (unsigned)e.poleId);
    } else {
      snprintf(poleTag, sizeof(poleTag), "GW");
    }
    int lineLen = snprintf(outBuf + off, maxLen - off,
                           "#%lu [%s/%s %s +%lus] %s: %s\n",
                           (unsigned long)e.seq,
                           gwAuditSeverityTag(e.severity),
                           gwAuditCategoryTag(e.category),
                           poleTag,
                           (unsigned long)e.uptimeSec,
                           e.code,
                           e.detail);
    if (lineLen <= 0 || (off + (size_t)lineLen) >= maxLen) {
      break;
    }
    off += (size_t)lineLen;
  }
  outBuf[maxLen - 1] = '\0';
  return off;
}
