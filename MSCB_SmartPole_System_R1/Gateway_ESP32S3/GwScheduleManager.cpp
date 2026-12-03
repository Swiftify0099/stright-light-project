/**
 * @file GwScheduleManager.cpp
 * @brief MSCB Smart Pole Gateway - Feeder Timer, Scheduling & Mesh Time Synchronization Implementation
 * @version 1.0.0
 */

#include "GwScheduleManager.h"
#include "GwCommandEngine.h"
#include "GwMeshCoordinator.h"
#include "GwNodeRegistry.h"
#include "GwAuditLog.h"
#include <string.h>
#include <stdio.h>

GwScheduleManager gwSchedule;

static void dispatchScheduleCommand(uint16_t poleId, uint8_t feederId,
                                    uint8_t action, uint8_t activeGroupMask,
                                    const char* srcTag) {
  GwCommandRequest req;
  if (feederId == 0) {
    uint8_t mask = (activeGroupMask != 0) ? activeGroupMask : (uint8_t)MSCB_FEEDER_MASK_ALL;
    gwInitCommandRequest(req, CMD_TARGET_POLE_FEEDER_MASK, poleId, 0, mask, action, 0, srcTag);
  } else {
    gwInitCommandRequest(req, CMD_TARGET_SINGLE_FEEDER, poleId, feederId, 0, action, 0, srcTag);
  }
  gwCmdEngine.submitRequest(req);
}

GwScheduleManager::GwScheduleManager() :
  ruleCount(0),
  lastServiceMs(0),
  lastMeshSyncMs(0),
  lastNtpCheckMs(0),
  initialSyncSent(false),
  pendingImmediateSync(false),
  pendingSyncAtMs(0),
  lastBroadcastSeq(0),
  lastBroadcastEpoch(0)
{
  memset(rules, 0, sizeof(rules));
  memset(autoOffStartMs, 0, sizeof(autoOffStartMs));
  memset(autoOffArmedMsValid, 0, sizeof(autoOffArmedMsValid));
  memset(timeSyncNodes, 0, sizeof(timeSyncNodes));
}

bool GwScheduleManager::begin() {
#if defined(ARDUINO)
  // Configure India Standard Time (UTC +05:30)
  setenv("TZ", "IST-5:30", 1);
  tzset();
  configTzTime("IST-5:30", "pool.ntp.org", "time.google.com", "time.windows.com");
#endif
  loadSchedules();
  memset(autoOffStartMs, 0, sizeof(autoOffStartMs));
  memset(autoOffArmedMsValid, 0, sizeof(autoOffArmedMsValid));
  memset(timeSyncNodes, 0, sizeof(timeSyncNodes));
  lastServiceMs = millis();
  lastMeshSyncMs = millis();
  initialSyncSent = false;
  pendingImmediateSync = false;
  pendingSyncAtMs = 0;
  lastBroadcastSeq = 0;
  lastBroadcastEpoch = 0;
  return true;
}

void GwScheduleManager::requestMeshTimeSyncSoon(uint32_t delayMs) {
  if (!isTimeSynced()) return;
  uint32_t target = millis() + delayMs;
  if (!pendingImmediateSync || (int32_t)(target - pendingSyncAtMs) < 0) {
    pendingImmediateSync = true;
    pendingSyncAtMs = target;
  }
}

bool GwScheduleManager::isTimeSynced() const {
#if defined(ARDUINO)
  time_t now = time(nullptr);
  return (now > 1700000000UL); // Legitimate epoch check (year > 2023)
#else
  return true;
#endif
}

uint32_t GwScheduleManager::getEpoch() const {
#if defined(ARDUINO)
  return (uint32_t)time(nullptr);
#else
  return 1795435000UL;
#endif
}

