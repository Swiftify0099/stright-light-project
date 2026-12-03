/**
 * @file GwHeartbeatMonitor.cpp
 * @brief MSCB Smart Pole Gateway - Heartbeat Tracking & Offline Alert Deduplication Implementation
 * @version 1.0.0
 */

#include "GwHeartbeatMonitor.h"
#include "GwNodeRegistry.h"
#include <string.h>
#include <stdio.h>

GwHeartbeatMonitor gwHeartbeat;

GwHeartbeatMonitor::GwHeartbeatMonitor() :
  heartbeatIntervalSec(30),
  offlineTimeoutSec(120),
  alertCooldownSec(300),
  lastCheckMs(0),
  lastEpochSec(0),
  bootEpochAtStart(0),
  lastSnapshotSavedEpoch(0),
  flashWriteCount(0),
  snapshotDirty(false),
  statusCount(0),
  alertQueueHead(0),
  alertQueueTail(0),
  alertQueueCount(0),
  alertsQueuedCount(0),
  alertsDeliveredCount(0),
  alertsPendingCount(0),
  alertsRetriedCount(0),
  alertsDroppedCount(0),
  alertsDeduplicatedCount(0)
{
  memset(statuses, 0, sizeof(statuses));
  memset(alertQueue, 0, sizeof(alertQueue));
  memset(alertFormattedBuffer, 0, sizeof(alertFormattedBuffer));
  memset(&persistedSnapshotShadow, 0, sizeof(persistedSnapshotShadow));
}

bool GwHeartbeatMonitor::begin() {
#if defined(ARDUINO)
  prefs.begin("mscb_hb", false);
  heartbeatIntervalSec = prefs.getUShort("hb_int", 30);
  offlineTimeoutSec    = prefs.getUShort("off_to", 120);
  // FIX H1: alertCooldownSec was never persisted, so it always reset to 300s
  // after a reboot regardless of admin configuration. Now persisted alongside
  // the other timing parameters.
  alertCooldownSec     = prefs.getUShort("alt_cd", 300);
  prefs.end();
#endif
  lastCheckMs = millis();
  bootEpochAtStart = 0;
  loadHealthSnapshot();
  return true;
}

uint32_t GwHeartbeatMonitor::calculateSnapshotCrc(const PersistedHeartbeatSnapshot &snap) const {
  const uint8_t *raw = reinterpret_cast<const uint8_t*>(&snap);
  size_t len = sizeof(PersistedHeartbeatSnapshot) - sizeof(uint32_t);
  uint32_t crc = 0xFFFFFFFFUL;
  for (size_t i = 0; i < len; i++) {
    crc ^= raw[i];
    for (uint8_t j = 0; j < 8; j++) {
      crc = (crc >> 1) ^ (0xEDB88320UL & (uint32_t)(-(int32_t)(crc & 1U)));
    }
  }
  return ~crc;
}

void GwHeartbeatMonitor::saveHealthSnapshot(uint32_t nowEpoch) {
  PersistedHeartbeatSnapshot snap;
  memset(&snap, 0, sizeof(snap));
  snap.magic = MSCB_HB_SNAPSHOT_MAGIC;
  snap.version = MSCB_HB_SNAPSHOT_VER;
  uint32_t ts = (nowEpoch != 0) ? nowEpoch : lastEpochSec;
  snap.savedAtEpoch = ts;

  uint8_t cnt = 0;
  for (uint8_t i = 0; i < statusCount && cnt < GW_MAX_MANAGED_POLES; i++) {
    const RegisteredPole *reg = gwRegistry.findPoleById(statuses[i].poleId);
    if (reg && reg->status != POLE_STATUS_ACTIVE) {
      continue;
    }
    PersistedPoleHealthEntry &dst = snap.entries[cnt++];
    dst.poleId = statuses[i].poleId;
    dst.currentState = (uint8_t)statuses[i].currentState;
    dst.reportedState = (uint8_t)statuses[i].reportedState;
    dst.unreachableViaParent = statuses[i].unreachableViaParent ? 1 : 0;
    dst.hasReceivedHeartbeat = statuses[i].hasReceivedHeartbeat ? 1 : 0;
    dst.missedCount = statuses[i].missedCount;
    dst.lastSeenEpoch = statuses[i].lastSeenEpoch;
    dst.stateChangeTimestamp = statuses[i].stateChangeTimestamp;
    dst.lastAlertEpoch = statuses[i].lastAlertEpoch;
  }
  snap.entryCount = cnt;
  snap.crc32 = calculateSnapshotCrc(snap);

  persistedSnapshotShadow = snap;
  flashWriteCount++;
  snapshotDirty = false;
  if (ts > lastSnapshotSavedEpoch) {
    lastSnapshotSavedEpoch = ts;
  }
#if defined(ARDUINO)
  prefs.begin("mscb_hb", false);
  prefs.putBytes("hb_snap", &snap, sizeof(snap));
  prefs.end();
#endif
}

