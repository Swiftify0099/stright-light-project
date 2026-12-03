/**
 * @file GwAuditLog.h
 * @brief MSCB Smart Pole Gateway - Bounded Real-Time System Audit & Alarm Log
 *
 * Replaces static placeholder alarm text with a deterministic ring buffer of
 * real gateway, mesh, registration, command, electrical fault, and time-sync events.
 */

#ifndef GW_AUDIT_LOG_H
#define GW_AUDIT_LOG_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#if defined(ARDUINO)
  #include <Arduino.h>
#else
  #include "../Tests/ArduinoMock.h"
#endif

#include "GwConfig.h"

#define GW_AUDIT_RING_CAPACITY 32

enum GwAuditSeverity : uint8_t {
  GW_AUD_INFO  = 0,
  GW_AUD_WARN  = 1,
  GW_AUD_ERROR = 2
};

enum GwAuditCategory : uint8_t {
  GW_CAT_SYSTEM = 0,
  GW_CAT_REG    = 1,
  GW_CAT_CMD    = 2,
  GW_CAT_ACK    = 3,
  GW_CAT_FAULT  = 4,
  GW_CAT_MESH   = 5,
  GW_CAT_TIME   = 6,
  GW_CAT_ADMIN  = 7
};

struct GwAuditEntry {
  bool            valid;
  uint32_t        seq;
  uint32_t        uptimeSec;
  uint32_t        epochSec;
  uint16_t        poleId;
  GwAuditSeverity severity;
  GwAuditCategory category;
  char            code[16];
  char            detail[88];
};

const char* gwAuditSeverityTag(GwAuditSeverity sev);
const char* gwAuditCategoryTag(GwAuditCategory cat);

class GwAuditLog {
public:
  GwAuditLog();

  void begin();
  void clear();

  void record(GwAuditSeverity sev, GwAuditCategory cat, uint16_t poleId,
              const char* code, const char* detail, uint32_t nowEpoch = 0);
  void recordf(GwAuditSeverity sev, GwAuditCategory cat, uint16_t poleId,
               const char* code, const char* fmt, ...);

  uint8_t  getCount() const { return count; }
  uint32_t getTotalRecorded() const { return totalSeq; }
  uint8_t  countWarningsAndErrors() const;
  bool     getRecentEntry(uint8_t newestOffset, GwAuditEntry& outEntry) const;

  size_t   formatReportMarkdown(char* outBuf, size_t maxLen, uint8_t maxEntries = 10) const;

private:
  GwAuditEntry ring[GW_AUDIT_RING_CAPACITY];
  uint8_t      head;
  uint8_t      count;
  uint32_t     totalSeq;
};

extern GwAuditLog gwAuditLog;

#endif // GW_AUDIT_LOG_H