void GwScheduleManager::getIstTimeStr(char* outBuf, size_t maxLen) const {
  if (!outBuf || maxLen == 0) return;
  if (!isTimeSynced()) {
    snprintf(outBuf, maxLen, "TIME_UNSYNCED (NTP pending)");
    return;
  }
  time_t now = time(nullptr);
  struct tm timeinfo;
#if defined(ARDUINO)
  localtime_r(&now, &timeinfo);
#else
  struct tm* t = localtime(&now);
  if (t) timeinfo = *t;
  else memset(&timeinfo, 0, sizeof(timeinfo));
#endif
  strftime(outBuf, maxLen, "%Y-%m-%d %H:%M:%S IST", &timeinfo);
}

void GwScheduleManager::broadcastMeshTimeSync() {
  (void)broadcastMeshTimeSyncWithStatus();
}

int GwScheduleManager::findTimeSyncSlot(uint16_t poleId) const {
  for (int i = 0; i < GW_MAX_MANAGED_POLES; i++) {
    if (timeSyncNodes[i].inUse && timeSyncNodes[i].poleId == poleId) {
      return i;
    }
  }
  return -1;
}

int GwScheduleManager::ensureTimeSyncSlot(uint16_t poleId) {
  int idx = findTimeSyncSlot(poleId);
  if (idx >= 0) return idx;
  for (int i = 0; i < GW_MAX_MANAGED_POLES; i++) {
    if (!timeSyncNodes[i].inUse) {
      memset(&timeSyncNodes[i], 0, sizeof(timeSyncNodes[i]));
      timeSyncNodes[i].inUse  = true;
      timeSyncNodes[i].poleId = poleId;
      timeSyncNodes[i].state  = TIME_SYNC_UNSYNCED;
      return i;
    }
  }
  return -1;
}

bool GwScheduleManager::broadcastMeshTimeSyncWithStatus() {
  if (!isTimeSynced()) {
    #if defined(ARDUINO)
    Serial.println(F("[SCHEDULE] Cannot broadcast time sync: Gateway NTP not synced yet."));
    #endif
    gwAuditLog.record(GW_AUD_WARN, GW_CAT_TIME, 0, "TIME_UNSYNC",
                      "Skipped time broadcast: Gateway NTP unsynced");
    return false;
  }
  uint32_t epoch = getEpoch();
  PktTimeSyncPayload syncPkt;
  if (!cmdSecurity.createTimeSyncPacket(epoch, syncPkt)) {
    #if defined(ARDUINO)
    Serial.println(F("[SCHEDULE] Failed to create authenticated time sync packet (key not provisioned)."));
    #endif
    gwAuditLog.record(GW_AUD_WARN, GW_CAT_TIME, 0, "TIME_NOKEY",
                      "Skipped time broadcast: key unprovisioned");
    return false;
  }

  MeshWireFrame frame;
  memset(&frame, 0, sizeof(MeshWireFrame));

  frame.header.magic[0] = MSCB_PROTOCOL_MAGIC_0;
  frame.header.magic[1] = MSCB_PROTOCOL_MAGIC_1;
  frame.header.version = MSCB_PROTOCOL_VERSION;
  frame.header.type = PKT_CMD_TIME_SYNC;
  frame.header.priority = PRIO_ROUTINE;
  frame.header.hopCount = 0;
  frame.header.maxHops = GW_MESH_MAX_HOPS;
  frame.header.seqNumber = (uint16_t)(syncPkt.sequenceNumber & 0xFFFF);
  frame.header.srcAddress = MSCB_GATEWAY_NODE_ID;
  frame.header.dstAddress = MSCB_BROADCAST_NODE_ID;
  frame.header.nextHop = MSCB_BROADCAST_NODE_ID;
  frame.header.previousHopAddress = MSCB_GATEWAY_NODE_ID;
  frame.header.payloadLen = sizeof(PktTimeSyncPayload);
  memcpy(frame.payload, &syncPkt, sizeof(PktTimeSyncPayload));
  frame.header.hopAuthToken = cmdSecurity.computeFrameHopAuthToken(frame);

  bool sent = gwRadio.sendPacket(frame);
  if (sent) {
    initialSyncSent = true;
    lastMeshSyncMs = millis();
  }
  lastBroadcastSeq = syncPkt.sequenceNumber;
  lastBroadcastEpoch = epoch;

  uint8_t totalPoles = gwRegistry.getActiveCount();
  for (uint8_t i = 0; i < totalPoles; i++) {
    const RegisteredPole* p = gwRegistry.getPoleByIndex(i);
    if (!p || p->status != POLE_STATUS_ACTIVE) continue;
    int slot = ensureTimeSyncSlot(p->poleId);
    if (slot >= 0) {
      timeSyncNodes[slot].lastSentSeq = syncPkt.sequenceNumber;
      timeSyncNodes[slot].state = sent ? TIME_SYNC_SENT : TIME_SYNC_FAILED;
    }
  }

  gwAuditLog.recordf(sent ? GW_AUD_INFO : GW_AUD_ERROR, GW_CAT_TIME, 0,
                     "TIME_BCAST", "seq=%lu ep=%lu tx=%s",
                     (unsigned long)syncPkt.sequenceNumber,
                     (unsigned long)epoch,
                     sent ? "OK" : "FAIL");
  #if defined(ARDUINO)
  Serial.printf("[SCHEDULE] Broadcasted authenticated mesh time sync UTC epoch: %lu (tx=%s)\n",
                (unsigned long)epoch, sent ? "OK" : "FAIL");
  #endif
  return sent;
}