void GwHeartbeatMonitor::loadHealthSnapshot() {
  PersistedHeartbeatSnapshot snap;
  memset(&snap, 0, sizeof(snap));
  bool loaded = false;

#if defined(ARDUINO)
  prefs.begin("mscb_hb", true);
  if (prefs.getBytesLength("hb_snap") == sizeof(PersistedHeartbeatSnapshot)) {
    loaded = (prefs.getBytes("hb_snap", &snap, sizeof(snap)) == sizeof(snap));
  }
  prefs.end();
#else
  snap = persistedSnapshotShadow;
  loaded = (snap.magic == MSCB_HB_SNAPSHOT_MAGIC);
#endif

  if (!loaded ||
      snap.magic != MSCB_HB_SNAPSHOT_MAGIC ||
      snap.version != MSCB_HB_SNAPSHOT_VER ||
      snap.entryCount > GW_MAX_MANAGED_POLES ||
      snap.crc32 != calculateSnapshotCrc(snap)) {
    return;
  }

  memset(statuses, 0, sizeof(statuses));
  statusCount = 0;
  uint32_t bootNowMs = millis();

  for (uint8_t i = 0; i < snap.entryCount && statusCount < GW_MAX_MANAGED_POLES; i++) {
    const PersistedPoleHealthEntry &src = snap.entries[i];
    if (src.poleId < 0x0002 || src.poleId >= MSCB_EPHEMERAL_JOIN_MIN) continue;
    const RegisteredPole *reg = gwRegistry.findPoleById(src.poleId);
    if (reg && reg->status != POLE_STATUS_ACTIVE) {
      // Exclude non-active / PENDING_ACK registrations cleanly
      continue;
    }

    PoleHeartbeatStatus &dst = statuses[statusCount++];
    memset(&dst, 0, sizeof(dst));
    dst.poleId = src.poleId;
    dst.currentState = (src.currentState <= POLE_STATE_UNKNOWN)
                           ? (PoleHealthStateMonitor)src.currentState
                           : POLE_STATE_ONLINE;
    dst.reportedState = (src.reportedState <= POLE_STATE_UNKNOWN)
                            ? (PoleHealthStateMonitor)src.reportedState
                            : dst.currentState;
    dst.unreachableViaParent = (src.unreachableViaParent != 0) ||
                               (dst.currentState == POLE_STATE_UNREACHABLE_VIA_PARENT);
    dst.hasReceivedHeartbeat = (src.hasReceivedHeartbeat != 0);
    dst.missedCount = src.missedCount;
    dst.lastAlertEpoch = src.lastAlertEpoch;
    dst.stateChangeTimestamp = src.stateChangeTimestamp;

    bool wasDown = (dst.currentState == POLE_STATE_OFFLINE ||
                    dst.currentState == POLE_STATE_UNREACHABLE_VIA_PARENT);
    if (src.lastSeenEpoch >= 1700000000UL) {
      dst.lastSeenEpoch = src.lastSeenEpoch;
    } else {
      // Pre-reboot uptime clock domain cannot be compared directly to post-reboot millis()/1000
      dst.lastSeenEpoch = (uint32_t)(bootNowMs / 1000UL);
      if (dst.stateChangeTimestamp < 1700000000UL) {
        dst.stateChangeTimestamp = (uint32_t)(bootNowMs / 1000UL);
      }
      if (dst.lastAlertEpoch < 1700000000UL && !wasDown) {
        dst.lastAlertEpoch = 0;
      }
    }

    if (!wasDown) {
      // Avoid spurious post-boot OFFLINE burst before poles send their post-reboot ping
      dst.rebootGraceUntilMs = bootNowMs + (uint32_t)heartbeatIntervalSec * 1000UL;
      if (dst.currentState == POLE_STATE_RECOVERING) {
        dst.recoveringConfirmCount = 1;
      }
    }
  }
  snapshotDirty = false;
}

void GwHeartbeatMonitor::simulateRebootForTest() {
  memset(statuses, 0, sizeof(statuses));
  memset(alertQueue, 0, sizeof(alertQueue));
  statusCount = 0;
  alertQueueHead = 0;
  alertQueueTail = 0;
  alertQueueCount = 0;
  alertsPendingCount = 0;
  lastEpochSec = 0;
  bootEpochAtStart = 0;
  snapshotDirty = false;
  lastCheckMs = 0;
}

void GwHeartbeatMonitor::resetForTest() {
  simulateRebootForTest();
  memset(&persistedSnapshotShadow, 0, sizeof(persistedSnapshotShadow));
  alertsQueuedCount = 0;
  alertsDeliveredCount = 0;
  alertsRetriedCount = 0;
  alertsDroppedCount = 0;
  alertsDeduplicatedCount = 0;
  flashWriteCount = 0;
  lastSnapshotSavedEpoch = 0;
}

void GwHeartbeatMonitor::setHeartbeatIntervalSec(uint16_t intervalSec) {
  if (intervalSec < 5) intervalSec = 5;
  if (intervalSec > 3600) intervalSec = 3600;
  heartbeatIntervalSec = intervalSec;
#if defined(ARDUINO)
  prefs.begin("mscb_hb", false);
  prefs.putUShort("hb_int", heartbeatIntervalSec);
  prefs.end();
#endif
}

void GwHeartbeatMonitor::setOfflineTimeoutSec(uint16_t timeoutSec) {
  if (timeoutSec < 15) timeoutSec = 15;
  if (timeoutSec > 7200) timeoutSec = 7200;
  offlineTimeoutSec = timeoutSec;
#if defined(ARDUINO)
  prefs.begin("mscb_hb", false);
  prefs.putUShort("off_to", offlineTimeoutSec);
  prefs.end();
#endif
}

void GwHeartbeatMonitor::setAlertCooldownSec(uint16_t cooldownSec) {
  if (cooldownSec < 30)   cooldownSec = 30;
  if (cooldownSec > 3600) cooldownSec = 3600;
  alertCooldownSec = cooldownSec;
#if defined(ARDUINO)
  // FIX H1: Persist so alert cooldown survives a gateway reboot.
  prefs.begin("mscb_hb", false);
  prefs.putUShort("alt_cd", alertCooldownSec);
  prefs.end();
#endif
}

int GwHeartbeatMonitor::findIndex(uint16_t poleId) const {
  for (uint8_t i = 0; i < statusCount; i++) {
    if (statuses[i].poleId == poleId) {
      return (int)i;
    }
  }
  return -1;
}

void GwHeartbeatMonitor::setPendingAlert(uint8_t idx, PoleHealthStateMonitor pendingState,
                                           uint16_t parentId, uint32_t durationSec,
                                           const char* reason) {
  if (idx >= statusCount) return;
  if (!statuses[idx].hasPendingAlert) {
    alertsPendingCount++;
  }
  statuses[idx].hasPendingAlert = true;
  statuses[idx].pendingState = pendingState;
  statuses[idx].pendingParentId = parentId;
  statuses[idx].pendingDurationSec = durationSec;
  strncpy(statuses[idx].pendingReason, (reason != NULL) ? reason : "STATUS_CHANGE",
          sizeof(statuses[idx].pendingReason) - 1);
  statuses[idx].pendingReason[sizeof(statuses[idx].pendingReason) - 1] = '\0';
}

bool GwHeartbeatMonitor::hasHealthyAlternateRoute(const RegisteredPole* pole) const {
  if (!pole) return false;
  uint16_t pid = pole->poleId;
  uint16_t pri = pole->primaryParent;
  uint16_t bkp = pole->backupParent;
  if (bkp != 0 && bkp != pid && bkp != pri) {
    if (bkp == MSCB_GATEWAY_NODE_ID) return true;
    const RegisteredPole* bp = gwRegistry.findActivePoleById(bkp);
    if (bp && bp->status == POLE_STATUS_ACTIVE) {
      PoleHealthStateMonitor bst = getPoleState(bkp);
      if (bst == POLE_STATE_ONLINE || bst == POLE_STATE_RECOVERING) {
        return true;
      }
    }
  }
  return false;
}

