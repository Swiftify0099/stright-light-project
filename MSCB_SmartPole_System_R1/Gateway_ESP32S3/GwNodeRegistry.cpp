/**
 * @file GwNodeRegistry.cpp
 * @brief MSCB Smart Pole Gateway - Persistent Pole Registry & Revocation
 * Blacklist Implementation
 * @version 1.0.0
 */

#include "GwNodeRegistry.h"
#include <stdio.h>
#include <string.h>
#include <new>
#include <memory>

namespace {
struct RegistrySlotScratch {
  RegisteredPole poles[GW_MAX_MANAGED_POLES];
  PermanentRevocationRecord revoked[MSCB_MAX_REVOCATION_RECORDS];
  PendingRegistration pending[GW_MAX_PENDING_REGISTRATIONS];
};
} // namespace

GwNodeRegistry gwRegistry;

static inline uint32_t
calculateRegistryCrc(uint8_t activeCnt, const RegisteredPole *pPoles,
                     uint8_t revokedCnt,
                     const PermanentRevocationRecord *pRevoked,
                     uint8_t pendingCnt, const PendingRegistration *pPending) {
  uint32_t crc = 0xFFFFFFFFUL;
  auto updateCrc = [&crc](const uint8_t *data, size_t len) {
    for (size_t i = 0; i < len; i++) {
      crc ^= data[i];
      for (uint8_t j = 0; j < 8; j++) {
        if (crc & 1)
          crc = (crc >> 1) ^ 0xEDB88320UL;
        else
          crc >>= 1;
      }
    }
  };

  updateCrc(&activeCnt, sizeof(activeCnt));
  if (activeCnt > 0 && pPoles) {
    updateCrc((const uint8_t *)pPoles, activeCnt * sizeof(RegisteredPole));
  }
  updateCrc(&revokedCnt, sizeof(revokedCnt));
  if (revokedCnt > 0 && pRevoked) {
    updateCrc((const uint8_t *)pRevoked,
              revokedCnt * sizeof(PermanentRevocationRecord));
  }
  updateCrc(&pendingCnt, sizeof(pendingCnt));
  if (pendingCnt > 0 && pPending) {
    updateCrc((const uint8_t *)pPending,
              pendingCnt * sizeof(PendingRegistration));
  }
  return ~crc;
}

GwNodeRegistry::GwNodeRegistry()
    : activeCount(0), pendingCount(0), revokedCount(0),
      currentGeneration(0), activeSlot(0), simulateInterruptedWrite(false),
      feederStateCount(0),
      revokedAlertHead(0), revokedAlertTail(0), revokedAlertCount(0),
      revokedIncidentCount(0), detachedCount(0), lastRejectedTimestamp(0)
#if defined(ARDUINO)
      , ffatReady(false)
#endif
{
  memset(poles, 0, sizeof(poles));
  memset(pending, 0, sizeof(pending));
  memset(revoked, 0, sizeof(revoked));
  memset(pendingRevokeRoutes, 0, sizeof(pendingRevokeRoutes));
  memset(feederStates, 0, sizeof(feederStates));
  memset(revokedAlertQueue, 0, sizeof(revokedAlertQueue));
  memset(revokedIncidents, 0, sizeof(revokedIncidents));
  memset(detachedHistory, 0, sizeof(detachedHistory));
  memset(lastRejectedMac, 0, sizeof(lastRejectedMac));
  memset(authorizedParentTarget, 0, sizeof(authorizedParentTarget));
  memset(authorizedRejectedOldParent, 0, sizeof(authorizedRejectedOldParent));
  for (int i = 0; i < GW_MAX_MANAGED_POLES; i++) {
    resetExtendedMetrologyEntry(i);
  }
  strncpy(lastRejectedReason, "NONE", sizeof(lastRejectedReason) - 1);
  lastRejectedReason[sizeof(lastRejectedReason) - 1] = '\0';
}

void GwNodeRegistry::resetExtendedMetrologyEntry(int idx) {
  if (idx < 0 || idx >= GW_MAX_MANAGED_POLES) return;
  extendedMetrology[idx].busVoltageR = NAN;
  extendedMetrology[idx].busVoltageY = NAN;
  extendedMetrology[idx].busVoltageB = NAN;
  extendedMetrology[idx].frequencyHz = NAN;
  for (uint8_t f = 0; f < MSCB_FEEDERS_PER_POLE; f++) {
    extendedMetrology[idx].feederCurrentA[f] = NAN;
  }
  extendedMetrology[idx].voltageValidMask = 0;
  extendedMetrology[idx].feederCurrentValidMask = 0;
  extendedMetrology[idx].lastAlertCode = 0;
  extendedMetrology[idx].lastAlertFeederMask = 0;
  extendedMetrology[idx].lastAlertTimestamp = 0;
}

void GwNodeRegistry::sanitizeLoadedPoleTelemetry() {
  for (uint8_t i = 0; i < activeCount && i < GW_MAX_MANAGED_POLES; i++) {
    if (poles[i].voltageValid == MEAS_UNKNOWN || std::isnan(poles[i].lastBusVoltage)) {
      poles[i].voltageValid = MEAS_SENSOR_UNAVAILABLE;
      poles[i].lastBusVoltage = NAN;
    }
    if (poles[i].currentValid == MEAS_UNKNOWN || std::isnan(poles[i].lastCurrent)) {
      poles[i].currentValid = MEAS_SENSOR_UNAVAILABLE;
      poles[i].lastCurrent = NAN;
    }
    resetExtendedMetrologyEntry((int)i);
  }
}

#if defined(ARDUINO)
bool GwNodeRegistry::initStorageBackend() {
#if defined(MSCB_HAS_FFAT)
  if (!ffatReady) {
    ffatReady = FFat.begin(true);
    if (ffatReady) {
      Serial.println(F("[REGISTRY] ✅ Mounted FFat durable registry partition (9.9MB)."));
    } else {
      Serial.println(F("[REGISTRY] ⚠️ FFat unavailable; falling back to NVS Preferences."));
    }
  }
  return ffatReady;
#else
  ffatReady = false;
  return false;
#endif
}
#endif

bool GwNodeRegistry::begin() {
#if defined(ARDUINO)
  initStorageBackend();
#endif
  bool regOk = loadRegistry();
  loadRevokedIncidents();
  loadDetachedHistory();
  loadFeederStates();
  return regOk;
}

bool GwNodeRegistry::isMacRevoked(const uint8_t mac[6]) const {
  if (!mac)
    return false;
  char macHex[13];
  snprintf(macHex, sizeof(macHex), "%02X%02X%02X%02X%02X%02X", mac[0], mac[1],
           mac[2], mac[3], mac[4], mac[5]);

  for (uint8_t i = 0; i < revokedCount; i++) {
    if (strncmp(revoked[i].hwId, macHex, 12) == 0) {
      if (revoked[i].deliveryStatus != REVOKE_STATUS_UNREVOKED) {
        return true;
      }
    }
  }
  return false;
}

const PermanentRevocationRecord *
GwNodeRegistry::findRevokedByMac(const uint8_t mac[6]) const {
  if (!mac)
    return NULL;
  char macHex[13];
  snprintf(macHex, sizeof(macHex), "%02X%02X%02X%02X%02X%02X", mac[0], mac[1],
           mac[2], mac[3], mac[4], mac[5]);

  for (uint8_t i = 0; i < revokedCount; i++) {
    if (strncmp(revoked[i].hwId, macHex, 12) == 0 &&
        revoked[i].deliveryStatus != REVOKE_STATUS_UNREVOKED) {
      return &revoked[i];
    }
  }
  return NULL;
}

const PermanentRevocationRecord *
GwNodeRegistry::findRevokedByPoleId(uint16_t poleId) const {
  char pidStr[16];
  snprintf(pidStr, sizeof(pidStr), "POLE_%02d", poleId);
  char pidStrAlt[16];
  snprintf(pidStrAlt, sizeof(pidStrAlt), "POLE-%04d", poleId);

  for (uint8_t i = 0; i < revokedCount; i++) {
    if (revoked[i].deliveryStatus != REVOKE_STATUS_UNREVOKED) {
      if (strcmp(revoked[i].logicalId, pidStr) == 0 ||
          strcmp(revoked[i].logicalId, pidStrAlt) == 0) {
        return &revoked[i];
      }
    }
  }
  return NULL;
}

const PermanentRevocationRecord *
GwNodeRegistry::getRevokedByIndex(uint8_t index) const {
  if (index >= revokedCount)
    return NULL;
  return &revoked[index];
}

#if !defined(ARDUINO)
struct SimRevokedIncidentStore {
  bool initialized;
  uint32_t magic;
  uint8_t count;
  RevokedIncidentTracker items[GW_MAX_REVOKED_INCIDENTS];
  uint32_t crc;
};
static SimRevokedIncidentStore s_simRevokedIncidents = {false, 0, 0, {}, 0};
#endif

bool GwNodeRegistry::saveRevokedIncidents() {
  uint32_t crc = mscbStorageCrc32((const uint8_t*)revokedIncidents,
                                   revokedIncidentCount * sizeof(RevokedIncidentTracker));
#if !defined(ARDUINO)
  s_simRevokedIncidents.initialized = true;
  s_simRevokedIncidents.magic = MSCB_SLOT_MAGIC;
  s_simRevokedIncidents.count = revokedIncidentCount;
  memcpy(s_simRevokedIncidents.items, revokedIncidents, sizeof(revokedIncidents));
  s_simRevokedIncidents.crc = crc;
  return true;
#else
  Preferences pInc;
  if (!pInc.begin("mscb_rev_inc", false)) return false;
  pInc.putUInt("magic", MSCB_SLOT_MAGIC);
  pInc.putUChar("cnt", revokedIncidentCount);
  if (revokedIncidentCount > 0) {
    pInc.putBytes("items", revokedIncidents, revokedIncidentCount * sizeof(RevokedIncidentTracker));
  }
  pInc.putUInt("crc", crc);
  pInc.end();
  return true;
#endif
}

bool GwNodeRegistry::loadRevokedIncidents() {
  memset(revokedIncidents, 0, sizeof(revokedIncidents));
  revokedIncidentCount = 0;
#if !defined(ARDUINO)
  if (!s_simRevokedIncidents.initialized || s_simRevokedIncidents.magic != MSCB_SLOT_MAGIC ||
      s_simRevokedIncidents.count > GW_MAX_REVOKED_INCIDENTS) {
    return false;
  }
  uint32_t expected = mscbStorageCrc32((const uint8_t*)s_simRevokedIncidents.items,
                                        s_simRevokedIncidents.count * sizeof(RevokedIncidentTracker));
  if (expected != s_simRevokedIncidents.crc) return false;
  revokedIncidentCount = s_simRevokedIncidents.count;
  memcpy(revokedIncidents, s_simRevokedIncidents.items, sizeof(revokedIncidents));
#else
  Preferences pInc;
  if (!pInc.begin("mscb_rev_inc", true)) return false;
  uint32_t magic = pInc.getUInt("magic", 0);
  uint8_t cnt = pInc.getUChar("cnt", 0);
  uint32_t storedCrc = pInc.getUInt("crc", 0);
  std::unique_ptr<RevokedIncidentTracker[]> temp(new (std::nothrow) RevokedIncidentTracker[GW_MAX_REVOKED_INCIDENTS]);
  if (!temp) {
    pInc.end();
    return false;
  }
  memset(temp.get(), 0, sizeof(RevokedIncidentTracker) * GW_MAX_REVOKED_INCIDENTS);
  bool ok = (magic == MSCB_SLOT_MAGIC && cnt <= GW_MAX_REVOKED_INCIDENTS);
  if (ok && cnt > 0) {
    size_t sz = cnt * sizeof(RevokedIncidentTracker);
    ok = (pInc.getBytes("items", temp.get(), sz) == sz);
  }
  pInc.end();
  if (!ok) return false;
  if (mscbStorageCrc32((const uint8_t*)temp.get(), cnt * sizeof(RevokedIncidentTracker)) != storedCrc) {
    return false;
  }
  revokedIncidentCount = cnt;
  memcpy(revokedIncidents, temp.get(), sizeof(RevokedIncidentTracker) * GW_MAX_REVOKED_INCIDENTS);
#endif
  uint32_t bootNow = millis() / 1000UL;
  for (uint8_t i = 0; i < revokedIncidentCount; i++) {
    if (revokedIncidents[i].activeIncident && revokedIncidents[i].lastAlertEpoch > bootNow) {
      // Gateway rebooted while incident active: anchor post-reboot cooldown cleanly
      revokedIncidents[i].lastAlertEpoch = bootNow;
    }
  }
  return true;
}

void GwNodeRegistry::clearReappearedRevokedAlert() {
  if (revokedAlertCount > 0) {
    memset(&revokedAlertQueue[revokedAlertHead], 0, sizeof(GwRevokedAlertItem));
    revokedAlertHead = (revokedAlertHead + 1) % GW_REVOKED_ALERT_QUEUE_CAP;
    revokedAlertCount--;
  }
}