void GwScheduleManager::onTimeSyncAck(const PktTimeSyncAckPayload& ack) {
  if (!mscbIsValidAssignedPoleId(ack.poleId)) return;
  int slot = ensureTimeSyncSlot(ack.poleId);
  if (slot < 0) return;

  GwPoleTimeSyncEntry& e = timeSyncNodes[slot];
  e.lastAckSeq      = ack.sequenceNumber;
  e.lastSyncedEpoch = ack.syncedEpochSec;
  e.lastAckMs       = millis();
  e.state           = (ack.status == TIME_SYNC_ACK_OK) ? TIME_SYNC_CONFIRMED : TIME_SYNC_FAILED;

  gwAuditLog.recordf((ack.status == TIME_SYNC_ACK_OK) ? GW_AUD_INFO : GW_AUD_WARN,
                     GW_CAT_TIME, ack.poleId, "TIME_ACK",
                     "seq=%lu ep=%lu st=%u",
                     (unsigned long)ack.sequenceNumber,
                     (unsigned long)ack.syncedEpochSec,
                     (unsigned)ack.status);
}

TimeSyncNodeState GwScheduleManager::getPoleTimeSyncState(uint16_t poleId) const {
  int slot = findTimeSyncSlot(poleId);
  if (slot < 0) return TIME_SYNC_UNSYNCED;
  return timeSyncNodes[slot].state;
}

void GwScheduleManager::getTimeSyncSummary(GwTimeSyncSummary& outSummary) const {
  memset(&outSummary, 0, sizeof(outSummary));
  outSummary.gatewayTimeSynced  = isTimeSynced();
  outSummary.lastBroadcastSeq   = lastBroadcastSeq;
  outSummary.lastBroadcastEpoch = lastBroadcastEpoch;

  uint8_t totalPoles = gwRegistry.getActiveCount();
  for (uint8_t i = 0; i < totalPoles; i++) {
    const RegisteredPole* p = gwRegistry.getPoleByIndex(i);
    if (!p || p->status != POLE_STATUS_ACTIVE) continue;
    outSummary.totalActivePoles++;
    TimeSyncNodeState st = getPoleTimeSyncState(p->poleId);
    switch (st) {
      case TIME_SYNC_CONFIRMED: outSummary.confirmedCount++; break;
      case TIME_SYNC_SENT:
      case TIME_SYNC_PENDING:   outSummary.sentCount++; break;
      case TIME_SYNC_FAILED:    outSummary.failedCount++; break;
      case TIME_SYNC_UNSYNCED:
      default:                  outSummary.unsyncedCount++; break;
    }
  }
}

void GwScheduleManager::removeTimeSyncForPole(uint16_t poleId) {
  int slot = findTimeSyncSlot(poleId);
  if (slot >= 0) {
    memset(&timeSyncNodes[slot], 0, sizeof(timeSyncNodes[slot]));
  }
}