static inline bool hbEpochsInSameDomain(uint32_t a, uint32_t b) {
  return (a == 0) || (b == 0) || ((a >= 1700000000UL) == (b >= 1700000000UL));
}

bool GwHeartbeatMonitor::recordOrUpdateTransitionAlert(uint8_t idx, uint16_t poleId,
                                                       PoleHealthStateMonitor targetState,
                                                       uint32_t durationSec, uint16_t parentId,
                                                       const char* reason, uint32_t nowEpoch) {
  if (idx >= statusCount) return false;
  bool reportedUpdated = false;
  bool cooldownOk = (statuses[idx].lastAlertEpoch == 0) ||
                    !hbEpochsInSameDomain(statuses[idx].lastAlertEpoch, nowEpoch) ||
                    (nowEpoch >= statuses[idx].lastAlertEpoch + alertCooldownSec);

  if (statuses[idx].reportedState != targetState && cooldownOk) {
    bool queued = queueAlert(poleId, targetState, durationSec, parentId, reason, nowEpoch);
    if (queued) {
      statuses[idx].reportedState = targetState;
      statuses[idx].lastAlertEpoch = nowEpoch;
      if (statuses[idx].hasPendingAlert) {
        statuses[idx].hasPendingAlert = false;
        if (alertsPendingCount > 0) alertsPendingCount--;
      }
      reportedUpdated = true;
    } else {
      setPendingAlert(idx, targetState, parentId, durationSec, reason);
    }
  } else if (statuses[idx].reportedState != targetState) {
    alertsDeduplicatedCount++;
    setPendingAlert(idx, targetState, parentId, durationSec, reason);
  }
  return reportedUpdated;
}

void GwHeartbeatMonitor::onHeartbeatReceived(uint16_t poleId, uint32_t nowEpoch) {
  if (nowEpoch > lastEpochSec) lastEpochSec = nowEpoch;

  const RegisteredPole* reg = gwRegistry.findPoleById(poleId);
  if (reg && (reg->status == POLE_STATUS_REVOKED || reg->status == POLE_STATUS_REJECTED ||
              reg->status == POLE_STATUS_EMPTY)) {
    return;
  }

  bool needSaveSnapshot = false;
  int idx = findIndex(poleId);
  if (idx < 0) {
    if (statusCount < GW_MAX_MANAGED_POLES) {
      idx = statusCount++;
      memset(&statuses[idx], 0, sizeof(PoleHeartbeatStatus));
      statuses[idx].poleId = poleId;
      statuses[idx].currentState = POLE_STATE_ONLINE;
      statuses[idx].reportedState = POLE_STATE_ONLINE;
      statuses[idx].stateChangeTimestamp = nowEpoch;
      needSaveSnapshot = true; // Persist initial active tracking baseline once
    } else {
      return;
    }
  }

  statuses[idx].lastSeenEpoch = nowEpoch;
  statuses[idx].missedCount = 0;
  statuses[idx].hasReceivedHeartbeat = true;
  statuses[idx].reassessmentNeeded = false;
  statuses[idx].parentFailureEpoch = 0;
  statuses[idx].unreachableViaParent = false;
  statuses[idx].rebootGraceUntilMs = 0;
  statuses[idx].alternateRouteAvailable = hasHealthyAlternateRoute(reg);

  PoleHealthStateMonitor prev = statuses[idx].currentState;
  if (prev == POLE_STATE_OFFLINE || prev == POLE_STATE_UNREACHABLE_VIA_PARENT) {
    // First valid packet/heartbeat after outage: OFFLINE -> RECOVERING (not immediately ONLINE!)
    statuses[idx].currentState = POLE_STATE_RECOVERING;
    statuses[idx].recoveringConfirmCount = 1;
    uint32_t outageDuration = (nowEpoch >= statuses[idx].stateChangeTimestamp)
                                  ? (nowEpoch - statuses[idx].stateChangeTimestamp)
                                  : 0;
    statuses[idx].stateChangeTimestamp = nowEpoch;
    bool queued = queueAlert(poleId, POLE_STATE_RECOVERING, outageDuration, 0, "RESTORED_ONLINE", nowEpoch);
    if (queued) {
      statuses[idx].reportedState = POLE_STATE_RECOVERING;
      statuses[idx].lastAlertEpoch = nowEpoch;
      if (statuses[idx].hasPendingAlert) {
        statuses[idx].hasPendingAlert = false;
        if (alertsPendingCount > 0) alertsPendingCount--;
      }
    } else {
      setPendingAlert((uint8_t)idx, POLE_STATE_RECOVERING, 0, outageDuration, "RESTORED_ONLINE");
    }
    needSaveSnapshot = true;
  } else if (prev == POLE_STATE_RECOVERING) {
    // Subsequent heartbeat confirms link stability: RECOVERING -> ONLINE
    if (statuses[idx].recoveringConfirmCount < 255) {
      statuses[idx].recoveringConfirmCount++;
    }
    if (statuses[idx].recoveringConfirmCount >= 2) {
      statuses[idx].currentState = POLE_STATE_ONLINE;
      statuses[idx].recoveringConfirmCount = 0;
      statuses[idx].stateChangeTimestamp = nowEpoch;
      if (!statuses[idx].hasPendingAlert) {
        statuses[idx].reportedState = POLE_STATE_ONLINE;
      }
      needSaveSnapshot = true;
    }
  } else if (prev != POLE_STATE_ONLINE) {
    // SUSPECTED -> ONLINE
    statuses[idx].currentState = POLE_STATE_ONLINE;
    statuses[idx].recoveringConfirmCount = 0;
    if (!statuses[idx].hasPendingAlert) {
      statuses[idx].reportedState = POLE_STATE_ONLINE;
    }
    snapshotDirty = true;
  }

  // Never write flash on routine healthy ONLINE -> ONLINE heartbeats!
  if (needSaveSnapshot) {
    saveHealthSnapshot(nowEpoch);
  }
}