bool GwNodeRegistry::setReappearedRevokedAlert(const uint8_t mac[6],
                                               const char *prevLogicalId,
                                               uint16_t prevPoleId) {
  if (!mac) return false;
  uint32_t nowEpoch = millis() / 1000UL;

  // Search for an active incident for this MAC
  int foundIdx = -1;
  for (uint8_t i = 0; i < revokedIncidentCount; i++) {
    if (memcmp(revokedIncidents[i].mac, mac, 6) == 0) {
      foundIdx = (int)i;
      break;
    }
  }

  bool emitAlert = false;
  uint32_t totalOcc = 1;

  if (foundIdx >= 0) {
    // Incident already active: update diagnostic counters and timestamps
    revokedIncidents[foundIdx].lastSeenEpoch = nowEpoch;
    revokedIncidents[foundIdx].occurrences++;
    totalOcc = revokedIncidents[foundIdx].occurrences;
    if (prevPoleId != 0) revokedIncidents[foundIdx].poleId = prevPoleId;

    // Check rearm window: allow a new alert only after 3600 seconds of ongoing incident
    if (nowEpoch >= revokedIncidents[foundIdx].lastAlertEpoch + 3600UL) {
      revokedIncidents[foundIdx].lastAlertEpoch = nowEpoch;
      emitAlert = true;
    }
  } else {
    // New incident!
    if (revokedIncidentCount < GW_MAX_REVOKED_INCIDENTS) {
      foundIdx = revokedIncidentCount++;
    } else {
      // Evict oldest seen incident
      foundIdx = 0;
      for (uint8_t i = 1; i < revokedIncidentCount; i++) {
        if (revokedIncidents[i].lastSeenEpoch < revokedIncidents[foundIdx].lastSeenEpoch) {
          foundIdx = (int)i;
        }
      }
    }

    memcpy(revokedIncidents[foundIdx].mac, mac, 6);
    revokedIncidents[foundIdx].poleId = prevPoleId;
    revokedIncidents[foundIdx].firstSeenEpoch = nowEpoch;
    revokedIncidents[foundIdx].lastSeenEpoch = nowEpoch;
    revokedIncidents[foundIdx].lastAlertEpoch = nowEpoch;
    revokedIncidents[foundIdx].occurrences = 1;
    revokedIncidents[foundIdx].activeIncident = true;
    emitAlert = true;
  }

  saveRevokedIncidents();

  if (!emitAlert) {
    return false;
  }

  // Enqueue without overwriting unread alerts for OTHER MACs
  int queueSlot = -1;
  for (uint8_t k = 0; k < revokedAlertCount; k++) {
    uint8_t idx = (revokedAlertHead + k) % GW_REVOKED_ALERT_QUEUE_CAP;
    if (memcmp(revokedAlertQueue[idx].mac, mac, 6) == 0) {
      queueSlot = (int)idx;
      break;
    }
  }
  if (queueSlot < 0) {
    if (revokedAlertCount < GW_REVOKED_ALERT_QUEUE_CAP) {
      queueSlot = (int)revokedAlertTail;
      revokedAlertTail = (revokedAlertTail + 1) % GW_REVOKED_ALERT_QUEUE_CAP;
      revokedAlertCount++;
    } else {
      // Preserve unread queued alerts for distinct MACs
      return false;
    }
  }

  GwRevokedAlertItem &item = revokedAlertQueue[queueSlot];
  memcpy(item.mac, mac, 6);
  item.poleId = prevPoleId;
  item.occurrences = totalOcc;
  snprintf(item.text, sizeof(item.text),
           "🚨 *REVOKED DEVICE REAPPEARED*\n"
           "• MAC: `%02X:%02X:%02X:%02X:%02X:%02X`\n"
           "• Previous ID: %s (0x%04X)\n"
           "• Status: PERMANENTLY REVOKED (Relays locked OFF)\n"
           "• Total Occurrences: %u\n"
           "• Action: Device rejected from network.\n"
           "• To re-authorize: /restore_%02X%02X%02X%02X%02X%02X",
           mac[0], mac[1], mac[2], mac[3], mac[4], mac[5],
           prevLogicalId ? prevLogicalId : "UNKNOWN", prevPoleId,
           (unsigned)totalOcc,
           mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
  return true;
}

void GwNodeRegistry::resetRevokedIncidentDeduplication(const uint8_t mac[6]) {
  if (!mac) {
    memset(revokedIncidents, 0, sizeof(revokedIncidents));
    revokedIncidentCount = 0;
    memset(revokedAlertQueue, 0, sizeof(revokedAlertQueue));
    revokedAlertHead = 0;
    revokedAlertTail = 0;
    revokedAlertCount = 0;
    saveRevokedIncidents();
    return;
  }
  for (uint8_t i = 0; i < revokedIncidentCount; i++) {
    if (memcmp(revokedIncidents[i].mac, mac, 6) == 0) {
      for (uint8_t j = i; j < revokedIncidentCount - 1; j++) {
        revokedIncidents[j] = revokedIncidents[j + 1];
      }
      revokedIncidentCount--;
      break;
    }
  }
  saveRevokedIncidents();
}

uint32_t GwNodeRegistry::getRevokedIncidentOccurrences(const uint8_t mac[6]) const {
  if (!mac) return 0;
  for (uint8_t i = 0; i < revokedIncidentCount; i++) {
    if (memcmp(revokedIncidents[i].mac, mac, 6) == 0) {
      return revokedIncidents[i].occurrences;
    }
  }
  return 0;
}

void GwNodeRegistry::storePendingRevokeRoute(const RegisteredPole &snapshot) {
  int slot = -1;
  uint32_t oldestMs = 0xFFFFFFFFUL;
  int oldestIdx = 0;
  for (uint8_t i = 0; i < GW_MAX_PENDING_REVOKE_ROUTES; i++) {
    if (pendingRevokeRoutes[i].inUse &&
        (pendingRevokeRoutes[i].snapshot.poleId == snapshot.poleId ||
         memcmp(pendingRevokeRoutes[i].snapshot.mac, snapshot.mac, 6) == 0)) {
      slot = (int)i;
      break;
    }
    if (!pendingRevokeRoutes[i].inUse && slot < 0) {
      slot = (int)i;
    }
    if (pendingRevokeRoutes[i].inUse && pendingRevokeRoutes[i].createdMs <= oldestMs) {
      oldestMs = pendingRevokeRoutes[i].createdMs;
      oldestIdx = (int)i;
    }
  }
  if (slot < 0) slot = oldestIdx;
  pendingRevokeRoutes[slot].inUse = true;
  pendingRevokeRoutes[slot].createdMs = millis();
  pendingRevokeRoutes[slot].snapshot = snapshot;
  pendingRevokeRoutes[slot].snapshot.status = POLE_STATUS_REVOKED;
}

void GwNodeRegistry::clearPendingRevokeRoute(const uint8_t mac[6], uint16_t poleId) {
  for (uint8_t i = 0; i < GW_MAX_PENDING_REVOKE_ROUTES; i++) {
    if (!pendingRevokeRoutes[i].inUse) continue;
    bool match = (poleId != 0 && pendingRevokeRoutes[i].snapshot.poleId == poleId) ||
                 (mac && memcmp(pendingRevokeRoutes[i].snapshot.mac, mac, 6) == 0);
    if (match) {
      pendingRevokeRoutes[i].inUse = false;
      memset(&pendingRevokeRoutes[i].snapshot, 0, sizeof(RegisteredPole));
    }
  }
}

RegisteredPole *GwNodeRegistry::findPoleById(uint16_t poleId) {
  for (uint8_t i = 0; i < activeCount; i++) {
    if (poles[i].poleId == poleId &&
        (poles[i].status == POLE_STATUS_ACTIVE || poles[i].status == POLE_STATUS_PENDING_ACK)) {
      return &poles[i];
    }
  }
  return NULL;
}

RegisteredPole *GwNodeRegistry::findActivePoleById(uint16_t poleId) {
  for (uint8_t i = 0; i < activeCount; i++) {
    if (poles[i].poleId == poleId && poles[i].status == POLE_STATUS_ACTIVE) {
      return &poles[i];
    }
  }
  return NULL;
}

const RegisteredPole *GwNodeRegistry::findActivePoleById(uint16_t poleId) const {
  for (uint8_t i = 0; i < activeCount; i++) {
    if (poles[i].poleId == poleId && poles[i].status == POLE_STATUS_ACTIVE) {
      return &poles[i];
    }
  }
  return NULL;
}

RegisteredPole *GwNodeRegistry::findPoleByIdIncludingRevoked(uint16_t poleId) {
  for (uint8_t i = 0; i < activeCount; i++) {
    if (poles[i].poleId == poleId &&
        (poles[i].status == POLE_STATUS_ACTIVE ||
         poles[i].status == POLE_STATUS_PENDING_ACK ||
         poles[i].status == POLE_STATUS_REVOKED)) {
      return &poles[i];
    }
  }
  for (uint8_t i = 0; i < GW_MAX_PENDING_REVOKE_ROUTES; i++) {
    if (pendingRevokeRoutes[i].inUse && pendingRevokeRoutes[i].snapshot.poleId == poleId) {
      return &pendingRevokeRoutes[i].snapshot;
    }
  }
  return NULL;
}

RegisteredPole *GwNodeRegistry::findPoleByMac(const uint8_t mac[6]) {
  if (!mac)
    return NULL;
  for (uint8_t i = 0; i < activeCount; i++) {
    if (memcmp(poles[i].mac, mac, 6) == 0 &&
        (poles[i].status == POLE_STATUS_ACTIVE || poles[i].status == POLE_STATUS_PENDING_ACK)) {
      return &poles[i];
    }
  }
  return NULL;
}

const RegisteredPole *GwNodeRegistry::getPoleByIndex(uint8_t index) const {
  if (index >= activeCount)
    return NULL;
  return &poles[index];
}

const PendingRegistration *
GwNodeRegistry::getPendingByIndex(uint8_t index) const {
  if (index >= pendingCount)
    return NULL;
  return &pending[index];
}

int GwNodeRegistry::findPendingIndex(const uint8_t mac[6]) const {
  if (!mac)
    return -1;
  for (uint8_t i = 0; i < pendingCount; i++) {
    if (memcmp(pending[i].mac, mac, 6) == 0) {
      return (int)i;
    }
  }
  return -1;
}

bool GwNodeRegistry::isPoleIdAvailableForAssignment(uint16_t poleId) const {
  if (!mscbIsValidAssignedPoleId(poleId)) return false;
  for (uint8_t i = 0; i < activeCount; i++) {
    if (poles[i].poleId == poleId && poles[i].status != POLE_STATUS_REVOKED) {
      return false;
    }
  }
  return true;
}

uint16_t GwNodeRegistry::allocateNextPoleId() {
  for (uint16_t candidate = GW_POLE_ID_START;
       candidate < (GW_POLE_ID_START + GW_MAX_MANAGED_POLES); candidate++) {
    if (isPoleIdAvailableForAssignment(candidate)) {
      return candidate;
    }
  }
  return 0xFFFF; // Capacity full
}

bool GwNodeRegistry::isRestoreIdPolicyReuse(const uint8_t mac[6], uint16_t &outFormerId) const {
  outFormerId = 0;
  if (!mac) return false;
  char macHex[13];
  snprintf(macHex, sizeof(macHex), "%02X%02X%02X%02X%02X%02X",
           mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
  for (int i = (int)revokedCount - 1; i >= 0; i--) {
    if (strncmp(revoked[i].hwId, macHex, 12) == 0 &&
        revoked[i].deliveryStatus == REVOKE_STATUS_UNREVOKED &&
        revoked[i].restoreIdentityPolicy == RESTORE_POLICY_REUSE_FORMER_ID &&
        mscbIsValidAssignedPoleId(revoked[i].formerPoleId)) {
      outFormerId = revoked[i].formerPoleId;
      return true;
    }
  }
  return false;
}

uint8_t GwNodeRegistry::handleJoinRequest(const PktRegisterRequestPayload &req,
                                          int16_t rssi, int8_t snr,
                                          PktRegisterResponsePayload &outResp) {
  memset(&outResp, 0, sizeof(outResp));
  memcpy(outResp.macAddress, req.macAddress, 6);
  outResp.assignedPoleId = 0x0000;
  outResp.assignedParent = MSCB_GATEWAY_NODE_ID;
  outResp.heartbeatIntervalSec = 30;
  outResp.networkKeyEpoch = cmdSecurity.getActiveKeyEpoch() ? cmdSecurity.getActiveKeyEpoch() : 1;
  outResp.sessionToken = req.sessionToken;
  outResp.nonce = req.nonce;

  auto recordJoinRejection = [&](const char* rsn) {
    memcpy(lastRejectedMac, req.macAddress, 6);
    lastRejectedTimestamp = millis() / 1000UL;
    strncpy(lastRejectedReason, rsn ? rsn : "UNKNOWN", sizeof(lastRejectedReason) - 1);
    lastRejectedReason[sizeof(lastRejectedReason) - 1] = '\0';
  };

  // 0. Reject invalid MAC addresses (all-zero / all-FF)
  if (!mscbIsValidMac(req.macAddress, false)) {
    recordJoinRejection("INVALID_MAC");
    outResp.status = REG_RESP_REJECTED_UNAUTHORIZED;
    return REG_RESP_REJECTED_UNAUTHORIZED;
  }

  // 1. Fail-Closed when Gateway cryptographic key is unprovisioned!
  if (!cmdSecurity.isKeyProvisioned()) {
    recordJoinRejection("NO_PROVISIONED_KEY");
    Serial.println(F("[SECURITY] ❌ Rejected JOIN_REQ: Gateway key unprovisioned (fail-closed)"));
    outResp.status = REG_RESP_REJECTED_UNAUTHORIZED;
    return REG_RESP_REJECTED_UNAUTHORIZED;
  }

  // 2. Enforce Fail-Closed Cryptographic Request Authentication
  if (req.sessionToken == 0 || req.nonce == 0 || !cmdSecurity.verifyRegisterRequestAuth(req)) {
    recordJoinRejection("HMAC_OR_NONCE_INVALID");
    Serial.println(F("[SECURITY] ❌ Rejected unauthenticated JOIN_REQ (invalid session/nonce/authTag)"));
    outResp.status = REG_RESP_REJECTED_UNAUTHORIZED;
    if (outResp.sessionToken != 0 && outResp.nonce != 0) {
      cmdSecurity.computeRegisterResponseAuth(outResp, outResp.authTag);
    }
    return REG_RESP_REJECTED_UNAUTHORIZED;
  }

  // 3. Check Permanent Revocation Blacklist AFTER key check (or always fail closed)
  if (isMacRevoked(req.macAddress)) {
    recordJoinRejection("REVOKED_BLACKLISTED");
    const PermanentRevocationRecord *rev = findRevokedByMac(req.macAddress);
    setReappearedRevokedAlert(req.macAddress, rev ? rev->logicalId : "UNKNOWN",
                              rev ? rev->formerPoleId : 0);
    Serial.printf("[SECURITY] 🚨 Blocked JOIN_REQ from Revoked Pole MAC "
                  "%02X:%02X:%02X:%02X:%02X:%02X\n",
                  req.macAddress[0], req.macAddress[1], req.macAddress[2],
                  req.macAddress[3], req.macAddress[4], req.macAddress[5]);
    outResp.status = REG_RESP_REJECTED_REVOKED;
    cmdSecurity.computeRegisterResponseAuth(outResp, outResp.authTag);
    return REG_RESP_REJECTED_REVOKED;
  }

  // 4. Check if already actively registered or waiting handshake (e.g. node rebooted or retrying response)
  RegisteredPole *existing = findPoleByMac(req.macAddress);
  if (existing) {
    bool persistentChange = false;
    if (existing->status == POLE_STATUS_ACTIVE) {
      persistentChange = (existing->sessionToken != req.sessionToken);
      existing->sessionToken = req.sessionToken;
      existing->lastReqNonce = req.nonce;
      existing->lastRssi = rssi;
      existing->lastSnr = snr;
      existing->lastSeenTimestamp = millis() / 1000;
      // Preserve identity, displayName, location, feederNames, and primaryParent
    } else {
      persistentChange = (existing->sessionToken != req.sessionToken) ||
                         (existing->firmwareVersion != req.firmwareVersion) ||
                         (existing->status == POLE_STATUS_PENDING_ACK);
      existing->sessionToken = req.sessionToken;
      existing->lastReqNonce = req.nonce;
      existing->firmwareVersion = req.firmwareVersion;
      existing->lastRssi = rssi;
      existing->lastSnr = snr;
      existing->lastSeenTimestamp = millis() / 1000;
      // Reset delivery retry budget when unconfirmed pole retries JOIN
      existing->regResponseAttempts = 0;
      existing->regDeliveryState = 0;
      // Preserve admin-selected parent; only populate RF parent if unset and eligible
      if (existing->primaryParent == 0 &&
          isValidEligibleParent(req.candidateParent1, existing->poleId)) {
        existing->primaryParent = req.candidateParent1;
      }
    }
    if (persistentChange) {
      saveRegistry();
    }

    outResp.status = REG_RESP_APPROVED;
    outResp.assignedPoleId = existing->poleId;
    outResp.assignedParent = existing->primaryParent ? existing->primaryParent
                                                     : MSCB_GATEWAY_NODE_ID;
    cmdSecurity.computeRegisterResponseAuth(outResp, outResp.authTag);
    return REG_RESP_APPROVED;
  }

  // 5. Enforce 50-Pole Capacity Limit
  if (activeCount >= GW_MAX_MANAGED_POLES) {
    recordJoinRejection("CAPACITY_FULL");
    outResp.status = REG_RESP_REJECTED_CAPACITY;
    cmdSecurity.computeRegisterResponseAuth(outResp, outResp.authTag);
    return REG_RESP_REJECTED_CAPACITY;
  }

  // 6. Check / Enqueue in Pending Queue (never duplicate same MAC, preserve firstSeenTimestamp!)
  uint32_t nowSec = millis() / 1000;
  int pendingIdx = findPendingIndex(req.macAddress);
  uint16_t validCandParent = isValidEligibleParent(req.candidateParent1, 0)
                                 ? req.candidateParent1
                                 : 0;
  if (pendingIdx >= 0) {
    if (validCandParent != 0 &&
        (pending[pendingIdx].requestedParent == 0 ||
         !isValidEligibleParent(pending[pendingIdx].requestedParent, 0) ||
         rssi > pending[pendingIdx].rssi)) {
      pending[pendingIdx].requestedParent = validCandParent;
    }
    pending[pendingIdx].firmwareVersion = req.firmwareVersion;
    pending[pendingIdx].sessionToken = req.sessionToken;
    pending[pendingIdx].lastReqNonce = req.nonce;
    if (rssi > pending[pendingIdx].rssi || pending[pendingIdx].requestCount == 0) {
      pending[pendingIdx].rssi = rssi;
      pending[pendingIdx].snr = snr;
    }
    if (pending[pendingIdx].firstSeenTimestamp == 0) {
      pending[pendingIdx].firstSeenTimestamp = nowSec;
    }
    pending[pendingIdx].requestTimestamp = nowSec;
    pending[pendingIdx].requestCount++;
    saveRegistry();
  } else if (pendingCount < GW_MAX_PENDING_REGISTRATIONS) {
    PendingRegistration &p = pending[pendingCount++];
    memset(&p, 0, sizeof(PendingRegistration));
    memcpy(p.mac, req.macAddress, 6);
    p.requestedParent = validCandParent;
    p.firmwareVersion = req.firmwareVersion;
    p.sessionToken = req.sessionToken;
    p.lastReqNonce = req.nonce;
    p.firstHopAddress = MSCB_GATEWAY_NODE_ID;
    p.rssi = rssi;
    p.snr = snr;
    p.firstSeenTimestamp = nowSec;
    p.requestTimestamp = nowSec;
    p.requestCount = 1;
    p.notifiedAdmin = false;
    saveRegistry();
  } else {
    recordJoinRejection("PENDING_QUEUE_FULL");
    outResp.status = REG_RESP_REJECTED_CAPACITY;
    cmdSecurity.computeRegisterResponseAuth(outResp, outResp.authTag);
    return REG_RESP_REJECTED_CAPACITY;
  }

  outResp.status = REG_RESP_PENDING_APPROVAL;
  cmdSecurity.computeRegisterResponseAuth(outResp, outResp.authTag);
  return REG_RESP_PENDING_APPROVAL;
}

bool GwNodeRegistry::hasPendingRegistrationAlert() const {
  for (uint8_t i = 0; i < pendingCount; i++) {
    if (!pending[i].notifiedAdmin) {
      return true;
    }
  }
  return false;
}

const char* GwNodeRegistry::getNextPendingRegistrationAlertText(int &outPendingIndex) {
  outPendingIndex = -1;
  for (uint8_t i = 0; i < pendingCount; i++) {
    if (!pending[i].notifiedAdmin) {
      outPendingIndex = (int)i;
      static char buf[420];
      snprintf(buf, sizeof(buf),
               "🆕 *NEW POLE REGISTRATION REQUEST*\n"
               "• MAC: `%02X:%02X:%02X:%02X:%02X:%02X`\n"
               "• Firmware: v%u.%u\n"
               "• Signal: RSSI %d dBm | SNR %d dB\n"
               "• Requested Parent: 0x%04X\n"
               "• First Seen: %lu s | Last Req: %lu s (#%u)\n"
               "• State: PENDING_APPROVAL\n\n"
               "ℹ️ _Open Registrations menu or use `/pending` to configure and approve._",
               pending[i].mac[0], pending[i].mac[1], pending[i].mac[2],
               pending[i].mac[3], pending[i].mac[4], pending[i].mac[5],
               pending[i].firmwareVersion / 10, pending[i].firmwareVersion % 10,
               pending[i].rssi, pending[i].snr,
               pending[i].requestedParent,
               (unsigned long)pending[i].firstSeenTimestamp,
               (unsigned long)pending[i].requestTimestamp,
               (unsigned)pending[i].requestCount);
      return buf;
    }
  }
  return "";
}

void GwNodeRegistry::markPendingRegistrationNotified(int pendingIndex) {
  if (pendingIndex >= 0 && pendingIndex < pendingCount) {
    pending[pendingIndex].notifiedAdmin = true;
    saveRegistry();
  }
}

void GwNodeRegistry::setPendingSourceRoute(const uint8_t mac[6], uint32_t reqNonce, uint16_t firstHop, uint16_t srcAddr) {
  if (!mac) return;
  int pIdx = findPendingIndex(mac);
  if (pIdx >= 0) {
    bool changed = (pending[pIdx].lastReqNonce != reqNonce) ||
                   (pending[pIdx].firstHopAddress != firstHop) ||
                   (pending[pIdx].lastSrcAddress != srcAddr);
    pending[pIdx].lastReqNonce = reqNonce;
    pending[pIdx].firstHopAddress = firstHop;
    pending[pIdx].lastSrcAddress = srcAddr;
    if (changed) {
      saveRegistry();
    }
  }
  RegisteredPole* rp = findPoleByMac(mac);
  if (rp) {
    uint16_t useHop = rp->firstHopAddress;
    if (rp->status == POLE_STATUS_PENDING_ACK || useHop == 0 ||
        firstHop == rp->primaryParent) {
      useHop = firstHop;
    }
    bool changed = (rp->lastReqNonce != reqNonce) || (rp->firstHopAddress != useHop);
    rp->lastReqNonce = reqNonce;
    rp->firstHopAddress = useHop;
    if (changed) {
      saveRegistry();
    }
  }
}

void GwNodeRegistry::recordRegResponseAttempt(const uint8_t mac[6], bool txSuccess) {
  RegisteredPole* rp = findPoleByMac(mac);
  if (!rp) return;
  rp->regResponseAttempts++;
  rp->lastRegResponseMs = millis();
  if (rp->status == POLE_STATUS_PENDING_ACK) {
    rp->regDeliveryState = txSuccess ? 1 : 2;
  }
}

bool GwNodeRegistry::hasHandshakeConfirmAlert() const {
  for (uint8_t i = 0; i < activeCount; i++) {
    if (poles[i].status == POLE_STATUS_ACTIVE &&
        poles[i].regDeliveryState == 3 &&
        !poles[i].handshakeNotifiedAdmin) {
      return true;
    }
  }
  return false;
}

const char* GwNodeRegistry::getNextHandshakeConfirmAlertText(int &outPoleIndex) {
  outPoleIndex = -1;
  for (uint8_t i = 0; i < activeCount; i++) {
    if (poles[i].status == POLE_STATUS_ACTIVE &&
        poles[i].regDeliveryState == 3 &&
        !poles[i].handshakeNotifiedAdmin) {
      outPoleIndex = (int)i;
      static char buf[384];
      snprintf(buf, sizeof(buf),
               "✅ *POLE REGISTRATION CONFIRMED ACTIVE*\n"
               "• Pole: *%s* (`POLE-%04d` / `0x%04X`)\n"
               "• MAC: `%02X:%02X:%02X:%02X:%02X:%02X`\n"
               "• Location: %s\n"
               "• Parent: `0x%04X` (Rank %u)\n"
               "• Status: First authenticated heartbeat received.",
               poles[i].displayName, poles[i].poleId, poles[i].poleId,
               poles[i].mac[0], poles[i].mac[1], poles[i].mac[2],
               poles[i].mac[3], poles[i].mac[4], poles[i].mac[5],
               poles[i].location,
               poles[i].primaryParent, poles[i].rank);
      return buf;
    }
  }
  return "";
}

void GwNodeRegistry::markHandshakeConfirmNotified(int poleIndex) {
  if (poleIndex >= 0 && poleIndex < activeCount) {
    poles[poleIndex].handshakeNotifiedAdmin = true;
    saveRegistry();
  }
}

bool GwNodeRegistry::hasHandshakeTimeoutAlert() const {
  for (uint8_t i = 0; i < activeCount; i++) {
    if (poles[i].status == POLE_STATUS_PENDING_ACK &&
        poles[i].regDeliveryState == 4) {
      return true;
    }
  }
  return false;
}

const char* GwNodeRegistry::getNextHandshakeTimeoutAlertText(int &outPoleIndex) {
  outPoleIndex = -1;
  for (uint8_t i = 0; i < activeCount; i++) {
    if (poles[i].status == POLE_STATUS_PENDING_ACK &&
        poles[i].regDeliveryState == 4) {
      outPoleIndex = (int)i;
      static char buf[384];
      snprintf(buf, sizeof(buf),
               "⚠️ *POLE REGISTRATION UNCONFIRMED (TIMEOUT)*\n"
               "• Pole: *%s* (`POLE-%04d` / `0x%04X`)\n"
               "• MAC: `%02X:%02X:%02X:%02X:%02X:%02X`\n"
               "• Parent: `0x%04X`\n"
               "• Status: `PENDING_HANDSHAKE_ACK`\n\n"
               "Field pole did not confirm acceptance over LoRa after %u retries. "
               "Verify pole power/antenna and tap *Re-send Approval* when ready.",
               poles[i].displayName, poles[i].poleId, poles[i].poleId,
               poles[i].mac[0], poles[i].mac[1], poles[i].mac[2],
               poles[i].mac[3], poles[i].mac[4], poles[i].mac[5],
               poles[i].primaryParent, (unsigned)poles[i].regResponseAttempts);
      return buf;
    }
  }
  return "";
}

void GwNodeRegistry::markHandshakeTimeoutNotified(int poleIndex) {
  if (poleIndex >= 0 && poleIndex < activeCount &&
      poles[poleIndex].regDeliveryState == 4) {
    poles[poleIndex].regDeliveryState = 5; // HANDSHAKE_TIMEOUT_NOTIFIED
    saveRegistry();
  }
}

bool GwNodeRegistry::wouldCreateTopologyCycle(uint16_t poleId,
                                              uint16_t candidateParentId) const {
  if (candidateParentId == MSCB_GATEWAY_NODE_ID) return false;
  if (!mscbIsValidAssignedPoleId(candidateParentId)) return true;
  if (poleId != 0 && candidateParentId == poleId) return true;

  uint16_t curr = candidateParentId;
  for (uint8_t step = 0; step < GW_MAX_MANAGED_POLES; step++) {
    if (poleId != 0 && curr == poleId) return true;
    if (curr == MSCB_GATEWAY_NODE_ID) return false;
    const RegisteredPole *par = nullptr;
    for (uint8_t i = 0; i < activeCount; i++) {
      if (poles[i].poleId == curr &&
          (poles[i].status == POLE_STATUS_ACTIVE ||
           poles[i].status == POLE_STATUS_PENDING_ACK)) {
        par = &poles[i];
        break;
      }
    }
    if (!par) return true;
    curr = par->primaryParent;
  }
  return true;
}

uint8_t GwNodeRegistry::getSubtreeMaxDepth(uint16_t rootPoleId) const {
  if (!mscbIsValidAssignedPoleId(rootPoleId)) return 0;
  uint16_t queueIds[GW_MAX_MANAGED_POLES];
  uint8_t queueDepths[GW_MAX_MANAGED_POLES];
  uint8_t head = 0, tail = 0;
  queueIds[tail] = rootPoleId;
  queueDepths[tail] = 0;
  tail++;

  uint8_t maxDepth = 0;
  while (head < tail) {
    uint16_t currId = queueIds[head];
    uint8_t currD = queueDepths[head];
    head++;
    for (uint8_t i = 0; i < activeCount; i++) {
      if (poles[i].status == POLE_STATUS_REVOKED) continue;
      if (poles[i].primaryParent == currId && poles[i].poleId != currId) {
        bool seen = false;
        for (uint8_t k = 0; k < tail; k++) {
          if (queueIds[k] == poles[i].poleId) {
            seen = true;
            break;
          }
        }
        if (!seen && tail < GW_MAX_MANAGED_POLES) {
          uint8_t nextD = (uint8_t)(currD + 1);
          queueIds[tail] = poles[i].poleId;
          queueDepths[tail] = nextD;
          tail++;
          if (nextD > maxDepth) maxDepth = nextD;
        }
      }
    }
  }
  return maxDepth;
}

void GwNodeRegistry::refreshDescendantTopology(uint16_t rootPoleId) {
  if (!mscbIsValidAssignedPoleId(rootPoleId)) return;
  uint16_t queueIds[GW_MAX_MANAGED_POLES];
  uint8_t head = 0, tail = 0;
  queueIds[tail++] = rootPoleId;

  while (head < tail) {
    uint16_t parentId = queueIds[head++];
    const RegisteredPole *par = findPoleById(parentId);
    if (!par) continue;
    uint16_t rootHop = (par->primaryParent == MSCB_GATEWAY_NODE_ID || par->primaryParent == 0)
                           ? par->poleId
                           : ((par->firstHopAddress != 0 && par->firstHopAddress != MSCB_GATEWAY_NODE_ID)
                                  ? par->firstHopAddress
                                  : par->poleId);
    for (uint8_t i = 0; i < activeCount; i++) {
      if (poles[i].status == POLE_STATUS_REVOKED) continue;
      if (poles[i].primaryParent == parentId && poles[i].poleId != parentId) {
        poles[i].rank = (par->rank < 254) ? (uint8_t)(par->rank + 1) : par->rank;
        poles[i].firstHopAddress = rootHop;
        if (poles[i].backupParent == poles[i].primaryParent ||
            poles[i].backupParent == poles[i].poleId) {
          poles[i].backupParent = 0;
        }
        bool seen = false;
        for (uint8_t k = 0; k < tail; k++) {
          if (queueIds[k] == poles[i].poleId) {
            seen = true;
            break;
          }
        }
        if (!seen && tail < GW_MAX_MANAGED_POLES) {
          queueIds[tail++] = poles[i].poleId;
        }
      }
    }
  }
}

bool GwNodeRegistry::isValidEligibleParent(uint16_t parentId, uint16_t excludePoleId) const {
  if (parentId == MSCB_GATEWAY_NODE_ID) return true;
  if (!mscbIsValidAssignedPoleId(parentId) || parentId == excludePoleId) return false;
  const RegisteredPole* par = findActivePoleById(parentId);
  if (!par) return false;
  if (par->rank == 0 || par->rank >= MSCB_DEFAULT_MAX_HOPS) return false;
  if (excludePoleId != 0 && wouldCreateTopologyCycle(excludePoleId, parentId)) {
    return false;
  }
  return true;
}

bool GwNodeRegistry::reassignPoleParent(uint16_t poleId, uint16_t newParentId,
                                          const char *adminId) {
  RegisteredPole *p = findPoleById(poleId);
  if (!p) return false;
  if (!isValidEligibleParent(newParentId, poleId)) {
    Serial.printf("[REGISTRY] ❌ Rejected parent reassignment for Pole 0x%04X -> 0x%04X (ineligible/cyclic parent)\n",
                  (unsigned)poleId, (unsigned)newParentId);
    return false;
  }

  uint8_t newRank = 1;
  uint16_t rootHop = MSCB_GATEWAY_NODE_ID;
  if (newParentId != MSCB_GATEWAY_NODE_ID) {
    const RegisteredPole *par = findActivePoleById(newParentId);
    if (!par) return false;
    newRank = (uint8_t)(par->rank + 1);
    const RegisteredPole *anc = par;
    for (uint8_t s = 0; s < GW_MAX_MANAGED_POLES && anc; s++) {
      if (anc->primaryParent == 0 || anc->primaryParent == MSCB_GATEWAY_NODE_ID) {
        rootHop = anc->poleId;
        break;
      }
      anc = findActivePoleById(anc->primaryParent);
    }
    if (rootHop == MSCB_GATEWAY_NODE_ID) {
      rootHop = (par->firstHopAddress != 0 && par->firstHopAddress != MSCB_GATEWAY_NODE_ID)
                    ? par->firstHopAddress
                    : newParentId;
    }
  }

  uint8_t subtreeDepth = getSubtreeMaxDepth(poleId);
  if ((uint16_t)newRank + (uint16_t)subtreeDepth > MSCB_DEFAULT_MAX_HOPS) {
    Serial.printf("[REGISTRY] ❌ Rejected parent reassignment for Pole 0x%04X -> 0x%04X (max hops exceeded: %u + %u > %u)\n",
                  (unsigned)poleId, (unsigned)newParentId,
                  (unsigned)newRank, (unsigned)subtreeDepth, (unsigned)MSCB_DEFAULT_MAX_HOPS);
    return false;
  }

  int targetIdx = (int)(p - poles);
  uint16_t oldParent = p->primaryParent;

  std::unique_ptr<RegisteredPole[]> backup(new (std::nothrow) RegisteredPole[GW_MAX_MANAGED_POLES]);
  if (backup) {
    memcpy(backup.get(), poles, sizeof(poles));
  }

  p->primaryParent = newParentId;
  p->rank = newRank;
  p->firstHopAddress = rootHop;
  if (p->backupParent == newParentId || p->backupParent == poleId) {
    p->backupParent = 0;
  }
  refreshDescendantTopology(poleId);

  if (!saveRegistry()) {
    if (backup) {
      memcpy(poles, backup.get(), sizeof(poles));
    }
    return false;
  }

  if (targetIdx >= 0 && targetIdx < GW_MAX_MANAGED_POLES) {
    authorizedParentTarget[targetIdx] = newParentId;
    authorizedRejectedOldParent[targetIdx] = (oldParent != newParentId) ? oldParent : 0;
  }

  Serial.printf("[REGISTRY] 🌲 Authorized parent reassignment by %s: Pole 0x%04X parent 0x%04X -> 0x%04X (rank %u)\n",
                adminId ? adminId : "GATEWAY", (unsigned)poleId, (unsigned)oldParent,
                (unsigned)newParentId, (unsigned)newRank);
  return true;
}

bool GwNodeRegistry::approvePending(const uint8_t mac[6],
                                    uint16_t &outAssignedId,
                                    const char *displayName,
                                    const char *location, const char *adminId) {
  if (!mac || !mscbIsValidMac(mac, false))
    return false;
  if (!cmdSecurity.isKeyProvisioned())
    return false;
  if (isMacRevoked(mac) || findPoleByMac(mac) != nullptr)
    return false;
  int pIdx = findPendingIndex(mac);
  if (pIdx < 0)
    return false;
  if (activeCount >= GW_MAX_MANAGED_POLES)
    return false;

  // Copy ALL pending data BEFORE mutating pending[] or poles[]
  PendingRegistration pendingCopy = pending[pIdx];

  // Determine Display Name and Location (Wizard draft or argument)
  const char *nameToUse = (displayName && strlen(displayName) > 0)
                              ? displayName
                              : pendingCopy.draftDisplayName;
  const char *locToUse = (location && strlen(location) > 0)
                             ? location
                             : pendingCopy.draftLocation;

  // Enforce mandatory non-empty, non-duplicate Display Name and Installation Location!
  if (!nameToUse || strlen(nameToUse) == 0 || !locToUse ||
      strlen(locToUse) == 0) {
    Serial.println(F("[REGISTRY] ❌ Cannot approve pole: Mandatory Display "
                     "Name and Installation Location required!"));
    return false;
  }
  if (isDisplayNameDuplicate(nameToUse, pendingCopy.mac)) {
    Serial.printf("[REGISTRY] ❌ Cannot approve pole: Duplicate Display Name '%s'\n", nameToUse);
    return false;
  }

  uint16_t reusedId = 0;
  uint16_t newId = 0xFFFF;
  if (isRestoreIdPolicyReuse(pendingCopy.mac, reusedId) &&
      isPoleIdAvailableForAssignment(reusedId)) {
    newId = reusedId;
  } else {
    newId = allocateNextPoleId();
  }
  if (newId == 0xFFFF)
    return false;

  // Snapshot counts only (no giant 26 KB array backups on 8 KB/16 KB loopTask stack!)
  uint8_t activeCountBackup = activeCount;
  uint8_t pendingCountBackup = pendingCount;

  RegisteredPole &newPole = poles[activeCount++];
  memset(&newPole, 0, sizeof(RegisteredPole));
  memcpy(newPole.mac, pendingCopy.mac, 6);
  newPole.poleId = newId;
  snprintf(newPole.stringId, sizeof(newPole.stringId), "POLE_%02d", newId);
  strncpy(newPole.displayName, nameToUse, sizeof(newPole.displayName) - 1);
  strncpy(newPole.location, locToUse, sizeof(newPole.location) - 1);
  if (strlen(pendingCopy.draftArea) > 0) {
    strncpy(newPole.area, pendingCopy.draftArea, sizeof(newPole.area) - 1);
  }
  if (strlen(pendingCopy.draftLandmark) > 0) {
    strncpy(newPole.landmark, pendingCopy.draftLandmark,
            sizeof(newPole.landmark) - 1);
  }
  newPole.latitude = pendingCopy.draftLatitude;
  newPole.longitude = pendingCopy.draftLongitude;
  newPole.hasGps = pendingCopy.draftHasGps;
  strncpy(newPole.adminId, adminId ? adminId : "TELEGRAM_ADMIN",
          sizeof(newPole.adminId) - 1);

  // Initialize Feeder Names
  for (uint8_t f = 0; f < 6; f++) {
    if (strlen(pendingCopy.draftFeederNames[f]) > 0) {
      strncpy(newPole.feederNames[f], pendingCopy.draftFeederNames[f],
              sizeof(newPole.feederNames[f]) - 1);
    } else {
      snprintf(newPole.feederNames[f], sizeof(newPole.feederNames[f]),
               "Feeder %u", f + 1);
    }
  }

  newPole.status = POLE_STATUS_PENDING_ACK; // Handshake pending until confirmed over mesh
  newPole.firmwareVersion = pendingCopy.firmwareVersion;
  uint16_t priParent = MSCB_GATEWAY_NODE_ID;
  if (pendingCopy.draftSelectedParent != 0) {
    if (!isValidEligibleParent(pendingCopy.draftSelectedParent, newId)) {
      activeCount = activeCountBackup;
      memset(&poles[activeCount], 0, sizeof(RegisteredPole));
      Serial.printf("[REGISTRY] ❌ Cannot approve pole: Selected parent 0x%04X is invalid or unreachable!\n",
                    (unsigned)pendingCopy.draftSelectedParent);
      return false;
    }
    priParent = pendingCopy.draftSelectedParent;
  } else if (isValidEligibleParent(pendingCopy.requestedParent, newId)) {
    priParent = pendingCopy.requestedParent;
  } else if (isValidEligibleParent(pendingCopy.firstHopAddress, newId)) {
    priParent = pendingCopy.firstHopAddress;
  }
  newPole.primaryParent = priParent;
  newPole.backupParent = (priParent == MSCB_GATEWAY_NODE_ID) ? 0 : MSCB_GATEWAY_NODE_ID;
  if (priParent == MSCB_GATEWAY_NODE_ID) {
    newPole.rank = 1;
  } else {
    RegisteredPole* par = findPoleById(priParent);
    newPole.rank = (par && par->rank > 0 && par->rank < 254) ? (uint8_t)(par->rank + 1) : 2;
  }
  newPole.sessionToken = pendingCopy.sessionToken;
  newPole.lastReqNonce = pendingCopy.lastReqNonce;
  newPole.firstHopAddress = pendingCopy.firstHopAddress ? pendingCopy.firstHopAddress : MSCB_GATEWAY_NODE_ID;
  newPole.regResponseAttempts = 0;
  newPole.lastRegResponseMs = 0;
  newPole.regDeliveryState = 0;
  newPole.handshakeNotifiedAdmin = false;
  newPole.lastHeartbeatSeq = 0;
  newPole.lastUptimeSec = 0;
  newPole.registeredTimestamp = millis() / 1000;
  newPole.lastSeenTimestamp = newPole.registeredTimestamp;
  newPole.lastRssi = pendingCopy.rssi;
  newPole.lastSnr = pendingCopy.snr;
  newPole.feederStateMask = 0;
  newPole.auxFeedbackMask = 0;
  newPole.mcbStatusMask = 0;
  newPole.auxFeedbackValid = 0;
  newPole.mcbStatusValid = 0;
  newPole.voltageValid = MEAS_SENSOR_UNAVAILABLE;
  newPole.currentValid = MEAS_SENSOR_UNAVAILABLE;
  newPole.lastBusVoltage = NAN;
  newPole.lastCurrent = NAN;
  resetExtendedMetrologyEntry((int)activeCountBackup);

  outAssignedId = newId;

  // Remove from pending
  for (uint8_t i = pIdx; i + 1 < pendingCount; i++) {
    pending[i] = pending[i + 1];
  }
  pendingCount--;
  memset(&pending[pendingCount], 0, sizeof(PendingRegistration));

  if (!saveRegistry()) {
    // In-place O(1)-stack rollback on storage failure
    activeCount = activeCountBackup;
    memset(&poles[activeCount], 0, sizeof(RegisteredPole));
    for (uint8_t i = pendingCountBackup - 1; i > (uint8_t)pIdx; i--) {
      pending[i] = pending[i - 1];
    }
    pending[pIdx] = pendingCopy;
    pendingCount = pendingCountBackup;
    return false;
  }

  // Mark any previous detached history for this MAC as re-added only after commit succeeds
  for (uint8_t d = 0; d < detachedCount; d++) {
    if (memcmp(detachedHistory[d].mac, pendingCopy.mac, 6) == 0 && !detachedHistory[d].reAdded) {
      detachedHistory[d].reAdded = true;
      saveDetachedHistory();
    }
  }
  return true;
}

static bool equalsTrimmedCaseInsensitive(const char *a, const char *b) {
  if (!a || !b) return false;
  while (*a == ' ' || *a == '\t' || *a == '\r' || *a == '\n') a++;
  while (*b == ' ' || *b == '\t' || *b == '\r' || *b == '\n') b++;
  size_t lenA = strlen(a);
  size_t lenB = strlen(b);
  while (lenA > 0 && (a[lenA - 1] == ' ' || a[lenA - 1] == '\t' || a[lenA - 1] == '\r' || a[lenA - 1] == '\n')) lenA--;
  while (lenB > 0 && (b[lenB - 1] == ' ' || b[lenB - 1] == '\t' || b[lenB - 1] == '\r' || b[lenB - 1] == '\n')) lenB--;
  if (lenA == 0 || lenA != lenB) return false;
  for (size_t i = 0; i < lenA; i++) {
    char ca = a[i];
    char cb = b[i];
    if (ca >= 'A' && ca <= 'Z') ca = (char)(ca - 'A' + 'a');
    if (cb >= 'A' && cb <= 'Z') cb = (char)(cb - 'A' + 'a');
    if (ca != cb) return false;
  }
  return true;
}

bool GwNodeRegistry::isDisplayNameDuplicate(const char *name, const uint8_t excludeMac[6]) const {
  if (!name || strlen(name) == 0) return false;
  for (uint8_t i = 0; i < activeCount; i++) {
    if (poles[i].status != POLE_STATUS_ACTIVE &&
        poles[i].status != POLE_STATUS_PENDING_ACK) {
      continue;
    }
    if (excludeMac && memcmp(poles[i].mac, excludeMac, 6) == 0) {
      continue;
    }
    if (equalsTrimmedCaseInsensitive(poles[i].displayName, name)) {
      return true;
    }
  }
  for (uint8_t j = 0; j < pendingCount; j++) {
    if (excludeMac && memcmp(pending[j].mac, excludeMac, 6) == 0) {
      continue;
    }
    if (strlen(pending[j].draftDisplayName) > 0 &&
        equalsTrimmedCaseInsensitive(pending[j].draftDisplayName, name)) {
      return true;
    }
  }
  return false;
}

bool GwNodeRegistry::updatePoleMetadata(uint16_t poleId,
                                        const char *displayName,
                                        const char *location, const char *area,
                                        const char *landmark) {
  RegisteredPole *p = findPoleById(poleId);
  if (!p)
    return false;
  if (displayName && strlen(displayName) > 0) {
    if (isDisplayNameDuplicate(displayName, p->mac)) {
      return false;
    }
    strncpy(p->displayName, displayName, sizeof(p->displayName) - 1);
  }
  if (location && strlen(location) > 0) {
    strncpy(p->location, location, sizeof(p->location) - 1);
  }
  if (area) {
    strncpy(p->area, area, sizeof(p->area) - 1);
  }
  if (landmark) {
    strncpy(p->landmark, landmark, sizeof(p->landmark) - 1);
  }
  return saveRegistry();
}

bool GwNodeRegistry::setPoleFeederName(uint16_t poleId, uint8_t feederId,
                                       const char *name) {
  if (feederId < 1 || feederId > 6 || !name)
    return false;
  RegisteredPole *p = findPoleById(poleId);
  if (!p)
    return false;
  strncpy(p->feederNames[feederId - 1], name,
          sizeof(p->feederNames[feederId - 1]) - 1);
  p->feederNames[feederId - 1][sizeof(p->feederNames[feederId - 1]) - 1] = '\0';
  return saveRegistry();
}

const char *GwNodeRegistry::getPoleFeederName(uint16_t poleId,
                                              uint8_t feederId) const {
  if (feederId < 1 || feederId > 6)
    return "Unknown Feeder";
  for (uint8_t i = 0; i < activeCount; i++) {
    if (poles[i].poleId == poleId &&
        (poles[i].status == POLE_STATUS_ACTIVE ||
         poles[i].status == POLE_STATUS_PENDING_ACK)) {
      if (strlen(poles[i].feederNames[feederId - 1]) > 0) {
        return poles[i].feederNames[feederId - 1];
      }
      break;
    }
  }
  static char fallback[16];
  snprintf(fallback, sizeof(fallback), "Feeder %u", feederId);
  return fallback;
}

PendingRegistration *GwNodeRegistry::getPendingByMac(const uint8_t mac[6]) {
  int idx = findPendingIndex(mac);
  if (idx >= 0)
    return &pending[idx];
  return nullptr;
}

bool GwNodeRegistry::setPendingWizardName(const uint8_t mac[6],
                                          const char *name) {
  int idx = findPendingIndex(mac);
  if (idx < 0 || !name || strlen(name) == 0)
    return false;
  if (isDisplayNameDuplicate(name, mac)) {
    return false;
  }
  strncpy(pending[idx].draftDisplayName, name,
          sizeof(pending[idx].draftDisplayName) - 1);
  pending[idx].draftDisplayName[sizeof(pending[idx].draftDisplayName) - 1] =
      '\0';
  pending[idx].wizardStep = 2; // Next: Location
  return saveRegistry();
}

bool GwNodeRegistry::setPendingWizardLocation(const uint8_t mac[6],
                                              const char *loc) {
  int idx = findPendingIndex(mac);
  if (idx < 0 || !loc || strlen(loc) == 0)
    return false;
  strncpy(pending[idx].draftLocation, loc,
          sizeof(pending[idx].draftLocation) - 1);
  pending[idx].draftLocation[sizeof(pending[idx].draftLocation) - 1] = '\0';
  pending[idx].wizardStep = 3; // Next: Parent Selection / Options
  return saveRegistry();
}

bool GwNodeRegistry::setPendingWizardParent(const uint8_t mac[6],
                                            uint16_t parentId) {
  int idx = findPendingIndex(mac);
  if (idx < 0)
    return false;
  if (parentId != 0 && !isValidEligibleParent(parentId, 0))
    return false;
  pending[idx].draftSelectedParent = parentId;
  pending[idx].wizardStep = 4; // Advance to Review & Confirm
  return saveRegistry();
}

bool GwNodeRegistry::setPendingWizardAreaLandmark(const uint8_t mac[6],
                                                  const char *area,
                                                  const char *landmark) {
  int idx = findPendingIndex(mac);
  if (idx < 0)
    return false;
  if (area) {
    strncpy(pending[idx].draftArea, area, sizeof(pending[idx].draftArea) - 1);
    pending[idx].draftArea[sizeof(pending[idx].draftArea) - 1] = '\0';
  }
  if (landmark) {
    strncpy(pending[idx].draftLandmark, landmark,
            sizeof(pending[idx].draftLandmark) - 1);
    pending[idx].draftLandmark[sizeof(pending[idx].draftLandmark) - 1] = '\0';
  }
  pending[idx].wizardStep = 4; // Ready for review & approval
  return saveRegistry();
}

bool GwNodeRegistry::setPendingWizardGps(const uint8_t mac[6], float lat, float lon) {
  int idx = findPendingIndex(mac);
  if (idx < 0)
    return false;
  pending[idx].draftLatitude = lat;
  pending[idx].draftLongitude = lon;
  pending[idx].draftHasGps = true;
  return saveRegistry();
}

bool GwNodeRegistry::setPendingWizardFeederName(const uint8_t mac[6],
                                                uint8_t feederId,
                                                const char *name) {
  int idx = findPendingIndex(mac);
  if (idx < 0 || feederId < 1 || feederId > 6 || !name)
    return false;
  strncpy(pending[idx].draftFeederNames[feederId - 1], name,
          sizeof(pending[idx].draftFeederNames[feederId - 1]) - 1);
  pending[idx].draftFeederNames
      [feederId - 1][sizeof(pending[idx].draftFeederNames[feederId - 1]) - 1] =
      '\0';
  return saveRegistry();
}

bool GwNodeRegistry::rejectPending(const uint8_t mac[6]) {
  int pIdx = findPendingIndex(mac);
  if (pIdx < 0)
    return false;

  // Remove from pending
  for (uint8_t i = pIdx; i < pendingCount - 1; i++) {
    pending[i] = pending[i + 1];
  }
  pendingCount--;
  saveRegistry();
  return true;
}

#if !defined(ARDUINO)
struct SimDetachedStore {
  bool initialized;
  uint32_t magic;
  uint8_t count;
  DetachedPoleHistory items[GwNodeRegistry::GW_MAX_DETACHED_POLES];
  uint32_t crc;
};
static SimDetachedStore s_simDetached = {false, 0, 0, {}, 0};
#endif

bool GwNodeRegistry::saveDetachedHistory() {
  uint32_t crc = (detachedCount > 0)
                     ? mscbStorageCrc32((const uint8_t*)detachedHistory,
                                         detachedCount * sizeof(DetachedPoleHistory))
                     : 0xFFFFFFFFUL;
#if !defined(ARDUINO)
  s_simDetached.initialized = true;
  s_simDetached.magic = MSCB_SLOT_MAGIC;
  s_simDetached.count = detachedCount;
  memcpy(s_simDetached.items, detachedHistory, sizeof(detachedHistory));
  s_simDetached.crc = crc;
  return true;
#else
  Preferences pDet;
  if (!pDet.begin("mscb_detached", false)) return false;
  pDet.putUInt("magic", MSCB_SLOT_MAGIC);
  pDet.putUChar("cnt", detachedCount);
  bool ok = true;
  if (detachedCount > 0) {
    size_t sz = detachedCount * sizeof(DetachedPoleHistory);
    ok = (pDet.putBytes("items", detachedHistory, sz) == sz);
  }
  pDet.putUInt("crc", crc);
  pDet.end();
  return ok;
#endif
}

bool GwNodeRegistry::loadDetachedHistory() {
  memset(detachedHistory, 0, sizeof(detachedHistory));
  detachedCount = 0;
#if !defined(ARDUINO)
  if (!s_simDetached.initialized || s_simDetached.magic != MSCB_SLOT_MAGIC ||
      s_simDetached.count > GW_MAX_DETACHED_POLES) {
    return false;
  }
  if (s_simDetached.count > 0) {
    uint32_t expected = mscbStorageCrc32((const uint8_t*)s_simDetached.items,
                                          s_simDetached.count * sizeof(DetachedPoleHistory));
    if (expected != s_simDetached.crc) return false;
    detachedCount = s_simDetached.count;
    memcpy(detachedHistory, s_simDetached.items, sizeof(detachedHistory));
  }
  return true;
#else
  Preferences pDet;
  if (!pDet.begin("mscb_detached", true)) return false;
  uint32_t magic = pDet.getUInt("magic", 0);
  uint8_t cnt = pDet.getUChar("cnt", 0);
  uint32_t storedCrc = pDet.getUInt("crc", 0);
  DetachedPoleHistory temp[GW_MAX_DETACHED_POLES];
  memset(temp, 0, sizeof(temp));
  bool ok = (magic == MSCB_SLOT_MAGIC && cnt <= GW_MAX_DETACHED_POLES);
  if (ok && cnt > 0) {
    size_t sz = cnt * sizeof(DetachedPoleHistory);
    ok = (pDet.getBytes("items", temp, sz) == sz);
    if (ok) {
      ok = (mscbStorageCrc32((const uint8_t*)temp, sz) == storedCrc);
    }
  }
  pDet.end();
  if (!ok) return false;
  detachedCount = cnt;
  memcpy(detachedHistory, temp, sizeof(temp));
  return true;
#endif
}

#if !defined(ARDUINO)
struct SimFeederStateStore {
  bool initialized;
  uint32_t magic;
  uint8_t count;
  PoleFeederStateRecord items[GW_MAX_MANAGED_POLES];
  uint32_t crc;
};
static SimFeederStateStore s_simFeederStates = {false, 0, 0, {}, 0};
#endif

bool GwNodeRegistry::saveFeederStates() {
  uint32_t crc = (feederStateCount > 0)
                     ? mscbStorageCrc32((const uint8_t *)feederStates,
                                         feederStateCount * sizeof(PoleFeederStateRecord))
                     : 0xFFFFFFFFUL;
#if !defined(ARDUINO)
  s_simFeederStates.initialized = true;
  s_simFeederStates.magic = MSCB_SLOT_MAGIC;
  s_simFeederStates.count = feederStateCount;
  memcpy(s_simFeederStates.items, feederStates, sizeof(feederStates));
  s_simFeederStates.crc = crc;
  return true;
#else
#if defined(MSCB_HAS_FFAT)
  if (ffatReady) {
    const char *tmpPath = "/mscb_fdr_st.tmp";
    const char *finalPath = "/mscb_fdr_st.bin";
    File f = FFat.open(tmpPath, FILE_WRITE);
    if (f) {
      uint32_t magic = MSCB_SLOT_MAGIC;
      bool ok = (f.write((const uint8_t *)&magic, sizeof(magic)) == sizeof(magic)) &&
                (f.write(&feederStateCount, sizeof(feederStateCount)) == sizeof(feederStateCount)) &&
                (f.write((const uint8_t *)&crc, sizeof(crc)) == sizeof(crc));
      if (ok && feederStateCount > 0) {
        size_t sz = feederStateCount * sizeof(PoleFeederStateRecord);
        ok = (f.write((const uint8_t *)feederStates, sz) == sz);
      }
      f.flush();
      f.close();
      if (ok) {
        if (FFat.exists(finalPath)) FFat.remove(finalPath);
        if (FFat.rename(tmpPath, finalPath)) {
          return true;
        }
      }
      FFat.remove(tmpPath);
    }
  }
#endif
  Preferences pFdr;
  if (!pFdr.begin("mscb_fdr_st", false)) return false;
  pFdr.putUInt("magic", MSCB_SLOT_MAGIC);
  pFdr.putUChar("cnt", feederStateCount);
  bool ok = true;
  if (feederStateCount > 0) {
    size_t sz = feederStateCount * sizeof(PoleFeederStateRecord);
    ok = (pFdr.putBytes("items", feederStates, sz) == sz);
  }
  pFdr.putUInt("crc", crc);
  pFdr.end();
  return ok;
#endif
}

bool GwNodeRegistry::loadFeederStates() {
  memset(feederStates, 0, sizeof(feederStates));
  feederStateCount = 0;
#if !defined(ARDUINO)
  if (!s_simFeederStates.initialized || s_simFeederStates.magic != MSCB_SLOT_MAGIC ||
      s_simFeederStates.count > GW_MAX_MANAGED_POLES) {
    return false;
  }
  if (s_simFeederStates.count > 0) {
    uint32_t expected = mscbStorageCrc32((const uint8_t *)s_simFeederStates.items,
                                          s_simFeederStates.count * sizeof(PoleFeederStateRecord));
    if (expected != s_simFeederStates.crc) return false;
    feederStateCount = s_simFeederStates.count;
    memcpy(feederStates, s_simFeederStates.items, sizeof(feederStates));
  }
  return true;
#else
#if defined(MSCB_HAS_FFAT)
  if (ffatReady && FFat.exists("/mscb_fdr_st.bin")) {
    File f = FFat.open("/mscb_fdr_st.bin", FILE_READ);
    if (f) {
      uint32_t magic = 0, storedCrc = 0;
      uint8_t cnt = 0;
      bool ok = (f.read((uint8_t *)&magic, sizeof(magic)) == sizeof(magic)) &&
                (f.read(&cnt, sizeof(cnt)) == sizeof(cnt)) &&
                (f.read((uint8_t *)&storedCrc, sizeof(storedCrc)) == sizeof(storedCrc)) &&
                (magic == MSCB_SLOT_MAGIC && cnt <= GW_MAX_MANAGED_POLES);
      if (ok && cnt > 0) {
        size_t sz = cnt * sizeof(PoleFeederStateRecord);
        ok = (f.read((uint8_t *)feederStates, sz) == sz);
        if (ok) {
          ok = (mscbStorageCrc32((const uint8_t *)feederStates, sz) == storedCrc);
        }
      }
      f.close();
      if (ok) {
        feederStateCount = cnt;
        return true;
      }
      memset(feederStates, 0, sizeof(feederStates));
    }
  }
#endif
  Preferences pFdr;
  if (!pFdr.begin("mscb_fdr_st", true)) return false;
  uint32_t magic = pFdr.getUInt("magic", 0);
  uint8_t cnt = pFdr.getUChar("cnt", 0);
  uint32_t storedCrc = pFdr.getUInt("crc", 0);
  bool ok = (magic == MSCB_SLOT_MAGIC && cnt <= GW_MAX_MANAGED_POLES);
  if (ok && cnt > 0) {
    size_t sz = cnt * sizeof(PoleFeederStateRecord);
    ok = (pFdr.getBytes("items", feederStates, sz) == sz);
    if (ok) {
      ok = (mscbStorageCrc32((const uint8_t *)feederStates, sz) == storedCrc);
    }
  }
  pFdr.end();
  if (!ok) {
    memset(feederStates, 0, sizeof(feederStates));
    return false;
  }
  feederStateCount = cnt;
  return true;
#endif
}

bool GwNodeRegistry::setFeederStatus(uint16_t poleId, uint8_t feederId,
                                     FeederLifecycleStatus status, bool pendingAck) {
  if (feederId < 1 || feederId > MSCB_FEEDERS_PER_POLE) return false;
  RegisteredPole *pole = findPoleById(poleId);
  if (!pole) return false;

  int idx = -1;
  for (uint8_t i = 0; i < feederStateCount; i++) {
    if (memcmp(feederStates[i].mac, pole->mac, 6) == 0 ||
        feederStates[i].poleId == poleId) {
      idx = (int)i;
      break;
    }
  }
  if (idx < 0) {
    if (feederStateCount >= GW_MAX_MANAGED_POLES) return false;
    idx = (int)feederStateCount++;
    memset(&feederStates[idx], 0, sizeof(PoleFeederStateRecord));
  }
  memcpy(feederStates[idx].mac, pole->mac, 6);
  feederStates[idx].poleId = poleId;
  feederStates[idx].status[feederId - 1] = (uint8_t)status;
  if (pendingAck) {
    feederStates[idx].pendingSyncMask |= (uint8_t)(1U << (feederId - 1));
  } else {
    feederStates[idx].pendingSyncMask &= (uint8_t)~(1U << (feederId - 1));
  }
  if (status != FEEDER_STATUS_ACTIVE) {
    pole->feederStateMask &= (uint8_t)~(1U << (feederId - 1));
  }
  return saveFeederStates();
}

FeederLifecycleStatus GwNodeRegistry::getFeederStatus(uint16_t poleId, uint8_t feederId) const {
  if (feederId < 1 || feederId > MSCB_FEEDERS_PER_POLE) return FEEDER_STATUS_ACTIVE;
  const RegisteredPole *pole = nullptr;
  for (uint8_t i = 0; i < activeCount; i++) {
    if (poles[i].poleId == poleId && poles[i].status != POLE_STATUS_REVOKED) {
      pole = &poles[i];
      break;
    }
  }
  if (!pole) return FEEDER_STATUS_ACTIVE;
  for (uint8_t i = 0; i < feederStateCount; i++) {
    if (memcmp(feederStates[i].mac, pole->mac, 6) == 0 ||
        feederStates[i].poleId == poleId) {
      uint8_t st = feederStates[i].status[feederId - 1];
      if (st <= FEEDER_STATUS_REMOVED) return (FeederLifecycleStatus)st;
      return FEEDER_STATUS_ACTIVE;
    }
  }
  return FEEDER_STATUS_ACTIVE;
}

uint8_t GwNodeRegistry::getFeederDisabledMask(uint16_t poleId) const {
  uint8_t mask = 0;
  for (uint8_t f = 1; f <= MSCB_FEEDERS_PER_POLE; f++) {
    if (getFeederStatus(poleId, f) != FEEDER_STATUS_ACTIVE) {
      mask |= (uint8_t)(1U << (f - 1));
    }
  }
  return mask;
}

uint8_t GwNodeRegistry::getFeederRemovedMask(uint16_t poleId) const {
  uint8_t mask = 0;
  for (uint8_t f = 1; f <= MSCB_FEEDERS_PER_POLE; f++) {
    if (getFeederStatus(poleId, f) == FEEDER_STATUS_REMOVED) {
      mask |= (uint8_t)(1U << (f - 1));
    }
  }
  return mask;
}

bool GwNodeRegistry::isFeederControllable(uint16_t poleId, uint8_t feederId) const {
  if (feederId < 1 || feederId > MSCB_FEEDERS_PER_POLE) return false;
  return (getFeederStatus(poleId, feederId) == FEEDER_STATUS_ACTIVE);
}

void GwNodeRegistry::confirmFeederStatusAck(uint16_t poleId, uint8_t feederId, bool success) {
  if (feederId < 1 || feederId > MSCB_FEEDERS_PER_POLE) return;
  for (uint8_t i = 0; i < feederStateCount; i++) {
    if (feederStates[i].poleId == poleId) {
      feederStates[i].pendingSyncMask &= (uint8_t)~(1U << (feederId - 1));
      if (success && feederStates[i].status[feederId - 1] != FEEDER_STATUS_ACTIVE) {
        RegisteredPole *pole = findPoleById(poleId);
        if (pole) {
          pole->feederStateMask &= (uint8_t)~(1U << (feederId - 1));
        }
      }
      saveFeederStates();
      return;
    }
  }
}

void GwNodeRegistry::clearFeederStatesForPole(uint16_t poleId, const uint8_t mac[6]) {
  bool changed = false;
  for (int i = (int)feederStateCount - 1; i >= 0; i--) {
    bool match = (poleId != 0 && feederStates[i].poleId == poleId) ||
                 (mac && memcmp(feederStates[i].mac, mac, 6) == 0);
    if (match) {
      for (uint8_t j = (uint8_t)i; j + 1 < feederStateCount; j++) {
        feederStates[j] = feederStates[j + 1];
      }
      feederStateCount--;
      memset(&feederStates[feederStateCount], 0, sizeof(PoleFeederStateRecord));
      changed = true;
    }
  }
  if (changed) saveFeederStates();
}

const DetachedPoleHistory* GwNodeRegistry::getDetachedByIndex(uint8_t idx) const {
  if (idx >= detachedCount) return nullptr;
  return &detachedHistory[idx];
}

const DetachedPoleHistory* GwNodeRegistry::findDetachedByMac(const uint8_t mac[6]) const {
  if (!mac) return nullptr;
  for (int i = (int)detachedCount - 1; i >= 0; i--) {
    if (memcmp(detachedHistory[i].mac, mac, 6) == 0) {
      return &detachedHistory[i];
    }
  }
  return nullptr;
}

PoleDeleteResult GwNodeRegistry::removePoleTemporarily(uint16_t poleId, const char* adminId,
                                                       const char* reason,
                                                       uint16_t* outFormerFirstHop,
                                                       uint16_t* outFormerParent,
                                                       uint8_t outFormerMac[6]) {
  int targetIdx = -1;
  for (uint8_t i = 0; i < activeCount; i++) {
    if (poles[i].poleId == poleId &&
        (poles[i].status == POLE_STATUS_ACTIVE ||
         poles[i].status == POLE_STATUS_PENDING_ACK)) {
      targetIdx = (int)i;
      break;
    }
  }
  if (targetIdx < 0) return DELETE_ERR_POLE_NOT_FOUND;

  RegisteredPole removedCopy = poles[targetIdx];
  if (outFormerFirstHop) *outFormerFirstHop = removedCopy.firstHopAddress;
  if (outFormerParent) *outFormerParent = removedCopy.primaryParent;
  if (outFormerMac) memcpy(outFormerMac, removedCopy.mac, 6);

  int slot = -1;
  for (uint8_t i = 0; i < detachedCount; i++) {
    if (memcmp(detachedHistory[i].mac, removedCopy.mac, 6) == 0) {
      slot = (int)i;
      break;
    }
  }
  if (slot < 0) {
    if (detachedCount < GW_MAX_DETACHED_POLES) {
      slot = (int)detachedCount++;
    } else {
      for (uint8_t i = 0; i + 1 < detachedCount; i++) {
        detachedHistory[i] = detachedHistory[i + 1];
      }
      slot = (int)(detachedCount - 1);
    }
  }
  DetachedPoleHistory &d = detachedHistory[slot];
  memset(&d, 0, sizeof(d));
  memcpy(d.mac, removedCopy.mac, 6);
  d.formerPoleId = removedCopy.poleId;
  strncpy(d.formerStringId, removedCopy.stringId, sizeof(d.formerStringId) - 1);
  strncpy(d.displayName, removedCopy.displayName, sizeof(d.displayName) - 1);
  strncpy(d.location, removedCopy.location, sizeof(d.location) - 1);
  strncpy(d.area, removedCopy.area, sizeof(d.area) - 1);
  strncpy(d.landmark, removedCopy.landmark, sizeof(d.landmark) - 1);
  d.latitude = removedCopy.latitude;
  d.longitude = removedCopy.longitude;
  d.hasGps = removedCopy.hasGps;
  memcpy(d.feederNames, removedCopy.feederNames, sizeof(d.feederNames));
  strncpy(d.removedBy, adminId ? adminId : "TELEGRAM_ADMIN", sizeof(d.removedBy) - 1);
  strncpy(d.reason, reason ? reason : "ADMIN_TEMP_REMOVE", sizeof(d.reason) - 1);
  d.removedTimestamp = millis() / 1000UL;
  d.detachStatus = DETACH_DELIVERY_PENDING;
  d.sessionToken = removedCopy.sessionToken;
  d.reAdded = false;

  std::unique_ptr<RegisteredPole[]> polesBackup(
      new (std::nothrow) RegisteredPole[GW_MAX_MANAGED_POLES]);
  if (!polesBackup) {
    return DELETE_ERR_REGISTRY_SAVE_FAILED;
  }
  uint8_t activeCountBackup = activeCount;
  memcpy(polesBackup.get(), poles, sizeof(poles));

  for (uint8_t i = 0; i < activeCount; i++) {
    if (i == (uint8_t)targetIdx) continue;
    if (poles[i].primaryParent == poleId) {
      poles[i].primaryParent = (removedCopy.primaryParent != 0 && removedCopy.primaryParent != poleId)
                                   ? removedCopy.primaryParent
                                   : MSCB_GATEWAY_NODE_ID;
      poles[i].rank = (poles[i].primaryParent == MSCB_GATEWAY_NODE_ID) ? 1 : poles[i].rank;
    }
    if (poles[i].backupParent == poleId) {
      poles[i].backupParent = MSCB_GATEWAY_NODE_ID;
    }
  }

  for (uint8_t i = (uint8_t)targetIdx; i + 1 < activeCount; i++) {
    poles[i] = poles[i + 1];
  }
  activeCount--;
  memset(&poles[activeCount], 0, sizeof(RegisteredPole));

  if (!saveRegistry()) {
    memcpy(poles, polesBackup.get(), sizeof(poles));
    activeCount = activeCountBackup;
    return DELETE_ERR_REGISTRY_SAVE_FAILED;
  }
  saveDetachedHistory();
  clearFeederStatesForPole(poleId, removedCopy.mac);

  Serial.printf("[REGISTRY] 🔄 Pole 0x%04X temporarily detached (NOT blacklisted). Re-enrolment permitted.\n", poleId);
  return DELETE_SUCCESS;
}

void GwNodeRegistry::confirmDetachDelivery(const uint8_t mac[6], uint16_t poleId) {
  bool changed = false;
  for (uint8_t i = 0; i < detachedCount; i++) {
    if ((mac && memcmp(detachedHistory[i].mac, mac, 6) == 0) ||
        (poleId != 0 && detachedHistory[i].formerPoleId == poleId)) {
      detachedHistory[i].detachStatus = DETACH_DELIVERY_CONFIRMED;
      changed = true;
    }
  }
  if (changed) saveDetachedHistory();
}

PoleDeleteResult GwNodeRegistry::deleteAndRevokePoleEx(uint16_t poleId,
                                                       const char *adminId,
                                                       const char *reason) {
  int targetIdx = -1;
  for (uint8_t i = 0; i < activeCount; i++) {
    if (poles[i].poleId == poleId &&
        (poles[i].status == POLE_STATUS_ACTIVE ||
         poles[i].status == POLE_STATUS_PENDING_ACK)) {
      targetIdx = i;
      break;
    }
  }
  if (targetIdx < 0)
    return DELETE_ERR_POLE_NOT_FOUND;

  if (isMacRevoked(poles[targetIdx].mac)) {
    return DELETE_ERR_ALREADY_REVOKED;
  }

  if (revokedCount >= MSCB_MAX_REVOCATION_RECORDS) {
    Serial.println(F(
        "[REGISTRY] ❌ Revocation list full! Rejecting pole deletion safely."));
    return DELETE_ERR_REVOCATION_FULL;
  }

  std::unique_ptr<RegistrySlotScratch> backup(new (std::nothrow) RegistrySlotScratch());
  if (!backup) {
    Serial.println(F("[REGISTRY] ❌ Scratch heap allocation failed during pole deletion."));
    return DELETE_ERR_REGISTRY_SAVE_FAILED;
  }
  uint8_t activeCountBackup = activeCount;
  uint8_t revokedCountBackup = revokedCount;
  memcpy(backup->poles, poles, sizeof(poles));
  memcpy(backup->revoked, revoked, sizeof(revoked));

  RegisteredPole revokedSnapshot = poles[targetIdx];
  revokedSnapshot.status = POLE_STATUS_REVOKED;

  PermanentRevocationRecord &r = revoked[revokedCount++];
  memset(&r, 0, sizeof(PermanentRevocationRecord));
  char macHex[13];
  snprintf(macHex, sizeof(macHex), "%02X%02X%02X%02X%02X%02X",
           revokedSnapshot.mac[0], revokedSnapshot.mac[1],
           revokedSnapshot.mac[2], revokedSnapshot.mac[3],
           revokedSnapshot.mac[4], revokedSnapshot.mac[5]);
  strncpy(r.hwId, macHex, sizeof(r.hwId) - 1);
  r.hwId[sizeof(r.hwId) - 1] = '\0';
  strncpy(r.logicalId, revokedSnapshot.stringId, sizeof(r.logicalId) - 1);
  r.logicalId[sizeof(r.logicalId) - 1] = '\0';
  snprintf(r.txId, sizeof(r.txId), "TX_REV_%04X_%lu", poleId,
           (unsigned long)(millis() / 1000));
  strncpy(r.reason, reason ? reason : "ADMIN_REVOKED", sizeof(r.reason) - 1);
  r.reason[sizeof(r.reason) - 1] = '\0';
  strncpy(r.adminId, adminId ? adminId : "TELEGRAM_ADMIN",
          sizeof(r.adminId) - 1);
  r.adminId[sizeof(r.adminId) - 1] = '\0';
  r.timestamp = millis() / 1000;
  r.deliveryStatus = REVOKE_DELIVERY_PENDING;
  r.formerPoleId = poleId;
  r.restoreStatus = RESTORE_STATUS_NONE;
  r.restoreIdentityPolicy = RESTORE_POLICY_ALLOCATE_NEW_ID;
  r.restoreSessionToken = 0;
  r.restoreChallengeNonce = 0;
  r.restoreRequestedEpoch = 0;
  r.restoreExpiryEpoch = 0;
  r.revokeRetries = 0;
  r.crc32 = calculateRevocationCrc(r);

  // Migrate any multi-hop children off the deleted pole BEFORE removing it
  for (uint8_t i = 0; i < activeCount; i++) {
    if (i == (uint8_t)targetIdx) continue;
    if (poles[i].primaryParent == poleId) {
      poles[i].primaryParent =
          (revokedSnapshot.primaryParent != 0 && revokedSnapshot.primaryParent != poleId)
              ? revokedSnapshot.primaryParent
              : MSCB_GATEWAY_NODE_ID;
      poles[i].rank = (poles[i].primaryParent == MSCB_GATEWAY_NODE_ID) ? 1 : poles[i].rank;
    }
    if (poles[i].backupParent == poleId) {
      poles[i].backupParent = MSCB_GATEWAY_NODE_ID;
    }
  }

  // Immediately remove revoked pole from active poles[] so activeCount and UI stay accurate
  for (uint8_t i = (uint8_t)targetIdx; i + 1 < activeCount; i++) {
    poles[i] = poles[i + 1];
  }
  activeCount--;
  memset(&poles[activeCount], 0, sizeof(RegisteredPole));

  if (!saveRegistry()) {
    Serial.println(F("[REGISTRY] ❌ saveRegistry() failed! Rolling back delete "
                     "transaction."));
    memcpy(poles, backup->poles, sizeof(poles));
    activeCount = activeCountBackup;
    memcpy(revoked, backup->revoked, sizeof(revoked));
    revokedCount = revokedCountBackup;
    return DELETE_ERR_REGISTRY_SAVE_FAILED;
  }

  // Preserve transient first-hop/parent routing snapshot until REVOKE_ACK or UNREACHABLE
  storePendingRevokeRoute(revokedSnapshot);
  clearFeederStatesForPole(poleId, revokedSnapshot.mac);

  Serial.printf(
      "[REGISTRY] ✅ Pole 0x%04X (MAC %s) revoked & removed from active list (revoke delivery pending).\n",
      poleId, macHex);
  return DELETE_SUCCESS;
}

void GwNodeRegistry::markRevokeSent(const uint8_t mac[6], uint16_t poleId) {
  char macHex[13] = {0};
  if (mac) snprintf(macHex, sizeof(macHex), "%02X%02X%02X%02X%02X%02X", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
  for (uint8_t i = 0; i < revokedCount; i++) {
    bool match = (mac && strncmp(revoked[i].hwId, macHex, 12) == 0) ||
                 (poleId != 0 && revoked[i].formerPoleId == poleId);
    if (match && (revoked[i].deliveryStatus == REVOKE_DELIVERY_PENDING ||
                  revoked[i].deliveryStatus == REVOKE_DELIVERY_SENT)) {
      revoked[i].deliveryStatus = REVOKE_DELIVERY_SENT;
      revoked[i].revokeRetries++;
      revoked[i].crc32 = calculateRevocationCrc(revoked[i]);
      saveRegistry();
      return;
    }
  }
}

void GwNodeRegistry::markRevokeUnreachable(const uint8_t mac[6], uint16_t poleId) {
  char macHex[13] = {0};
  if (mac) snprintf(macHex, sizeof(macHex), "%02X%02X%02X%02X%02X%02X", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
  clearPendingRevokeRoute(mac, poleId);
  bool modifiedPoles = false;
  for (int i = (int)activeCount - 1; i >= 0; i--) {
    bool match = (poleId != 0 && poles[i].poleId == poleId) ||
                 (mac && memcmp(poles[i].mac, mac, 6) == 0);
    if (match && poles[i].status == POLE_STATUS_REVOKED) {
      for (uint8_t j = (uint8_t)i; j + 1 < activeCount; j++) poles[j] = poles[j + 1];
      activeCount--;
      memset(&poles[activeCount], 0, sizeof(RegisteredPole));
      modifiedPoles = true;
    }
  }
  for (uint8_t i = 0; i < revokedCount; i++) {
    bool match = (mac && strncmp(revoked[i].hwId, macHex, 12) == 0) ||
                 (poleId != 0 && revoked[i].formerPoleId == poleId);
    if (match && (revoked[i].deliveryStatus == REVOKE_DELIVERY_PENDING ||
                  revoked[i].deliveryStatus == REVOKE_DELIVERY_SENT)) {
      revoked[i].deliveryStatus = REVOKE_DELIVERY_UNREACHABLE;
      revoked[i].crc32 = calculateRevocationCrc(revoked[i]);
      saveRegistry();
      return;
    }
  }
  if (modifiedPoles) saveRegistry();
}

bool GwNodeRegistry::deleteAndRevokePole(uint16_t poleId, const char *adminId,
                                         const char *reason) {
  return (deleteAndRevokePoleEx(poleId, adminId, reason) == DELETE_SUCCESS);
}

static uint32_t mscbGenerateRestoreRandom32(const uint8_t mac[6], uint32_t salt) {
  static uint32_t s_counter = 0;
  s_counter++;
  uint32_t v = ((uint32_t)mac[2] << 24) ^ ((uint32_t)mac[3] << 16) ^
               ((uint32_t)mac[4] << 8) ^ (uint32_t)mac[5] ^
               ((uint32_t)millis() * 2654435761UL) ^ (s_counter * 0x9E3779B9UL) ^ salt;
#if defined(ARDUINO) && defined(ESP32)
  v ^= esp_random();
#endif
  return (v == 0) ? (0x5A000001UL + s_counter) : v;
}

bool GwNodeRegistry::initiatePoleRestore(const uint8_t mac[6], const char *adminId,
                                         const char *reason,
                                         GwRestoreIdentityPolicy idPolicy,
                                         uint32_t ttlSec,
                                         uint32_t nowEpochOverride) {
  if (!mac) return false;
  char macHex[13];
  snprintf(macHex, sizeof(macHex), "%02X%02X%02X%02X%02X%02X",
           mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

  int targetIdx = -1;
  for (uint8_t i = 0; i < revokedCount; i++) {
    if (strncmp(revoked[i].hwId, macHex, 12) == 0 &&
        revoked[i].deliveryStatus != REVOKE_STATUS_UNREVOKED) {
      targetIdx = (int)i;
      break;
    }
  }
  if (targetIdx < 0) return false;

  uint32_t nowEp = (nowEpochOverride > 0) ? nowEpochOverride : (uint32_t)(millis() / 1000UL);
  if (ttlSec == 0) ttlSec = 300;

  revoked[targetIdx].deliveryStatus = REVOKE_RESTORE_PENDING;
  revoked[targetIdx].restoreStatus = RESTORE_STATUS_PENDING_REAPPEAR;
  revoked[targetIdx].restoreIdentityPolicy = (uint8_t)idPolicy;
  revoked[targetIdx].restoreSessionToken = mscbGenerateRestoreRandom32(mac, 0x13572468UL);
  revoked[targetIdx].restoreChallengeNonce = mscbGenerateRestoreRandom32(mac, 0x2468ACE1UL);
  revoked[targetIdx].restoreRequestedEpoch = nowEp;
  revoked[targetIdx].restoreExpiryEpoch = nowEp + ttlSec;
  strncpy(revoked[targetIdx].unrevokeAdmin, adminId ? adminId : "TELEGRAM_ADMIN",
          sizeof(revoked[targetIdx].unrevokeAdmin) - 1);
  revoked[targetIdx].unrevokeAdmin[sizeof(revoked[targetIdx].unrevokeAdmin) - 1] = '\0';
  strncpy(revoked[targetIdx].unrevokeReason, reason ? reason : "ADMIN_RESTORE_AUTHORIZED",
          sizeof(revoked[targetIdx].unrevokeReason) - 1);
  revoked[targetIdx].unrevokeReason[sizeof(revoked[targetIdx].unrevokeReason) - 1] = '\0';
  revoked[targetIdx].crc32 = calculateRevocationCrc(revoked[targetIdx]);

  return saveRegistry();
}

bool GwNodeRegistry::setRestoreIdentityPolicy(const uint8_t mac[6], GwRestoreIdentityPolicy policy) {
  if (!mac) return false;
  char macHex[13];
  snprintf(macHex, sizeof(macHex), "%02X%02X%02X%02X%02X%02X",
           mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
  for (uint8_t i = 0; i < revokedCount; i++) {
    if (strncmp(revoked[i].hwId, macHex, 12) == 0 &&
        revoked[i].deliveryStatus == REVOKE_RESTORE_PENDING) {
      revoked[i].restoreIdentityPolicy = (uint8_t)policy;
      revoked[i].crc32 = calculateRevocationCrc(revoked[i]);
      return saveRegistry();
    }
  }
  return false;
}

bool GwNodeRegistry::markRestoreChallengeSent(const uint8_t mac[6], uint32_t nowEpoch) {
  if (!mac) return false;
  char macHex[13];
  snprintf(macHex, sizeof(macHex), "%02X%02X%02X%02X%02X%02X",
           mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
  for (uint8_t i = 0; i < revokedCount; i++) {
    if (strncmp(revoked[i].hwId, macHex, 12) == 0 &&
        revoked[i].deliveryStatus == REVOKE_RESTORE_PENDING) {
      if (revoked[i].restoreExpiryEpoch > 0 && nowEpoch > revoked[i].restoreExpiryEpoch) {
        revoked[i].restoreStatus = RESTORE_STATUS_EXPIRED;
        revoked[i].crc32 = calculateRevocationCrc(revoked[i]);
        saveRegistry();
        return false;
      }
      revoked[i].restoreStatus = RESTORE_STATUS_CHALLENGE_SENT;
      revoked[i].crc32 = calculateRevocationCrc(revoked[i]);
      return saveRegistry();
    }
  }
  return false;
}

bool GwNodeRegistry::completePoleRestore(const uint8_t mac[6], uint32_t sessTok,
                                         uint32_t challengeNonce, uint32_t nowEpoch,
                                         GwRestoreIdentityPolicy &outPolicy,
                                         uint16_t &outFormerId) {
  if (!mac || sessTok == 0 || challengeNonce == 0) return false;
  char macHex[13];
  snprintf(macHex, sizeof(macHex), "%02X%02X%02X%02X%02X%02X",
           mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

  for (uint8_t i = 0; i < revokedCount; i++) {
    if (strncmp(revoked[i].hwId, macHex, 12) == 0 &&
        revoked[i].deliveryStatus == REVOKE_RESTORE_PENDING) {
      if (revoked[i].restoreSessionToken != sessTok ||
          revoked[i].restoreChallengeNonce != challengeNonce) {
        revoked[i].restoreStatus = RESTORE_STATUS_REJECTED;
        revoked[i].crc32 = calculateRevocationCrc(revoked[i]);
        saveRegistry();
        return false;
      }
      if (revoked[i].restoreExpiryEpoch > 0 && nowEpoch > revoked[i].restoreExpiryEpoch) {
        revoked[i].restoreStatus = RESTORE_STATUS_EXPIRED;
        revoked[i].restoreChallengeNonce = 0;
        revoked[i].crc32 = calculateRevocationCrc(revoked[i]);
        saveRegistry();
        return false;
      }
      outPolicy = (GwRestoreIdentityPolicy)revoked[i].restoreIdentityPolicy;
      outFormerId = revoked[i].formerPoleId;
      revoked[i].deliveryStatus = REVOKE_STATUS_UNREVOKED;
      revoked[i].restoreStatus = RESTORE_STATUS_AUTHENTICATED;
      revoked[i].unrevokeTimestamp = (nowEpoch > 0) ? nowEpoch : (millis() / 1000UL);
      revoked[i].restoreChallengeNonce = 0;
      revoked[i].crc32 = calculateRevocationCrc(revoked[i]);
      resetRevokedIncidentDeduplication(mac);
      return saveRegistry();
    }
  }
  return false;
}

uint8_t GwNodeRegistry::getPendingRestoreCount() const {
  uint8_t cnt = 0;
  for (uint8_t i = 0; i < revokedCount; i++) {
    if (revoked[i].deliveryStatus == REVOKE_RESTORE_PENDING) {
      cnt++;
    }
  }
  return cnt;
}

void GwNodeRegistry::getLastJoinRejectInfo(uint8_t outMac[6], char* outReason, size_t maxLen, uint32_t &outTs) const {
  if (outMac) memcpy(outMac, lastRejectedMac, 6);
  if (outReason && maxLen > 0) {
    strncpy(outReason, lastRejectedReason, maxLen - 1);
    outReason[maxLen - 1] = '\0';
  }
  outTs = lastRejectedTimestamp;
}

bool GwNodeRegistry::unrevokePole(const uint8_t mac[6], const char *adminId,
                                  const char *reason) {
  if (!mac)
    return false;
  char macHex[13];
  snprintf(macHex, sizeof(macHex), "%02X%02X%02X%02X%02X%02X", mac[0], mac[1],
           mac[2], mac[3], mac[4], mac[5]);

  int targetIdx = -1;
  for (uint8_t i = 0; i < revokedCount; i++) {
    if (strncmp(revoked[i].hwId, macHex, 12) == 0 &&
        revoked[i].deliveryStatus != REVOKE_STATUS_UNREVOKED) {
      targetIdx = i;
      break;
    }
  }
  if (targetIdx < 0)
    return false;

  // O(1) stack backup for rollback
  PermanentRevocationRecord revokedEntryBackup = revoked[targetIdx];

  // Retain record in audit trail: mark un-revoked with admin, reason, timestamp
  revoked[targetIdx].deliveryStatus = REVOKE_STATUS_UNREVOKED;
  revoked[targetIdx].restoreStatus = RESTORE_STATUS_AUTHENTICATED;
  revoked[targetIdx].restoreChallengeNonce = 0;
  revoked[targetIdx].unrevokeTimestamp = millis() / 1000;
  strncpy(revoked[targetIdx].unrevokeAdmin, adminId ? adminId : "ADMIN",
          sizeof(revoked[targetIdx].unrevokeAdmin) - 1);
  revoked[targetIdx].unrevokeAdmin[sizeof(revoked[targetIdx].unrevokeAdmin) - 1] = '\0';
  strncpy(revoked[targetIdx].unrevokeReason, reason ? reason : "ADMIN_REAUTHORIZED",
          sizeof(revoked[targetIdx].unrevokeReason) - 1);
  revoked[targetIdx].unrevokeReason[sizeof(revoked[targetIdx].unrevokeReason) - 1] = '\0';
  revoked[targetIdx].crc32 = calculateRevocationCrc(revoked[targetIdx]);

  if (!saveRegistry()) {
    // Rollback
    revoked[targetIdx] = revokedEntryBackup;
    return false;
  }

  clearPendingRevokeRoute(mac, 0);

  Serial.printf(
      "[REGISTRY] ✅ MAC %s successfully un-revoked / re-authorized by %s.\n",
      macHex, adminId ? adminId : "ADMIN");
  return true;
}

void GwNodeRegistry::confirmPoleHandshake(uint16_t poleId) {
  for (uint8_t i = 0; i < activeCount; i++) {
    if (poles[i].poleId == poleId && poles[i].status == POLE_STATUS_PENDING_ACK) {
      poles[i].status = POLE_STATUS_ACTIVE;
      poles[i].regDeliveryState = 3; // HANDSHAKE_CONFIRMED
      poles[i].handshakeNotifiedAdmin = false;
      Serial.printf("[REGISTRY] 🤝 Pole 0x%04X handshake confirmed -> POLE_STATUS_ACTIVE\n", poleId);
      saveRegistry();
      break;
    }
  }
}

void GwNodeRegistry::confirmRevokeDelivery(const uint8_t mac[6], uint16_t poleId) {
  char macHex[13] = {0};
  if (mac) {
    snprintf(macHex, sizeof(macHex), "%02X%02X%02X%02X%02X%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
  }

  char polePrefix[16] = {0};
  if (poleId != 0) {
    snprintf(polePrefix, sizeof(polePrefix), "TX_REV_%04X", poleId);
  }

  clearPendingRevokeRoute(mac, poleId);

  // Update revocation delivery status to confirmed
  bool revUpdated = false;
  for (uint8_t i = 0; i < revokedCount; i++) {
    if (revoked[i].deliveryStatus == REVOKE_STATUS_UNREVOKED) continue;
    if ((mac && strncmp(revoked[i].hwId, macHex, 12) == 0) ||
        (poleId != 0 && (revoked[i].formerPoleId == poleId ||
                         strstr(revoked[i].txId, polePrefix) != nullptr))) {
      revoked[i].deliveryStatus = REVOKE_DELIVERY_CONFIRMED;
      revoked[i].crc32 = calculateRevocationCrc(revoked[i]);
      revUpdated = true;
      break;
    }
  }

  // Remove any residual pole slot (backward compatibility) from poles array
  int targetIdx = -1;
  for (uint8_t i = 0; i < activeCount; i++) {
    if ((poleId != 0 && poles[i].poleId == poleId) ||
        (mac && memcmp(poles[i].mac, mac, 6) == 0)) {
      if (poles[i].status == POLE_STATUS_REVOKED) {
        targetIdx = i;
        break;
      }
    }
  }

  if (targetIdx >= 0) {
    for (uint8_t i = targetIdx; i < activeCount - 1; i++) {
      poles[i] = poles[i + 1];
    }
    activeCount--;
    memset(&poles[activeCount], 0, sizeof(RegisteredPole));
    Serial.printf("[REGISTRY] 🏁 Revocation delivery confirmed. Removed residual pole 0x%04X from active routing.\n", poleId);
    saveRegistry();
  } else if (revUpdated) {
    Serial.printf("[REGISTRY] 🏁 Revocation delivery confirmed for pole 0x%04X.\n", poleId);
    saveRegistry();
  }
}

void GwNodeRegistry::updateNodeTelemetry(uint16_t poleId, uint16_t priParent,
                                         uint16_t bkpParent, uint8_t rank,
                                         uint8_t feederMask, uint8_t auxMask,
                                         uint8_t mcbMask, float busVolt,
                                         float current, int16_t rssi,
                                         int8_t snr,
                                         uint8_t auxValid, uint8_t mcbValid) {
  RegisteredPole *pole = findPoleById(poleId);
  if (!pole)
    return;

  pole->lastSeenTimestamp = millis() / 1000;
  int idx = (int)(pole - poles);
  bool parentUpdated = false;

  if (priParent != 0) {
    bool blockedByAdminLock = false;
    if (idx >= 0 && idx < GW_MAX_MANAGED_POLES && authorizedParentTarget[idx] != 0) {
      if (priParent == authorizedParentTarget[idx]) {
        authorizedParentTarget[idx] = 0;
        authorizedRejectedOldParent[idx] = 0;
      } else if (priParent == authorizedRejectedOldParent[idx]) {
        blockedByAdminLock = true;
      }
    }

    if (!blockedByAdminLock &&
        isValidEligibleParent(priParent, poleId) &&
        !wouldCreateTopologyCycle(poleId, priParent)) {
      uint8_t calcRank = 1;
      if (priParent != MSCB_GATEWAY_NODE_ID) {
        const RegisteredPole *par = findActivePoleById(priParent);
        calcRank = (par && par->rank < 254) ? (uint8_t)(par->rank + 1) : 2;
      }
      if ((uint16_t)calcRank + (uint16_t)getSubtreeMaxDepth(poleId) <= MSCB_DEFAULT_MAX_HOPS) {
        if (pole->primaryParent != priParent) {
          pole->primaryParent = priParent;
          parentUpdated = true;
        }
        pole->rank = (rank != 0 && rank == calcRank) ? rank : calcRank;
      }
    } else if (priParent != pole->primaryParent) {
      Serial.printf("[REGISTRY] ⚠️ Ignored invalid/unauthorized parent update 0x%04X -> 0x%04X for Pole 0x%04X\n",
                    (unsigned)pole->primaryParent, (unsigned)priParent, (unsigned)poleId);
    }
  } else if (rank != 0 && pole->rank == 0) {
    pole->rank = rank;
  }

  if (bkpParent != 0) {
    if (bkpParent != pole->primaryParent &&
        bkpParent != poleId &&
        isValidEligibleParent(bkpParent, poleId) &&
        !wouldCreateTopologyCycle(poleId, bkpParent)) {
      pole->backupParent = bkpParent;
    }
  }
  if (pole->backupParent == pole->primaryParent || pole->backupParent == poleId) {
    pole->backupParent = 0;
  }
  if (parentUpdated) {
    refreshDescendantTopology(poleId);
    saveRegistry();
  }

  pole->feederStateMask = feederMask;
  pole->auxFeedbackMask = auxMask;
  pole->mcbStatusMask = mcbMask;
  pole->auxFeedbackValid = auxValid;
  pole->mcbStatusValid = mcbValid;
  pole->voltageValid = (!std::isnan(busVolt) && busVolt >= 0.0f) ? MEAS_VALID : MEAS_SENSOR_UNAVAILABLE;
  pole->currentValid = (std::isnan(current) || current < 0.0f) ? MEAS_SENSOR_UNAVAILABLE : MEAS_VALID;
  pole->lastBusVoltage = busVolt;
  pole->lastCurrent = current;
  pole->lastRssi = rssi;
  pole->lastSnr = snr;
}

void GwNodeRegistry::updateFeederHardwareStatus(uint16_t poleId, uint8_t relayMask, uint8_t auxMask,
                                                uint8_t mcbMask, uint8_t auxValid, uint8_t mcbValid) {
  RegisteredPole *pole = findPoleById(poleId);
  if (!pole) return;
  pole->lastSeenTimestamp = millis() / 1000;
  pole->feederStateMask = relayMask;
  pole->auxFeedbackMask = auxMask;
  pole->mcbStatusMask = mcbMask;
  pole->auxFeedbackValid = auxValid;
  pole->mcbStatusValid = mcbValid;
}

void GwNodeRegistry::updateExtendedMetrology(uint16_t poleId, float vR, float vY, float vB, float freqHz,
                                             const float feederCurr[MSCB_FEEDERS_PER_POLE],
                                             uint8_t vValidMask, uint8_t fValidMask) {
  RegisteredPole *pole = findPoleById(poleId);
  if (!pole) return;
  int idx = (int)(pole - poles);
  if (idx < 0 || idx >= GW_MAX_MANAGED_POLES) return;
  extendedMetrology[idx].busVoltageR = ((vValidMask & 0x01) != 0 && !std::isnan(vR) && vR >= 0.0f) ? vR : NAN;
  extendedMetrology[idx].busVoltageY = ((vValidMask & 0x02) != 0 && !std::isnan(vY) && vY >= 0.0f) ? vY : NAN;
  extendedMetrology[idx].busVoltageB = ((vValidMask & 0x04) != 0 && !std::isnan(vB) && vB >= 0.0f) ? vB : NAN;
  extendedMetrology[idx].frequencyHz = (!std::isnan(freqHz) && freqHz > 0.0f) ? freqHz : NAN;
  extendedMetrology[idx].voltageValidMask = vValidMask & 0x07;
  extendedMetrology[idx].feederCurrentValidMask = fValidMask & 0x3F;
  for (uint8_t f = 0; f < MSCB_FEEDERS_PER_POLE; f++) {
    if (feederCurr && (fValidMask & (1U << f)) != 0 && !std::isnan(feederCurr[f]) && feederCurr[f] >= 0.0f) {
      extendedMetrology[idx].feederCurrentA[f] = feederCurr[f];
    } else {
      extendedMetrology[idx].feederCurrentA[f] = NAN;
    }
  }
}

bool GwNodeRegistry::getExtendedMetrology(uint16_t poleId, GwExtendedMetrology &out) const {
  for (uint8_t i = 0; i < activeCount && i < GW_MAX_MANAGED_POLES; i++) {
    if (poles[i].poleId == poleId) {
      out = extendedMetrology[i];
      return true;
    }
  }
  return false;
}

void GwNodeRegistry::recordElectricalFault(uint16_t poleId, uint8_t alertCode, uint8_t feederMask,
                                           float busVolt, float peakCurr, uint32_t tsSec) {
  RegisteredPole *pole = findPoleById(poleId);
  if (!pole) return;
  int idx = (int)(pole - poles);
  if (idx >= 0 && idx < GW_MAX_MANAGED_POLES) {
    extendedMetrology[idx].lastAlertCode = alertCode;
    extendedMetrology[idx].lastAlertFeederMask = feederMask;
    extendedMetrology[idx].lastAlertTimestamp = tsSec;
  }
  if (!std::isnan(busVolt) && busVolt >= 0.0f) {
    pole->lastBusVoltage = busVolt;
    pole->voltageValid = MEAS_VALID;
  }
  if (!std::isnan(peakCurr) && peakCurr >= 0.0f && alertCode == ELEC_ALERT_OVERCURRENT) {
    pole->lastCurrent = peakCurr;
    pole->currentValid = MEAS_VALID;
  }
  if (alertCode == ELEC_ALERT_MCB_TRIP) {
    pole->mcbStatusMask |= (uint8_t)(feederMask & 0x3F);
    pole->mcbStatusValid = 1;
  } else if (alertCode == ELEC_ALERT_CONTACTOR_WELDED) {
    pole->auxFeedbackMask |= (uint8_t)(feederMask & 0x3F);
    pole->auxFeedbackValid = 1;
  } else if (alertCode == ELEC_ALERT_COIL_FAILURE) {
    pole->auxFeedbackMask &= (uint8_t)~(feederMask & 0x3F);
    pole->auxFeedbackValid = 1;
  }
}

uint16_t GwNodeRegistry::getAuthorizedParentTarget(uint16_t poleId) const {
  for (uint8_t i = 0; i < activeCount && i < GW_MAX_MANAGED_POLES; i++) {
    if (poles[i].poleId == poleId) {
      return authorizedParentTarget[i];
    }
  }
  return 0;
}

void GwNodeRegistry::clearStaleParentLockIfNeeded(uint16_t poleId) {
  RegisteredPole *pole = findPoleById(poleId);
  if (!pole) return;
  int idx = (int)(pole - poles);
  if (idx >= 0 && idx < GW_MAX_MANAGED_POLES) {
    authorizedParentTarget[idx] = 0;
    authorizedRejectedOldParent[idx] = 0;
  }
}

bool GwNodeRegistry::confirmParentReassignAck(uint16_t poleId, uint16_t appliedParentId,
                                              uint8_t appliedRank, uint16_t backupParentId) {
  RegisteredPole *pole = findPoleById(poleId);
  if (!pole) return false;
  if (!isValidEligibleParent(appliedParentId, poleId) ||
      wouldCreateTopologyCycle(poleId, appliedParentId)) {
    return false;
  }

  uint8_t calcRank = 1;
  if (appliedParentId != MSCB_GATEWAY_NODE_ID) {
    const RegisteredPole *par = findActivePoleById(appliedParentId);
    if (!par) return false;
    calcRank = (par->rank < 254) ? (uint8_t)(par->rank + 1) : 2;
  }
  uint8_t effRank = (appliedRank >= 1 && appliedRank <= MSCB_DEFAULT_MAX_HOPS && appliedRank == calcRank)
                        ? appliedRank
                        : calcRank;
  if ((uint16_t)effRank + (uint16_t)getSubtreeMaxDepth(poleId) > MSCB_DEFAULT_MAX_HOPS) {
    return false;
  }

  bool changed = (pole->primaryParent != appliedParentId || pole->rank != effRank);
  pole->primaryParent = appliedParentId;
  pole->rank = effRank;
  pole->lastSeenTimestamp = millis() / 1000;
  if (backupParentId != 0 &&
      backupParentId != appliedParentId &&
      backupParentId != poleId &&
      isValidEligibleParent(backupParentId, poleId) &&
      !wouldCreateTopologyCycle(poleId, backupParentId)) {
    pole->backupParent = backupParentId;
  } else if (pole->backupParent == appliedParentId || pole->backupParent == poleId) {
    pole->backupParent = 0;
  }

  int idx = (int)(pole - poles);
  if (idx >= 0 && idx < GW_MAX_MANAGED_POLES &&
      authorizedParentTarget[idx] == appliedParentId) {
    authorizedParentTarget[idx] = 0;
    authorizedRejectedOldParent[idx] = 0;
  }

  refreshDescendantTopology(poleId);
  if (changed) {
    saveRegistry();
  }
  return true;
}

#if !defined(ARDUINO)
struct SimulatedSlot {
  RegistrySlotHeader header;
  RegisteredPole poles[GW_MAX_MANAGED_POLES];
  PermanentRevocationRecord revoked[MSCB_MAX_REVOCATION_RECORDS];
  PendingRegistration pending[GW_MAX_PENDING_REGISTRATIONS];
  bool valid;
};
static SimulatedSlot s_simSlotA;
static SimulatedSlot s_simSlotB;
static bool s_simInitDone = false;

static void initSimSlotsOnce() {
  if (!s_simInitDone) {
    memset(&s_simSlotA, 0, sizeof(s_simSlotA));
    memset(&s_simSlotB, 0, sizeof(s_simSlotB));
    s_simSlotA.valid = false;
    s_simSlotB.valid = false;
    s_simInitDone = true;
  }
}
#endif

void GwNodeRegistry::simulateCorruptSlot(uint8_t slotIdx) {
#if !defined(ARDUINO)
  initSimSlotsOnce();
  if (slotIdx == 0) {
    s_simSlotA.header.magic = 0xDEADBEEF;
    s_simSlotA.valid = false;
  } else {
    s_simSlotB.header.magic = 0xDEADBEEF;
    s_simSlotB.valid = false;
  }
#else
  const char *slotNs = (slotIdx == 0) ? "mscb_reg_a" : "mscb_reg_b";
  Preferences p;
  if (p.begin(slotNs, false)) {
    p.putUInt("magic", 0xDEADBEEF);
    p.end();
  }
#endif
}

void GwNodeRegistry::simulatePowerFailureMidWrite(bool enable) {
  simulateInterruptedWrite = enable;
}

void GwNodeRegistry::resetStorageToDefault() {
  activeCount = 0;
  revokedCount = 0;
  pendingCount = 0;
  currentGeneration = 0;
  activeSlot = 0;
  simulateInterruptedWrite = false;
  feederStateCount = 0;
  memset(revokedAlertQueue, 0, sizeof(revokedAlertQueue));
  revokedAlertHead = 0;
  revokedAlertTail = 0;
  revokedAlertCount = 0;
  memset(revokedIncidents, 0, sizeof(revokedIncidents));
  revokedIncidentCount = 0;
  memset(poles, 0, sizeof(poles));
  memset(pending, 0, sizeof(pending));
  memset(revoked, 0, sizeof(revoked));
  memset(pendingRevokeRoutes, 0, sizeof(pendingRevokeRoutes));
  memset(feederStates, 0, sizeof(feederStates));
  memset(detachedHistory, 0, sizeof(detachedHistory));
  detachedCount = 0;
  memset(lastRejectedMac, 0, sizeof(lastRejectedMac));
  memset(authorizedParentTarget, 0, sizeof(authorizedParentTarget));
  memset(authorizedRejectedOldParent, 0, sizeof(authorizedRejectedOldParent));
  for (int i = 0; i < GW_MAX_MANAGED_POLES; i++) {
    resetExtendedMetrologyEntry(i);
  }
  lastRejectedTimestamp = 0;
  strncpy(lastRejectedReason, "NONE", sizeof(lastRejectedReason) - 1);

#if !defined(ARDUINO)
  initSimSlotsOnce();
  s_simSlotA.valid = false;
  s_simSlotB.valid = false;
  memset(&s_simSlotA, 0, sizeof(s_simSlotA));
  memset(&s_simSlotB, 0, sizeof(s_simSlotB));
  memset(&s_simRevokedIncidents, 0, sizeof(s_simRevokedIncidents));
  memset(&s_simDetached, 0, sizeof(s_simDetached));
  memset(&s_simFeederStates, 0, sizeof(s_simFeederStates));
#else
  Preferences pA, pB, pInc, pDet, pFdr;
  if (pA.begin("mscb_reg_a", false)) {
    pA.clear();
    pA.end();
  }
  if (pB.begin("mscb_reg_b", false)) {
    pB.clear();
    pB.end();
  }
  if (pInc.begin("mscb_rev_inc", false)) {
    pInc.clear();
    pInc.end();
  }
  if (pDet.begin("mscb_detached", false)) {
    pDet.clear();
    pDet.end();
  }
  if (pFdr.begin("mscb_fdr_st", false)) {
    pFdr.clear();
    pFdr.end();
  }
#if defined(MSCB_HAS_FFAT)
  if (ffatReady) {
    FFat.remove("/mscb_reg_a.bin");
    FFat.remove("/mscb_reg_b.bin");
    FFat.remove("/mscb_reg_a.tmp");
    FFat.remove("/mscb_reg_b.tmp");
    FFat.remove("/mscb_fdr_st.bin");
    FFat.remove("/mscb_fdr_st.tmp");
  }
#endif
#endif
}

bool GwNodeRegistry::saveRegistry() {
  uint8_t targetSlot = 1 - activeSlot; // Write to alternate inactive slot
  uint32_t nextGen = currentGeneration + 1;

  uint32_t payloadCrc = calculateRegistryCrc(
      activeCount, poles, revokedCount, revoked, pendingCount, pending);

#if !defined(ARDUINO)
  initSimSlotsOnce();
  SimulatedSlot &dest = (targetSlot == 0) ? s_simSlotA : s_simSlotB;

  // 1. Invalidate slot before write
  dest.valid = false;
  dest.header.magic = 0;
  dest.header.generation = nextGen;
  dest.header.schemaVersion = MSCB_CURRENT_REG_SCHEMA;
  dest.header.activeCount = activeCount;
  dest.header.revokedCount = revokedCount;
  dest.header.pendingCount = pendingCount;
  dest.header.payloadCrc = payloadCrc;

  // 2. Write payload
  memcpy(dest.poles, poles, sizeof(poles));
  memcpy(dest.revoked, revoked, sizeof(revoked));
  memcpy(dest.pending, pending, sizeof(pending));

  // 3. Test hook: simulate power loss before final commit marker
  if (simulateInterruptedWrite) {
    Serial.println(F("[REGISTRY] ⚠️ Simulated power failure mid-write! Commit marker not set."));
    return false;
  }

  // 4. Atomic Commit
  dest.header.magic = MSCB_SLOT_MAGIC;
  dest.valid = true;
  activeSlot = targetSlot;
  currentGeneration = nextGen;
  return true;

#else
#if defined(MSCB_HAS_FFAT)
  if (ffatReady) {
    const char *finalPath = (targetSlot == 0) ? "/mscb_reg_a.bin" : "/mscb_reg_b.bin";
    const char *tmpPath   = (targetSlot == 0) ? "/mscb_reg_a.tmp" : "/mscb_reg_b.tmp";
    File f = FFat.open(tmpPath, FILE_WRITE);
    if (f) {
      RegistrySlotHeader hdr;
      memset(&hdr, 0, sizeof(hdr));
      hdr.magic = MSCB_SLOT_MAGIC;
      hdr.generation = nextGen;
      hdr.schemaVersion = MSCB_CURRENT_REG_SCHEMA;
      hdr.activeCount = activeCount;
      hdr.revokedCount = revokedCount;
      hdr.pendingCount = pendingCount;
      hdr.payloadCrc = payloadCrc;

      bool writeOk = (f.write((const uint8_t *)&hdr, sizeof(hdr)) == sizeof(hdr));
      if (writeOk && activeCount > 0) {
        size_t sz = activeCount * sizeof(RegisteredPole);
        writeOk = (f.write((const uint8_t *)poles, sz) == sz);
      }
      if (writeOk && revokedCount > 0) {
        size_t sz = revokedCount * sizeof(PermanentRevocationRecord);
        writeOk = (f.write((const uint8_t *)revoked, sz) == sz);
      }
      if (writeOk && pendingCount > 0) {
        size_t sz = pendingCount * sizeof(PendingRegistration);
        writeOk = (f.write((const uint8_t *)pending, sz) == sz);
      }
      if (simulateInterruptedWrite || !writeOk) {
        f.close();
        FFat.remove(tmpPath);
        return false;
      }
      f.flush();
      f.close();
      if (FFat.exists(finalPath)) FFat.remove(finalPath);
      if (FFat.rename(tmpPath, finalPath)) {
        activeSlot = targetSlot;
        currentGeneration = nextGen;
        return true;
      }
      FFat.remove(tmpPath);
    }
    Serial.println(F("[REGISTRY] ⚠️ FFat slot write failed; falling back to NVS Preferences."));
  }
#endif
  const char *targetNs = (targetSlot == 0) ? "mscb_reg_a" : "mscb_reg_b";
  Preferences p;
  if (!p.begin(targetNs, false)) {
    Serial.printf("[REGISTRY] ❌ Preferences.begin('%s', false) FAILED!\n", targetNs);
    return false;
  }

  // 1. Clear magic marker to invalidate slot during write
  p.putUInt("magic", 0);

  // 2. Write header fields
  p.putUInt("generation", nextGen);
  p.putUChar("schema_ver", MSCB_CURRENT_REG_SCHEMA);
  p.putUChar("active_cnt", activeCount);
  p.putUChar("revoked_cnt", revokedCount);
  p.putUChar("pending_cnt", pendingCount);
  p.putUInt("reg_crc", payloadCrc);

  // 3. Write payload data & verify exact byte counts
  bool writeOk = true;
  if (activeCount > 0) {
    size_t sz = activeCount * sizeof(RegisteredPole);
    if (p.putBytes("poles", poles, sz) != sz) writeOk = false;
  }
  if (revokedCount > 0) {
    size_t sz = revokedCount * sizeof(PermanentRevocationRecord);
    if (p.putBytes("revoked", revoked, sz) != sz) writeOk = false;
  }
  if (pendingCount > 0) {
    size_t sz = pendingCount * sizeof(PendingRegistration);
    if (p.putBytes("pending", pending, sz) != sz) writeOk = false;
  }

  // 4. Test hook for power loss or NVS write truncation
  if (simulateInterruptedWrite || !writeOk) {
    p.end();
    return false;
  }

  // 5. Atomic commit: write valid magic last
  p.putUInt("magic", MSCB_SLOT_MAGIC);
  p.end();

  activeSlot = targetSlot;
  currentGeneration = nextGen;
  return true;
#endif
}

void GwNodeRegistry::sanitizeRegistryDuplicates() {
  bool modified = false;
  memset(authorizedParentTarget, 0, sizeof(authorizedParentTarget));
  memset(authorizedRejectedOldParent, 0, sizeof(authorizedRejectedOldParent));

  for (uint8_t i = 0; i < activeCount; i++) {
    bool drop = !mscbIsValidMac(poles[i].mac, false) ||
                !mscbIsValidAssignedPoleId(poles[i].poleId);
    if (!drop) {
      for (uint8_t k = 0; k < i; k++) {
        if (memcmp(poles[k].mac, poles[i].mac, 6) == 0 ||
            poles[k].poleId == poles[i].poleId) {
          // Prefer confirmed ACTIVE entry if duplicate slot exists
          if (poles[k].status != POLE_STATUS_ACTIVE &&
              poles[i].status == POLE_STATUS_ACTIVE) {
            poles[k] = poles[i];
          }
          drop = true;
          break;
        }
      }
    }
    if (drop) {
      for (uint8_t j = i; j + 1 < activeCount; j++) {
        poles[j] = poles[j + 1];
      }
      activeCount--;
      memset(&poles[activeCount], 0, sizeof(RegisteredPole));
      modified = true;
      i--;
      continue;
    }

    if (poles[i].backupParent == poles[i].primaryParent ||
        poles[i].backupParent == poles[i].poleId ||
        poles[i].backupParent == MSCB_BROADCAST_NODE_ID ||
        poles[i].backupParent >= MSCB_EPHEMERAL_JOIN_MIN) {
      poles[i].backupParent = 0;
      modified = true;
    }
  }

  for (uint8_t i = 0; i < pendingCount; i++) {
    bool dropPending = !mscbIsValidMac(pending[i].mac, false) ||
                       findPoleByMac(pending[i].mac) != nullptr ||
                       isMacRevoked(pending[i].mac);
    if (!dropPending) {
      for (uint8_t k = 0; k < i; k++) {
        if (memcmp(pending[k].mac, pending[i].mac, 6) == 0) {
          dropPending = true;
          break;
        }
      }
    }
    if (dropPending) {
      for (uint8_t j = i; j + 1 < pendingCount; j++) {
        pending[j] = pending[j + 1];
      }
      pendingCount--;
      memset(&pending[pendingCount], 0, sizeof(PendingRegistration));
      modified = true;
      i--;
    }
  }

  if (modified) {
    Serial.println(F("[REGISTRY] 🧹 Sanitized duplicate/inconsistent identity or parent entries on load."));
  }
}

bool GwNodeRegistry::loadRegistry() {
  auto sanitizeLegacyRevoked = [this]() {
    bool cleaned = false;
    for (int i = (int)activeCount - 1; i >= 0; i--) {
      if (poles[i].status == POLE_STATUS_REVOKED) {
        const PermanentRevocationRecord *rr = findRevokedByMac(poles[i].mac);
        if (rr && (rr->deliveryStatus == REVOKE_DELIVERY_PENDING ||
                   rr->deliveryStatus == REVOKE_DELIVERY_SENT)) {
          storePendingRevokeRoute(poles[i]);
        }
        for (uint8_t j = (uint8_t)i; j + 1 < activeCount; j++) {
          poles[j] = poles[j + 1];
        }
        activeCount--;
        memset(&poles[activeCount], 0, sizeof(RegisteredPole));
        cleaned = true;
      }
    }
    if (cleaned) {
      Serial.println(F("[REGISTRY] 🧹 Cleaned legacy POLE_STATUS_REVOKED entries from active array."));
    }
    sanitizeRegistryDuplicates();
  };
#if !defined(ARDUINO)
  initSimSlotsOnce();

  bool aValid = s_simSlotA.valid && (s_simSlotA.header.magic == MSCB_SLOT_MAGIC);
  if (aValid) {
    uint32_t calcCrcA = calculateRegistryCrc(
        s_simSlotA.header.activeCount, s_simSlotA.poles,
        s_simSlotA.header.revokedCount, s_simSlotA.revoked,
        s_simSlotA.header.pendingCount, s_simSlotA.pending);
    if (calcCrcA != s_simSlotA.header.payloadCrc) {
      aValid = false;
    }
  }

  bool bValid = s_simSlotB.valid && (s_simSlotB.header.magic == MSCB_SLOT_MAGIC);
  if (bValid) {
    uint32_t calcCrcB = calculateRegistryCrc(
        s_simSlotB.header.activeCount, s_simSlotB.poles,
        s_simSlotB.header.revokedCount, s_simSlotB.revoked,
        s_simSlotB.header.pendingCount, s_simSlotB.pending);
    if (calcCrcB != s_simSlotB.header.payloadCrc) {
      bValid = false;
    }
  }

  if (!aValid && !bValid) {
    Serial.println(F("[REGISTRY] No valid A/B slot found. Initializing empty."));
    activeCount = 0;
    revokedCount = 0;
    pendingCount = 0;
    currentGeneration = 0;
    activeSlot = 0;
    return false;
  }

  uint8_t selectedSlot = 0;
  if (aValid && bValid) {
    selectedSlot = (s_simSlotB.header.generation > s_simSlotA.header.generation) ? 1 : 0;
  } else if (bValid) {
    selectedSlot = 1;
  } else {
    selectedSlot = 0;
  }

  const SimulatedSlot &src = (selectedSlot == 0) ? s_simSlotA : s_simSlotB;
  activeCount = src.header.activeCount;
  revokedCount = src.header.revokedCount;
  pendingCount = src.header.pendingCount;
  currentGeneration = src.header.generation;
  activeSlot = selectedSlot;

  memcpy(poles, src.poles, sizeof(poles));
  memcpy(revoked, src.revoked, sizeof(revoked));
  memcpy(pending, src.pending, sizeof(pending));
  sanitizeLegacyRevoked();
  sanitizeLoadedPoleTelemetry();

  Serial.printf("[REGISTRY] ✅ Loaded Slot %c (Gen %u, Active: %u, Revoked: %u, Pending: %u)\n",
                selectedSlot == 0 ? 'A' : 'B', currentGeneration, activeCount, revokedCount, pendingCount);
  return true;

#else
  std::unique_ptr<RegistrySlotScratch> scratch(new (std::nothrow) RegistrySlotScratch());
  if (!scratch) {
    Serial.println(F("[REGISTRY] ❌ Heap allocation failed in loadRegistry()!"));
    return false;
  }

  auto validateNvsSlot = [](Preferences &p, RegistrySlotScratch &buf,
                            uint8_t &outAct, uint8_t &outRev, uint8_t &outPend,
                            uint32_t &outGen) -> bool {
    uint32_t magic = p.getUInt("magic", 0);
    if (magic != MSCB_SLOT_MAGIC) return false;
    outGen = p.getUInt("generation", 0);
    outAct = p.getUChar("active_cnt", 0);
    outRev = p.getUChar("revoked_cnt", 0);
    outPend = p.getUChar("pending_cnt", 0);
    uint32_t storedCrc = p.getUInt("reg_crc", 0);

    if (outAct > GW_MAX_MANAGED_POLES || outRev > MSCB_MAX_REVOCATION_RECORDS ||
        outPend > GW_MAX_PENDING_REGISTRATIONS) return false;

    if (outAct > 0) {
      size_t expected = outAct * sizeof(RegisteredPole);
      if (p.getBytes("poles", buf.poles, expected) != expected) return false;
    }
    if (outRev > 0) {
      size_t expected = outRev * sizeof(PermanentRevocationRecord);
      if (p.getBytes("revoked", buf.revoked, expected) != expected) return false;
    }
    if (outPend > 0) {
      size_t expected = outPend * sizeof(PendingRegistration);
      if (p.getBytes("pending", buf.pending, expected) != expected) return false;
    }

    uint32_t computed = calculateRegistryCrc(outAct, buf.poles, outRev, buf.revoked, outPend, buf.pending);
    return (computed == storedCrc);
  };

  struct SlotCandidate {
    bool valid;
    bool fromFfat;
    uint8_t slotIdx;
    uint8_t act;
    uint8_t rev;
    uint8_t pend;
    uint32_t gen;
  };
  SlotCandidate best = {false, false, 0, 0, 0, 0, 0};

  auto considerCandidate = [&best](bool isFfat, uint8_t idx, uint8_t a, uint8_t r, uint8_t pn, uint32_t g) {
    if (!best.valid || g > best.gen) {
      best.valid = true;
      best.fromFfat = isFfat;
      best.slotIdx = idx;
      best.act = a;
      best.rev = r;
      best.pend = pn;
      best.gen = g;
    }
  };

#if defined(MSCB_HAS_FFAT)
  auto validateFfatSlot = [](const char *path, RegistrySlotScratch &buf,
                             uint8_t &outAct, uint8_t &outRev, uint8_t &outPend,
                             uint32_t &outGen) -> bool {
    if (!FFat.exists(path)) return false;
    File f = FFat.open(path, FILE_READ);
    if (!f) return false;
    RegistrySlotHeader hdr;
    bool ok = (f.read((uint8_t *)&hdr, sizeof(hdr)) == sizeof(hdr));
    if (!ok || hdr.magic != MSCB_SLOT_MAGIC ||
        hdr.activeCount > GW_MAX_MANAGED_POLES ||
        hdr.revokedCount > MSCB_MAX_REVOCATION_RECORDS ||
        hdr.pendingCount > GW_MAX_PENDING_REGISTRATIONS) {
      f.close();
      return false;
    }
    if (hdr.activeCount > 0) {
      size_t sz = hdr.activeCount * sizeof(RegisteredPole);
      if (f.read((uint8_t *)buf.poles, sz) != sz) { f.close(); return false; }
    }
    if (hdr.revokedCount > 0) {
      size_t sz = hdr.revokedCount * sizeof(PermanentRevocationRecord);
      if (f.read((uint8_t *)buf.revoked, sz) != sz) { f.close(); return false; }
    }
    if (hdr.pendingCount > 0) {
      size_t sz = hdr.pendingCount * sizeof(PendingRegistration);
      if (f.read((uint8_t *)buf.pending, sz) != sz) { f.close(); return false; }
    }
    f.close();
    uint32_t computed = calculateRegistryCrc(hdr.activeCount, buf.poles,
                                             hdr.revokedCount, buf.revoked,
                                             hdr.pendingCount, buf.pending);
    if (computed != hdr.payloadCrc) return false;
    outAct = hdr.activeCount;
    outRev = hdr.revokedCount;
    outPend = hdr.pendingCount;
    outGen = hdr.generation;
    return true;
  };

  if (ffatReady) {
    uint8_t a = 0, r = 0, pn = 0;
    uint32_t g = 0;
    if (validateFfatSlot("/mscb_reg_a.bin", *scratch, a, r, pn, g)) {
      considerCandidate(true, 0, a, r, pn, g);
    }
    if (validateFfatSlot("/mscb_reg_b.bin", *scratch, a, r, pn, g)) {
      considerCandidate(true, 1, a, r, pn, g);
    }
  }
#endif

  Preferences pA, pB;
  bool aOpen = pA.begin("mscb_reg_a", true);
  bool bOpen = pB.begin("mscb_reg_b", true);
  {
    uint8_t a = 0, r = 0, pn = 0;
    uint32_t g = 0;
    if (aOpen && validateNvsSlot(pA, *scratch, a, r, pn, g)) {
      considerCandidate(false, 0, a, r, pn, g);
    }
    if (bOpen && validateNvsSlot(pB, *scratch, a, r, pn, g)) {
      considerCandidate(false, 1, a, r, pn, g);
    }
  }

  if (!best.valid) {
    if (aOpen) pA.end();
    if (bOpen) pB.end();
    activeCount = 0;
    revokedCount = 0;
    pendingCount = 0;
    currentGeneration = 0;
    activeSlot = 0;
    return false;
  }

  memset(poles, 0, sizeof(poles));
  memset(revoked, 0, sizeof(revoked));
  memset(pending, 0, sizeof(pending));

#if defined(MSCB_HAS_FFAT)
  if (best.fromFfat) {
    const char *winPath = (best.slotIdx == 0) ? "/mscb_reg_a.bin" : "/mscb_reg_b.bin";
    uint8_t a = 0, r = 0, pn = 0;
    uint32_t g = 0;
    if (!validateFfatSlot(winPath, *scratch, a, r, pn, g)) {
      if (aOpen) pA.end();
      if (bOpen) pB.end();
      return false;
    }
    activeCount = a;
    revokedCount = r;
    pendingCount = pn;
    currentGeneration = g;
    activeSlot = best.slotIdx;
    if (activeCount > 0) memcpy(poles, scratch->poles, activeCount * sizeof(RegisteredPole));
    if (revokedCount > 0) memcpy(revoked, scratch->revoked, revokedCount * sizeof(PermanentRevocationRecord));
    if (pendingCount > 0) memcpy(pending, scratch->pending, pendingCount * sizeof(PendingRegistration));
  } else
#endif
  {
    Preferences &selP = (best.slotIdx == 0) ? pA : pB;
    activeCount = best.act;
    revokedCount = best.rev;
    pendingCount = best.pend;
    currentGeneration = best.gen;
    activeSlot = best.slotIdx;
    if (activeCount > 0) selP.getBytes("poles", poles, activeCount * sizeof(RegisteredPole));
    if (revokedCount > 0) selP.getBytes("revoked", revoked, revokedCount * sizeof(PermanentRevocationRecord));
    if (pendingCount > 0) selP.getBytes("pending", pending, pendingCount * sizeof(PendingRegistration));
  }

  if (aOpen) pA.end();
  if (bOpen) pB.end();
  sanitizeLegacyRevoked();
  sanitizeLoadedPoleTelemetry();

  Serial.printf("[REGISTRY] ✅ Loaded %s Slot %c (Gen %u, Active: %u, Revoked: %u, Pending: %u)\n",
                best.fromFfat ? "FFat" : "NVS",
                activeSlot == 0 ? 'A' : 'B',
                currentGeneration, activeCount, revokedCount, pendingCount);
  return true;
#endif
}