bool GwScheduleManager::addSchedule(uint16_t poleId, uint8_t feederId,
                                    uint8_t onH, uint8_t onM, uint8_t offH, uint8_t offM,
                                    bool recurring) {
  if (ruleCount >= GW_MAX_SCHEDULE_RULES) return false;
  if (onH > 23 || onM > 59 || offH > 23 || offM > 59) return false;

  FeederScheduleRule &r = rules[ruleCount++];
  r.enabled = true;
  r.poleId = poleId;
  r.feederId = feederId;
  r.onHour = onH;
  r.onMinute = onM;
  r.offHour = offH;
  r.offMinute = offM;
  r.recurringDaily = recurring;
  r.lastTriggeredDay = 0;
  r.lastOffTriggeredDay = 0;
  r.autoOffArmed = false;
  r.autoOffMinutes = 0;
  r.autoOffStartEpoch = 0;

  saveSchedules();
  return true;
}

bool GwScheduleManager::armAutoOffTimer(uint16_t poleId, uint8_t feederId, uint32_t minutes) {
  if (minutes == 0) return false;
  uint32_t nowMs = millis();

  // Check if existing rule exists for this pole/feeder
  for (uint8_t i = 0; i < ruleCount; i++) {
    if (rules[i].poleId == poleId && rules[i].feederId == feederId) {
      rules[i].enabled = true;
      rules[i].autoOffArmed = true;
      rules[i].autoOffMinutes = minutes;
      rules[i].autoOffStartEpoch = getEpoch();
      autoOffStartMs[i] = nowMs;
      autoOffArmedMsValid[i] = true;
      saveSchedules();
      return true;
    }
  }

  // Create new rule for countdown auto-off
  if (ruleCount < GW_MAX_SCHEDULE_RULES) {
    uint8_t idx = ruleCount++;
    FeederScheduleRule &r = rules[idx];
    r.enabled = true;
    r.poleId = poleId;
    r.feederId = feederId;
    r.recurringDaily = false;
    r.onHour = 0; r.onMinute = 0;
    r.offHour = 0; r.offMinute = 0;
    r.lastTriggeredDay = 0;
    r.lastOffTriggeredDay = 0;
    r.autoOffArmed = true;
    r.autoOffMinutes = minutes;
    r.autoOffStartEpoch = getEpoch();
    autoOffStartMs[idx] = nowMs;
    autoOffArmedMsValid[idx] = true;
    saveSchedules();
    return true;
  }
  return false;
}

bool GwScheduleManager::cancelAutoOffTimer(uint16_t poleId, uint8_t feederId) {
  bool found = false;
  for (uint8_t i = 0; i < ruleCount; i++) {
    if (rules[i].poleId == poleId && rules[i].feederId == feederId) {
      rules[i].autoOffArmed = false;
      rules[i].autoOffMinutes = 0;
      rules[i].autoOffStartEpoch = 0;
      autoOffStartMs[i] = 0;
      autoOffArmedMsValid[i] = false;
      found = true;
    }
  }
  if (found) saveSchedules();
  return found;
}

bool GwScheduleManager::toggleSchedule(uint8_t index) {
  if (index >= ruleCount) return false;
  rules[index].enabled = !rules[index].enabled;
  saveSchedules();
  return true;
}

bool GwScheduleManager::removeSchedule(uint8_t index) {
  if (index >= ruleCount) return false;
  for (uint8_t i = index; i < ruleCount - 1; i++) {
    rules[i] = rules[i + 1];
    autoOffStartMs[i] = autoOffStartMs[i + 1];
    autoOffArmedMsValid[i] = autoOffArmedMsValid[i + 1];
  }
  ruleCount--;
  autoOffStartMs[ruleCount] = 0;
  autoOffArmedMsValid[ruleCount] = false;
  saveSchedules();
  return true;
}