void GwHeartbeatMonitor::drainPendingAlerts(uint32_t nowEpoch) {
  if (nowEpoch > lastEpochSec) lastEpochSec = nowEpoch;
  uint32_t evalEpoch = (nowEpoch != 0) ? nowEpoch : lastEpochSec;
  bool drainedAny = false;
  for (uint8_t i = 0; i < statusCount; i++) {
    if (statuses[i].hasPendingAlert) {
      if (alertQueueCount >= GW_ALERT_QUEUE_CAPACITY) break;
      bool cooldownOk = (statuses[i].lastAlertEpoch == 0) ||
                        !hbEpochsInSameDomain(statuses[i].lastAlertEpoch, evalEpoch) ||
                        (evalEpoch >= statuses[i].lastAlertEpoch + alertCooldownSec);
      if (cooldownOk) {
        if (queueAlert(statuses[i].poleId, statuses[i].pendingState,
                       statuses[i].pendingDurationSec, statuses[i].pendingParentId,
                       statuses[i].pendingReason, evalEpoch)) {
          statuses[i].reportedState = statuses[i].pendingState;
          statuses[i].lastAlertEpoch = evalEpoch;
          statuses[i].hasPendingAlert = false;
          if (alertsPendingCount > 0) alertsPendingCount--;
          alertsRetriedCount++;
          drainedAny = true;
        }
      }
    }
  }
  if (drainedAny) {
    saveHealthSnapshot(evalEpoch);
  }
}

