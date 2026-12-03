/**
 * @file GwTgOutbox.cpp
 * @brief MSCB Smart Pole Gateway - Persistent Telegram Outbox & Notification Queue (R3.4)
 */

#include "GwTelegramBot.h"
#include <stdio.h>
#include <string.h>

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

void GwTelegramBot::applyTokenChangeOutboxReset() {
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
#endif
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
  clearWorkerStagingQueues();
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
  lockTgState();
  if (updId <= lastProcessedUpdateId && updId <= lastUpdateId) {
    unlockTgState();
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
  unlockTgState();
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
  tgTruncateUtf8Safe(item.text, sizeof(item.text));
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
      tgEscapeMdText(pNameRaw, pName, sizeof(pName));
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