void GwScheduleManager::removeSchedulesForPole(uint16_t poleId) {
  bool changed = false;
  for (int i = (int)ruleCount - 1; i >= 0; i--) {
    if (rules[i].poleId == poleId) {
      for (uint8_t j = (uint8_t)i; j + 1 < ruleCount; j++) {
        rules[j] = rules[j + 1];
        autoOffStartMs[j] = autoOffStartMs[j + 1];
        autoOffArmedMsValid[j] = autoOffArmedMsValid[j + 1];
      }
      ruleCount--;
      memset(&rules[ruleCount], 0, sizeof(FeederScheduleRule));
      autoOffStartMs[ruleCount] = 0;
      autoOffArmedMsValid[ruleCount] = false;
      changed = true;
    }
  }
  if (changed) saveSchedules();
}

void GwScheduleManager::removeSchedulesForFeeder(uint16_t poleId, uint8_t feederId) {
  if (feederId == 0) {
    removeSchedulesForPole(poleId);
    return;
  }
  bool changed = false;
  for (int i = (int)ruleCount - 1; i >= 0; i--) {
    if (rules[i].poleId == poleId && rules[i].feederId == feederId) {
      for (uint8_t j = (uint8_t)i; j + 1 < ruleCount; j++) {
        rules[j] = rules[j + 1];
        autoOffStartMs[j] = autoOffStartMs[j + 1];
        autoOffArmedMsValid[j] = autoOffArmedMsValid[j + 1];
      }
      ruleCount--;
      memset(&rules[ruleCount], 0, sizeof(FeederScheduleRule));
      autoOffStartMs[ruleCount] = 0;
      autoOffArmedMsValid[ruleCount] = false;
      changed = true;
    }
  }
  if (changed) saveSchedules();
}

void GwScheduleManager::clearSchedules() {
  ruleCount = 0;
  saveSchedules();
}

const FeederScheduleRule* GwScheduleManager::getSchedule(uint8_t index) const {
  if (index >= ruleCount) return NULL;
  return &rules[index];
}

void GwScheduleManager::evaluateSchedules(uint32_t nowEpoch) {
  time_t now = (time_t)nowEpoch;
  struct tm timeinfo;
#if defined(ARDUINO)
  localtime_r(&now, &timeinfo);
#else
  struct tm* t = localtime(&now);
  if (t) timeinfo = *t;
  else memset(&timeinfo, 0, sizeof(timeinfo));
#endif

  bool synced = isTimeSynced();

  for (uint8_t i = 0; i < ruleCount; i++) {
    FeederScheduleRule &r = rules[i];
    if (!r.enabled) continue;

    // Skip individually deactivated or removed feeders
    if (r.feederId >= 1 && r.feederId <= MSCB_FEEDERS_PER_POLE &&
        gwRegistry.getFeederStatus(r.poleId, r.feederId) != FEEDER_STATUS_ACTIVE) {
      continue;
    }
    uint8_t activeGroupMask = (uint8_t)(0x3F & ~gwRegistry.getFeederDisabledMask(r.poleId));

    // 1. Auto-OFF Countdown Timer Evaluation (monotonic millis() avoids NTP step jumps)
    if (r.autoOffArmed && r.autoOffMinutes > 0) {
      bool fired = false;
      if (autoOffArmedMsValid[i]) {
        uint32_t elapsedMs = (uint32_t)(millis() - autoOffStartMs[i]);
        fired = (elapsedMs >= (uint32_t)(r.autoOffMinutes * 60000UL));
      } else {
        // After reboot: rebase monotonic timer unless both epochs are valid synced UTC times
        if (synced && r.autoOffStartEpoch > 1700000000UL && nowEpoch >= r.autoOffStartEpoch) {
          fired = ((nowEpoch - r.autoOffStartEpoch) >= (r.autoOffMinutes * 60UL));
        } else {
          autoOffStartMs[i] = millis();
          autoOffArmedMsValid[i] = true;
        }
      }
      if (fired) {
        #if defined(ARDUINO)
        Serial.printf("[SCHEDULE] ⏰ Auto-OFF timer fired for Pole 0x%04X Feeder %u\n", r.poleId, r.feederId);
        #endif
        dispatchScheduleCommand(r.poleId, r.feederId, 0, activeGroupMask, "AUTOOFF");
        r.autoOffArmed = false;
        r.autoOffMinutes = 0;
        r.autoOffStartEpoch = 0;
        autoOffStartMs[i] = 0;
        autoOffArmedMsValid[i] = false;
      }
    }

    // 2. Wall-Clock Schedule Evaluation (Strict safety: requires synchronized time)
    if (!synced) {
      continue; // Never trigger scheduled ON if time is unsynchronized!
    }

    // Scheduled ON check
    if (timeinfo.tm_hour == r.onHour && timeinfo.tm_min == r.onMinute) {
      if (r.lastTriggeredDay != timeinfo.tm_mday) {
        r.lastTriggeredDay = timeinfo.tm_mday;
        if (r.feederId != 0 || activeGroupMask != 0) {
          #if defined(ARDUINO)
          Serial.printf("[SCHEDULE] ⏰ Scheduled ON fired for Pole 0x%04X Feeder %u\n", r.poleId, r.feederId);
          #endif
          dispatchScheduleCommand(r.poleId, r.feederId, 1, activeGroupMask, "SCHED");
        }
        if (!r.recurringDaily) {
          r.enabled = false; // Disable one-time schedule
        }
      }
    }

    // Scheduled OFF check
    if (timeinfo.tm_hour == r.offHour && timeinfo.tm_min == r.offMinute) {
      if (r.lastOffTriggeredDay != timeinfo.tm_mday) {
        r.lastOffTriggeredDay = timeinfo.tm_mday;
        #if defined(ARDUINO)
        Serial.printf("[SCHEDULE] ⏰ Scheduled OFF fired for Pole 0x%04X Feeder %u\n", r.poleId, r.feederId);
        #endif
        dispatchScheduleCommand(r.poleId, r.feederId, 0, activeGroupMask, "SCHED");
      }
    }
  }
}