void GwHeartbeatMonitor::checkHealth(uint32_t nowEpoch) {
  if (nowEpoch > lastEpochSec) lastEpochSec = nowEpoch;
  if (bootEpochAtStart == 0 && nowEpoch > 0) {
    bootEpochAtStart = nowEpoch;
  }

  // Drain any previously full-queue pending alerts first
  drainPendingAlerts(nowEpoch);

  uint32_t nowMs = millis();
  uint32_t upNowSec = (uint32_t)(nowMs / 1000UL);
  bool significantTransition = false;

  // Prune any entries belonging to poles that are no longer active (e.g. PENDING_ACK / REVOKED)
  for (uint8_t s = 0; s < statusCount; ) {
    const RegisteredPole* existingPole = gwRegistry.findPoleById(statuses[s].poleId);
    if (existingPole && existingPole->status != POLE_STATUS_ACTIVE &&
        !statuses[s].hasReceivedHeartbeat) {
      if (statuses[s].hasPendingAlert && alertsPendingCount > 0) {
        alertsPendingCount--;
      }
      for (uint8_t j = s; j + 1 < statusCount; j++) {
        statuses[j] = statuses[j + 1];
      }
      statusCount--;
      memset(&statuses[statusCount], 0, sizeof(PoleHeartbeatStatus));
      significantTransition = true;
    } else {
      s++;
    }
  }

  uint8_t totalActive = gwRegistry.getActiveCount();
  uint32_t suspectThreshold = heartbeatIntervalSec + ((heartbeatIntervalSec >= 10) ? 5U : 2U);
  if (suspectThreshold >= offlineTimeoutSec) {
    suspectThreshold = heartbeatIntervalSec;
  }

  // Pass 1: Normalize epochs, register active entries, compute independent timers
  // and progress ONLINE / RECOVERING -> SUSPECTED -> OFFLINE baseline.
  uint32_t poleElapsed[GW_MAX_MANAGED_POLES];
  int16_t  poleStatusIdx[GW_MAX_MANAGED_POLES];
  bool     poleGraceActive[GW_MAX_MANAGED_POLES];
  memset(poleElapsed, 0, sizeof(poleElapsed));
  memset(poleGraceActive, 0, sizeof(poleGraceActive));
  for (uint8_t i = 0; i < GW_MAX_MANAGED_POLES; i++) poleStatusIdx[i] = -1;

  for (uint8_t i = 0; i < totalActive && i < GW_MAX_MANAGED_POLES; i++) {
    const RegisteredPole* pole = gwRegistry.getPoleByIndex(i);
    if (!pole || pole->status == POLE_STATUS_REVOKED ||
        pole->status == POLE_STATUS_REJECTED || pole->status == POLE_STATUS_EMPTY) {
      continue;
    }

    uint16_t pid = pole->poleId;
    int existingIdx = findIndex(pid);
    bool hadHeartbeat = (existingIdx >= 0 && statuses[existingIdx].hasReceivedHeartbeat);
    // Issue D: Exclude unconfirmed POLE_STATUS_PENDING_ACK nodes that have never sent a heartbeat
    if (pole->status != POLE_STATUS_ACTIVE && !hadHeartbeat) {
      continue;
    }

    uint32_t resolvedLastSeen = pole->lastSeenTimestamp;
    if (nowEpoch >= 1700000000UL && resolvedLastSeen < 1700000000UL) {
      uint32_t ageSec = (upNowSec >= resolvedLastSeen) ? (upNowSec - resolvedLastSeen) : 0;
      resolvedLastSeen = (nowEpoch > ageSec) ? (nowEpoch - ageSec) : nowEpoch;
    }

    int idx = existingIdx;
    if (idx < 0) {
      if (statusCount < GW_MAX_MANAGED_POLES) {
        idx = statusCount++;
        memset(&statuses[idx], 0, sizeof(PoleHeartbeatStatus));
        statuses[idx].poleId = pid;
        statuses[idx].lastSeenEpoch = (resolvedLastSeen != 0) ? resolvedLastSeen : nowEpoch;
        statuses[idx].currentState = POLE_STATE_ONLINE;
        statuses[idx].reportedState = POLE_STATE_ONLINE;
        statuses[idx].stateChangeTimestamp = nowEpoch;
        statuses[idx].hasReceivedHeartbeat = true;
        snapshotDirty = true;
      } else {
        continue;
      }
    }

    statuses[idx].hasReceivedHeartbeat = true;

    if (nowEpoch >= 1700000000UL && statuses[idx].lastSeenEpoch < 1700000000UL) {
      uint32_t ageSec = (upNowSec >= statuses[idx].lastSeenEpoch)
                            ? (upNowSec - statuses[idx].lastSeenEpoch)
                            : 0;
      statuses[idx].lastSeenEpoch = (nowEpoch > ageSec) ? (nowEpoch - ageSec) : nowEpoch;
      if (statuses[idx].stateChangeTimestamp < 1700000000UL) {
        uint32_t scAge = (upNowSec >= statuses[idx].stateChangeTimestamp)
                             ? (upNowSec - statuses[idx].stateChangeTimestamp)
                             : 0;
        statuses[idx].stateChangeTimestamp = (nowEpoch > scAge) ? (nowEpoch - scAge) : nowEpoch;
      }
      if (statuses[idx].lastAlertEpoch > 0 && statuses[idx].lastAlertEpoch < 1700000000UL) {
        uint32_t alAge = (upNowSec >= statuses[idx].lastAlertEpoch)
                             ? (upNowSec - statuses[idx].lastAlertEpoch)
                             : 0;
        statuses[idx].lastAlertEpoch = (nowEpoch > alAge) ? (nowEpoch - alAge) : nowEpoch;
      }
    }

    uint32_t elapsedSec = (nowEpoch >= statuses[idx].lastSeenEpoch) ? (nowEpoch - statuses[idx].lastSeenEpoch) : 0;
    statuses[idx].missedCount = (heartbeatIntervalSec > 0) ? (uint16_t)(elapsedSec / heartbeatIntervalSec) : 0;

    bool graceBlocked = false;
    if (statuses[idx].rebootGraceUntilMs != 0) {
      bool epochGraceExpired = (bootEpochAtStart != 0 && nowEpoch >= bootEpochAtStart + heartbeatIntervalSec);
      if (nowMs < statuses[idx].rebootGraceUntilMs && !epochGraceExpired) {
        graceBlocked = true;
      } else {
        statuses[idx].rebootGraceUntilMs = 0;
      }
    }

    poleElapsed[i] = elapsedSec;
    poleStatusIdx[i] = (int16_t)idx;
    poleGraceActive[i] = graceBlocked;

    // Update intermediate SUSPECTED state & direct-root OFFLINE states before Pass 2
    uint16_t parentId = pole->primaryParent;
    bool hasSubGwParent = (parentId != 0 && parentId != MSCB_GATEWAY_NODE_ID && parentId != pid);

    if (elapsedSec >= offlineTimeoutSec && !graceBlocked) {
      if (!hasSubGwParent) {
        if (statuses[idx].currentState != POLE_STATE_OFFLINE) {
          statuses[idx].currentState = POLE_STATE_OFFLINE;
          statuses[idx].unreachableViaParent = false;
          statuses[idx].reassessmentNeeded = false;
          statuses[idx].recoveringConfirmCount = 0;
          statuses[idx].stateChangeTimestamp = nowEpoch;
          significantTransition = true;
        }
        if (recordOrUpdateTransitionAlert((uint8_t)idx, pid, POLE_STATE_OFFLINE, elapsedSec,
                                          parentId, "HEARTBEAT_TIMEOUT", nowEpoch)) {
          significantTransition = true;
        }
      }
    } else if (elapsedSec >= suspectThreshold || (graceBlocked && elapsedSec >= offlineTimeoutSec)) {
      if (statuses[idx].currentState == POLE_STATE_ONLINE ||
          statuses[idx].currentState == POLE_STATE_RECOVERING) {
        statuses[idx].currentState = POLE_STATE_SUSPECTED;
        statuses[idx].reassessmentNeeded = true;
        statuses[idx].stateChangeTimestamp = nowEpoch;
        snapshotDirty = true;
      }
    }
  }

  // Pass 2: Evaluate child nodes independently with full knowledge of parent states & alternate routes
  for (uint8_t i = 0; i < totalActive && i < GW_MAX_MANAGED_POLES; i++) {
    int idx = poleStatusIdx[i];
    if (idx < 0) continue;
    const RegisteredPole* pole = gwRegistry.getPoleByIndex(i);
    if (!pole || (pole->status != POLE_STATUS_ACTIVE && !statuses[idx].hasReceivedHeartbeat)) continue;

    uint16_t pid = pole->poleId;
    uint16_t parentId = pole->primaryParent;
    bool hasSubGwParent = (parentId != 0 && parentId != MSCB_GATEWAY_NODE_ID && parentId != pid);
    if (!hasSubGwParent) continue;

    uint32_t elapsedSec = poleElapsed[i];
    bool graceBlocked = poleGraceActive[i];
    PoleHealthStateMonitor parentState = getPoleState(parentId);
    bool parentDown = (parentState == POLE_STATE_OFFLINE || parentState == POLE_STATE_UNREACHABLE_VIA_PARENT);
    bool altRoute = hasHealthyAlternateRoute(pole);
    statuses[idx].alternateRouteAvailable = altRoute;

    if (parentDown) {
      if (statuses[idx].parentFailureEpoch == 0) {
        statuses[idx].parentFailureEpoch = nowEpoch;
      }

      if (elapsedSec < offlineTimeoutSec || graceBlocked) {
        // Parent unavailable while child still within its own timeout window:
        // trigger reassessment and SUSPECTED state, NEVER declare UNREACHABLE_VIA_PARENT or OFFLINE yet!
        statuses[idx].reassessmentNeeded = true;
        statuses[idx].unreachableViaParent = false;
        if (!altRoute && statuses[idx].currentState == POLE_STATE_ONLINE) {
          statuses[idx].currentState = POLE_STATE_SUSPECTED;
          statuses[idx].stateChangeTimestamp = nowEpoch;
          snapshotDirty = true;
        } else if (altRoute && elapsedSec >= suspectThreshold &&
                   statuses[idx].currentState == POLE_STATE_ONLINE) {
          statuses[idx].currentState = POLE_STATE_SUSPECTED;
          statuses[idx].stateChangeTimestamp = nowEpoch;
          snapshotDirty = true;
        }
      } else {
        // Child timeout ALSO elapsed while parent is down
        uint32_t sinceParentFail = (nowEpoch >= statuses[idx].parentFailureEpoch)
                                       ? (nowEpoch - statuses[idx].parentFailureEpoch)
                                       : 0;
        if (altRoute) {
          // Child has a healthy alternate route (e.g. ONLINE backup parent): give 1 heartbeat interval
          // reassessment via alternate path before classifying independent OFFLINE
          if (statuses[idx].currentState == POLE_STATE_ONLINE ||
              (sinceParentFail < heartbeatIntervalSec && statuses[idx].missedCount <= (offlineTimeoutSec / heartbeatIntervalSec))) {
            if (statuses[idx].currentState != POLE_STATE_SUSPECTED) {
              statuses[idx].currentState = POLE_STATE_SUSPECTED;
              statuses[idx].stateChangeTimestamp = nowEpoch;
            }
            statuses[idx].reassessmentNeeded = true;
            statuses[idx].unreachableViaParent = false;
            snapshotDirty = true;
          } else {
            // Even with healthy alternate route, child failed all checks -> confirmed independent OFFLINE
            statuses[idx].unreachableViaParent = false;
            statuses[idx].reassessmentNeeded = false;
            if (statuses[idx].currentState != POLE_STATE_OFFLINE) {
              statuses[idx].currentState = POLE_STATE_OFFLINE;
              statuses[idx].recoveringConfirmCount = 0;
              statuses[idx].stateChangeTimestamp = nowEpoch;
              significantTransition = true;
            }
            if (recordOrUpdateTransitionAlert((uint8_t)idx, pid, POLE_STATE_OFFLINE, elapsedSec,
                                              parentId, "HEARTBEAT_TIMEOUT", nowEpoch)) {
              significantTransition = true;
            }
          }
        } else {
          // No alternate route + parent down + child timed out -> parent-dependent UNREACHABLE_VIA_PARENT
          statuses[idx].unreachableViaParent = true;
          statuses[idx].reassessmentNeeded = true;
          char cascadeReasonBuf[48];
          snprintf(cascadeReasonBuf, sizeof(cascadeReasonBuf), "Parent 0x%04X Offline", parentId);
          if (statuses[idx].currentState != POLE_STATE_UNREACHABLE_VIA_PARENT) {
            statuses[idx].currentState = POLE_STATE_UNREACHABLE_VIA_PARENT;
            statuses[idx].recoveringConfirmCount = 0;
            statuses[idx].stateChangeTimestamp = nowEpoch;
            significantTransition = true;
          }
          if (recordOrUpdateTransitionAlert((uint8_t)idx, pid, POLE_STATE_UNREACHABLE_VIA_PARENT, elapsedSec,
                                            parentId, cascadeReasonBuf, nowEpoch)) {
            significantTransition = true;
          }
        }
      }
    } else {
      // Parent is reachable (ONLINE, SUSPECTED, or RECOVERING)
      statuses[idx].parentFailureEpoch = 0;
      statuses[idx].unreachableViaParent = false;

      if (statuses[idx].currentState == POLE_STATE_UNREACHABLE_VIA_PARENT) {
        // Parent came back online/recovering: move child to SUSPECTED for reassessment rather than staying blocked
        statuses[idx].currentState = POLE_STATE_SUSPECTED;
        statuses[idx].reassessmentNeeded = true;
        statuses[idx].lastSeenEpoch = (nowEpoch > heartbeatIntervalSec) ? (nowEpoch - heartbeatIntervalSec) : 0;
        statuses[idx].stateChangeTimestamp = nowEpoch;
        significantTransition = true;
      } else if (elapsedSec >= offlineTimeoutSec && !graceBlocked) {
        statuses[idx].reassessmentNeeded = false;
        if (statuses[idx].currentState != POLE_STATE_OFFLINE) {
          statuses[idx].currentState = POLE_STATE_OFFLINE;
          statuses[idx].recoveringConfirmCount = 0;
          statuses[idx].stateChangeTimestamp = nowEpoch;
          significantTransition = true;
        }
        if (recordOrUpdateTransitionAlert((uint8_t)idx, pid, POLE_STATE_OFFLINE, elapsedSec,
                                          parentId, "HEARTBEAT_TIMEOUT", nowEpoch)) {
          significantTransition = true;
        }
      }
    }
  }

  // Persist snapshot ONLY on significant state changes or coarse 5-minute sync (never every 5s check!)
  bool periodicSyncDue = snapshotDirty &&
                         (nowEpoch >= 1700000000UL) &&
                         (lastSnapshotSavedEpoch == 0 || nowEpoch >= lastSnapshotSavedEpoch + 300UL);
  if (significantTransition || periodicSyncDue) {
    saveHealthSnapshot(nowEpoch);
  }
}

bool GwHeartbeatMonitor::queueAlert(uint16_t poleId, PoleHealthStateMonitor newState,
                                    uint32_t durationSec, uint16_t parentId,
                                    const char* reason, uint32_t eventEpoch) {
  if (eventEpoch > lastEpochSec) lastEpochSec = eventEpoch;

  // Deduplicate identical unread (poleId, newState) already sitting in queue
  for (uint8_t offset = 0; offset < alertQueueCount; offset++) {
    uint8_t pos = (alertQueueTail + offset) % GW_ALERT_QUEUE_CAPACITY;
    if (alertQueue[pos].poleId == poleId && alertQueue[pos].newState == newState) {
      alertsDeduplicatedCount++;
      return true;
    }
  }

  if (alertQueueCount >= GW_ALERT_QUEUE_CAPACITY) {
    alertsDroppedCount++;
    return false; // Safe queue overflow: return false, caller must retain pending retry
  }

  GwAlertEvent &ev = alertQueue[alertQueueHead];
  ev.poleId = poleId;
  ev.newState = newState;
  ev.eventTimestampEpoch = (eventEpoch != 0) ? eventEpoch : (uint32_t)(millis() / 1000);
  ev.parentId = parentId;
  ev.durationSec = durationSec;
  strncpy(ev.reason, (reason != NULL) ? reason : "TIMEOUT", sizeof(ev.reason) - 1);
  ev.reason[sizeof(ev.reason) - 1] = '\0';

  alertQueueHead = (alertQueueHead + 1) % GW_ALERT_QUEUE_CAPACITY;
  alertQueueCount++;
  alertsQueuedCount++;
  return true;
}