void GwScheduleManager::service() {
  uint32_t nowMs = millis();

  // Evaluate rules every 1 second
  if (nowMs - lastServiceMs >= 1000) {
    lastServiceMs = nowMs;
    evaluateSchedules(getEpoch());
  }

  // Send initial time-sync as soon as NTP locks, or when a node confirms/recovers
  if (isTimeSynced()) {
    if (!initialSyncSent) {
      initialSyncSent = true;
      lastMeshSyncMs = nowMs;
      pendingImmediateSync = false;
      broadcastMeshTimeSync();
    } else if (pendingImmediateSync && (int32_t)(nowMs - pendingSyncAtMs) >= 0) {
      pendingImmediateSync = false;
      lastMeshSyncMs = nowMs;
      broadcastMeshTimeSync();
    }
  }

  // Periodic Mesh Time Synchronization broadcast (every 10 minutes)
  if (nowMs - lastMeshSyncMs >= 600000UL) {
    lastMeshSyncMs = nowMs;
    if (isTimeSynced()) {
      initialSyncSent = true;
      broadcastMeshTimeSync();
    }
  }
}

bool GwScheduleManager::saveSchedules() {
#if defined(ARDUINO)
  if (!prefs.begin("mscb_sched", false)) return false;
  prefs.putUChar("rule_cnt", ruleCount);
  if (ruleCount > 0) {
    prefs.putBytes("rules", rules, ruleCount * sizeof(FeederScheduleRule));
  } else {
    prefs.remove("rules");
  }
  prefs.end();
#endif
  return true;
}

bool GwScheduleManager::loadSchedules() {
#if defined(ARDUINO)
  if (!prefs.begin("mscb_sched", true)) return false;
  ruleCount = prefs.getUChar("rule_cnt", 0);
  if (ruleCount > GW_MAX_SCHEDULE_RULES) ruleCount = 0;
  if (ruleCount > 0) {
    prefs.getBytes("rules", rules, ruleCount * sizeof(FeederScheduleRule));
  }
  prefs.end();
#endif
  return true;
}