void GwHeartbeatMonitor::recordChildOfflineFromParent(uint16_t childPoleId, uint16_t parentPoleId, uint32_t eventEpoch, const char* reason) {
  (void)reason;
  if (eventEpoch > lastEpochSec) lastEpochSec = eventEpoch;

  // Exclude non-active / unconfirmed registrations and suppress stale reports when child roamed
  RegisteredPole* regChild = gwRegistry.findPoleById(childPoleId);
  if (regChild && regChild->status != POLE_STATUS_ACTIVE) {
    return;
  }
  if (regChild && regChild->primaryParent != 0 && regChild->primaryParent != parentPoleId) {
    return;
  }

  int idx = findIndex(childPoleId);
  if (idx >= 0) {
    bool sameUnixSpace = (statuses[idx].lastSeenEpoch > 1700000000UL) && (eventEpoch > 1700000000UL);
    bool sameUptimeSpace = (statuses[idx].lastSeenEpoch > 0 && statuses[idx].lastSeenEpoch < 1700000000UL) &&
                           (eventEpoch > 0 && eventEpoch < 1700000000UL);
    if ((sameUnixSpace || sameUptimeSpace) && statuses[idx].lastSeenEpoch >= eventEpoch) {
      return;
    }
    // Never overwrite confirmed states down or re-spam; only transition ONLINE/RECOVERING -> SUSPECTED for reassessment
    if (statuses[idx].currentState == POLE_STATE_OFFLINE ||
        statuses[idx].currentState == POLE_STATE_UNREACHABLE_VIA_PARENT) {
      return;
    }
  } else {
    if (!regChild || statusCount >= GW_MAX_MANAGED_POLES) {
      return;
    }
    idx = statusCount++;
    memset(&statuses[idx], 0, sizeof(PoleHeartbeatStatus));
    statuses[idx].poleId = childPoleId;
    statuses[idx].lastSeenEpoch = (eventEpoch > heartbeatIntervalSec) ? (eventEpoch - heartbeatIntervalSec) : 0;
    statuses[idx].currentState = POLE_STATE_SUSPECTED;
    statuses[idx].reportedState = POLE_STATE_ONLINE;
    statuses[idx].stateChangeTimestamp = eventEpoch;
    statuses[idx].hasReceivedHeartbeat = true;
  }

  // Issue A: A Sub-Gateway reporting child offline does NOT prove physical child offline!
  // Enter SUSPECTED and flag direct reassessment + alternate route check instead of forcing OFFLINE.
  statuses[idx].currentState = POLE_STATE_SUSPECTED;
  statuses[idx].reassessmentNeeded = true;
  statuses[idx].alternateRouteAvailable = hasHealthyAlternateRoute(regChild);
  if (statuses[idx].missedCount == 0) {
    statuses[idx].missedCount = 1;
  }
  statuses[idx].stateChangeTimestamp = eventEpoch;
  snapshotDirty = true;
}

void GwHeartbeatMonitor::recordChildRecoveredFromParent(uint16_t childPoleId, uint16_t parentPoleId, uint32_t eventEpoch) {
  if (eventEpoch > lastEpochSec) lastEpochSec = eventEpoch;

  RegisteredPole* regChild = gwRegistry.findPoleById(childPoleId);
  if (regChild && regChild->status != POLE_STATUS_ACTIVE) {
    return;
  }
  if (regChild && regChild->primaryParent != 0 && regChild->primaryParent != parentPoleId) {
    return;
  }

  int idx = findIndex(childPoleId);
  if (idx < 0) return;

  statuses[idx].unreachableViaParent = false;
  statuses[idx].parentFailureEpoch = 0;

  if (statuses[idx].currentState == POLE_STATE_OFFLINE ||
      statuses[idx].currentState == POLE_STATE_UNREACHABLE_VIA_PARENT) {
    statuses[idx].currentState = POLE_STATE_RECOVERING;
    statuses[idx].recoveringConfirmCount = 1;
    statuses[idx].reassessmentNeeded = true;
    statuses[idx].lastSeenEpoch = eventEpoch;
    statuses[idx].stateChangeTimestamp = eventEpoch;
    recordOrUpdateTransitionAlert((uint8_t)idx, childPoleId, POLE_STATE_RECOVERING,
                                  0, parentPoleId, "CHILD_RESTORED_VIA_PARENT", eventEpoch);
    saveHealthSnapshot(eventEpoch);
  } else if (statuses[idx].currentState == POLE_STATE_SUSPECTED) {
    statuses[idx].currentState = POLE_STATE_RECOVERING;
    statuses[idx].recoveringConfirmCount = 1;
    statuses[idx].reassessmentNeeded = false;
    statuses[idx].lastSeenEpoch = eventEpoch;
    statuses[idx].stateChangeTimestamp = eventEpoch;
    snapshotDirty = true;
  }
}

uint8_t GwHeartbeatMonitor::getPendingPolesCount() const {
  uint8_t count = 0;
  for (uint8_t i = 0; i < statusCount; i++) {
    if (statuses[i].hasPendingAlert) count++;
  }
  return count;
}

bool GwHeartbeatMonitor::peekNextAlert(GwAlertEvent &outEvent) const {
  return peekAlertAt(0, outEvent);
}

bool GwHeartbeatMonitor::peekAlertAt(uint8_t offset, GwAlertEvent &outEvent) const {
  if (offset >= alertQueueCount) return false;
  uint8_t pos = (alertQueueTail + offset) % GW_ALERT_QUEUE_CAPACITY;
  outEvent = alertQueue[pos];
  return true;
}

bool GwHeartbeatMonitor::formatAlertEvent(const GwAlertEvent &ev, char* outBuf, size_t outBufLen) const {
  if (!outBuf || outBufLen == 0) return false;
  RegisteredPole* pole = gwRegistry.findPoleById(ev.poleId);
  const char* poleName = (pole && strlen(pole->displayName) > 0) ? pole->displayName : ((pole && strlen(pole->stringId) > 0) ? pole->stringId : "UNKNOWN");
  const char* loc = (pole && strlen(pole->location) > 0) ? pole->location : "UNKNOWN";
  const char* area = (pole && strlen(pole->area) > 0) ? pole->area : "UNKNOWN";

  if (ev.newState == POLE_STATE_OFFLINE) {
    snprintf(outBuf, outBufLen,
             "🚨 [ALERT: OFFLINE] %s (ID 0x%04X)\n"
             "• Location: %s (%s)\n"
             "• State: OFFLINE\n"
             "• Outage Duration: %lu s (Timeout: %u s)\n"
             "• Reason: %s\n"
             "• Timestamp: %lu",
             poleName, ev.poleId, loc, area,
             (unsigned long)ev.durationSec, offlineTimeoutSec,
             ev.reason, (unsigned long)ev.eventTimestampEpoch);
  } else if (ev.newState == POLE_STATE_UNREACHABLE_VIA_PARENT) {
    snprintf(outBuf, outBufLen,
             "⚠️ [CASCADE ISSUE: UNREACHABLE] %s (ID 0x%04X)\n"
             "• Location: %s (%s)\n"
             "• Parent ID: 0x%04X\n"
             "• State: UNREACHABLE_VIA_PARENT\n"
             "• Duration: %lu s\n"
             "• Reason: Parent node unreachable / cascade\n"
             "• Timestamp: %lu",
             poleName, ev.poleId, loc, area, ev.parentId,
             (unsigned long)ev.durationSec, (unsigned long)ev.eventTimestampEpoch);
  } else if (ev.newState == POLE_STATE_RECOVERING) {
    snprintf(outBuf, outBufLen,
             "🔄 [RECOVERING] %s (ID 0x%04X)\n"
             "• Location: %s (%s)\n"
             "• State: RECOVERING\n"
             "• Outage Duration: %lu s\n"
             "• Timestamp: %lu",
             poleName, ev.poleId, loc, area,
             (unsigned long)ev.durationSec, (unsigned long)ev.eventTimestampEpoch);
  } else {
    snprintf(outBuf, outBufLen,
             "ℹ️ [STATUS UPDATE] %s (ID 0x%04X) state: %s",
             poleName, ev.poleId, poleHealthStateToString(ev.newState));
  }
  return true;
}

const char* GwHeartbeatMonitor::getNextAlertText() {
  if (alertQueueCount == 0) return "";
  formatAlertEvent(alertQueue[alertQueueTail], alertFormattedBuffer, sizeof(alertFormattedBuffer));
  return alertFormattedBuffer;
}

bool GwHeartbeatMonitor::popNextAlert(GwAlertEvent &outEvent) {
  if (alertQueueCount == 0) return false;
  outEvent = alertQueue[alertQueueTail];
  alertQueueTail = (alertQueueTail + 1) % GW_ALERT_QUEUE_CAPACITY;
  alertQueueCount--;

  // Drain pending alerts using consistent simulation/wall epoch
  uint32_t drainEpoch = (lastEpochSec != 0) ? lastEpochSec : (uint32_t)(millis() / 1000);
  drainPendingAlerts(drainEpoch);
  return true;
}

bool GwHeartbeatMonitor::confirmAlertsDelivered(uint8_t count, uint32_t nowEpoch) {
  if (count == 0 || alertQueueCount == 0) return false;
  uint8_t actual = (count <= alertQueueCount) ? count : alertQueueCount;
  for (uint8_t i = 0; i < actual; i++) {
    alertQueueTail = (alertQueueTail + 1) % GW_ALERT_QUEUE_CAPACITY;
    alertQueueCount--;
    alertsDeliveredCount++;
  }
  uint32_t drainEpoch = (nowEpoch != 0) ? nowEpoch : ((lastEpochSec != 0) ? lastEpochSec : (uint32_t)(millis() / 1000));
  drainPendingAlerts(drainEpoch);
  return true;
}

void GwHeartbeatMonitor::clearPendingAlert() {
  if (alertQueueCount > 0) {
    alertQueueTail = (alertQueueTail + 1) % GW_ALERT_QUEUE_CAPACITY;
    alertQueueCount--;
    uint32_t drainEpoch = (lastEpochSec != 0) ? lastEpochSec : (uint32_t)(millis() / 1000);
    drainPendingAlerts(drainEpoch);
  }
}

PoleHealthStateMonitor GwHeartbeatMonitor::getPoleState(uint16_t poleId) const {
  int idx = findIndex(poleId);
  if (idx < 0) return POLE_STATE_UNKNOWN;
  const RegisteredPole* reg = gwRegistry.findPoleById(poleId);
  if (reg && reg->status != POLE_STATUS_ACTIVE && !statuses[idx].hasReceivedHeartbeat) {
    return POLE_STATE_UNKNOWN;
  }
  return statuses[idx].currentState;
}

bool GwHeartbeatMonitor::isPoleUnreachableViaParent(uint16_t poleId) const {
  int idx = findIndex(poleId);
  if (idx < 0) return false;
  return (statuses[idx].currentState == POLE_STATE_UNREACHABLE_VIA_PARENT ||
          statuses[idx].unreachableViaParent);
}

bool GwHeartbeatMonitor::hasAlternateRouteAvailable(uint16_t poleId) const {
  int idx = findIndex(poleId);
  if (idx < 0) return false;
  return statuses[idx].alternateRouteAvailable;
}

bool GwHeartbeatMonitor::isReassessmentNeeded(uint16_t poleId) const {
  int idx = findIndex(poleId);
  if (idx < 0) return false;
  return statuses[idx].reassessmentNeeded;
}

void GwHeartbeatMonitor::clearReassessmentNeeded(uint16_t poleId) {
  int idx = findIndex(poleId);
  if (idx >= 0) {
    statuses[idx].reassessmentNeeded = false;
  }
}

uint16_t GwHeartbeatMonitor::getMissedCount(uint16_t poleId) const {
  int idx = findIndex(poleId);
  if (idx < 0) return 0;
  return statuses[idx].missedCount;
}

uint32_t GwHeartbeatMonitor::getLastSeen(uint16_t poleId) const {
  int idx = findIndex(poleId);
  if (idx < 0) return 0;
  return statuses[idx].lastSeenEpoch;
}

void GwHeartbeatMonitor::removePole(uint16_t poleId) {
  bool removed = false;
  int idx = findIndex(poleId);
  if (idx >= 0) {
    removed = true;
    if (statuses[idx].hasPendingAlert && alertsPendingCount > 0) {
      alertsPendingCount--;
    }
    for (uint8_t i = (uint8_t)idx; i + 1 < statusCount; i++) {
      statuses[i] = statuses[i + 1];
    }
    statusCount--;
    memset(&statuses[statusCount], 0, sizeof(PoleHeartbeatStatus));
  }

  if (alertQueueCount > 0) {
    GwAlertEvent kept[GW_ALERT_QUEUE_CAPACITY];
    uint8_t keptCount = 0;
    for (uint8_t k = 0; k < alertQueueCount; k++) {
      uint8_t pos = (uint8_t)((alertQueueTail + k) % GW_ALERT_QUEUE_CAPACITY);
      if (alertQueue[pos].poleId != poleId) {
        kept[keptCount++] = alertQueue[pos];
      }
    }
    memset(alertQueue, 0, sizeof(alertQueue));
    for (uint8_t k = 0; k < keptCount; k++) {
      alertQueue[k] = kept[k];
    }
    alertQueueTail = 0;
    alertQueueCount = keptCount;
    alertQueueHead = (uint8_t)(keptCount % GW_ALERT_QUEUE_CAPACITY);
  }
  if (removed) {
    saveHealthSnapshot(lastEpochSec);
  }
}
