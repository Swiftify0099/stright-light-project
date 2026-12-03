/**
 * @file PoleStorageManager.cpp
 * @brief MSCB Smart Pole Node - Persistent NVS Storage & Calibration Database Implementation
 * @version 1.0.0
 */

#include "PoleStorageManager.h"
#include <string.h>
#include <stdio.h>

PoleStorageManager poleStorage;

PoleStorageManager::PoleStorageManager() :
  registered(false),
  isRevoked(false),
  regState(REG_CLIENT_UNREGISTERED),
  assignedPoleId(POLE_UNASSIGNED_NODE_ADDRESS),
  lastRevokedPoleId(0),
  sessionToken(0),
  lastReqNonce(0),
  primaryParent(0),
  backupParent(0),
  networkRank(255),
  heartbeatIntervalSec(30),
  consumedRestoreIdx(0),
  persistedChildOwnerId(0),
  persistedChildCount(0),
  persistedDescOwnerId(0),
  persistedDescCount(0),
  deactivatedFeederMask(0)
{
  strncpy(stringId, POLE_DEFAULT_STRING_ID, sizeof(stringId) - 1);
  stringId[sizeof(stringId) - 1] = '\0';
  strncpy(revocationReason, "NONE", sizeof(revocationReason) - 1);
  revocationReason[sizeof(revocationReason) - 1] = '\0';
  memset(consumedRestores, 0, sizeof(consumedRestores));
  memset(switchCounts, 0, sizeof(switchCounts));
  memset(persistedChildIds, 0, sizeof(persistedChildIds));
  memset(persistedDescendants, 0, sizeof(persistedDescendants));
  memset(&rxReplayBank0, 0xFF, sizeof(rxReplayBank0));
  memset(&rxReplayBank1, 0xFF, sizeof(rxReplayBank1));
}

bool PoleStorageManager::begin() {
#if defined(ARDUINO)
  prefs.begin("mscb_pole", false);
  registered = prefs.getBool("reg", false);
  isRevoked = prefs.getBool("revoked", false);
  uint8_t st = prefs.getUChar("reg_st", 0);
  assignedPoleId = prefs.getUShort("pole_id", POLE_UNASSIGNED_NODE_ADDRESS);
  lastRevokedPoleId = prefs.getUShort("rev_pid", 0);
  sessionToken = prefs.getULong("sess_tok", 0);
  lastReqNonce = prefs.getULong("req_n_lst", 0);
  String sid = prefs.getString("str_id", POLE_DEFAULT_STRING_ID);
  strncpy(stringId, sid.c_str(), sizeof(stringId) - 1);
  stringId[sizeof(stringId) - 1] = '\0';
  String rReason = prefs.getString("rev_rsn", "NONE");
  strncpy(revocationReason, rReason.c_str(), sizeof(revocationReason) - 1);
  revocationReason[sizeof(revocationReason) - 1] = '\0';
  primaryParent = prefs.getUShort("pri_p", 0);
  backupParent = prefs.getUShort("bkp_p", 0);
  networkRank = prefs.getUChar("rank", 255);
  heartbeatIntervalSec = prefs.getUShort("hb_int", 30);
  consumedRestoreIdx = prefs.getUChar("rst_idx", 0) % POLE_CONSUMED_RESTORE_CAP;
  prefs.getBytes("rst_ring", consumedRestores, sizeof(consumedRestores));
  prefs.getBytes("sw_cnt", switchCounts, sizeof(switchCounts));
  persistedChildOwnerId = prefs.getUShort("ch_own", 0);
  persistedChildCount = prefs.getUChar("ch_cnt", 0);
  if (persistedChildCount > 12) persistedChildCount = 0;
  if (persistedChildCount > 0) {
    if (prefs.getBytes("ch_ids", persistedChildIds, persistedChildCount * sizeof(uint16_t)) !=
        persistedChildCount * sizeof(uint16_t)) {
      persistedChildCount = 0;
    }
  }
  persistedDescOwnerId = prefs.getUShort("dsc_own", 0);
  persistedDescCount = prefs.getUChar("dsc_cnt", 0);
  if (persistedDescCount > POLE_PERSISTED_DESC_CAP) persistedDescCount = 0;
  if (persistedDescCount > 0) {
    if (prefs.getBytes("dsc_tab", persistedDescendants,
                       persistedDescCount * sizeof(PersistedDescendantEntry)) !=
        persistedDescCount * sizeof(PersistedDescendantEntry)) {
      persistedDescCount = 0;
    }
  }
  deactivatedFeederMask = prefs.getUChar("fdr_lock", 0) & 0x3F;
  if (prefs.getBytesLength("rx_rep0") == sizeof(PersistentRxReplayRecord)) {
    prefs.getBytes("rx_rep0", &rxReplayBank0, sizeof(rxReplayBank0));
  }
  if (prefs.getBytesLength("rx_rep1") == sizeof(PersistentRxReplayRecord)) {
    prefs.getBytes("rx_rep1", &rxReplayBank1, sizeof(rxReplayBank1));
  }
  prefs.end();

  if (isRevoked || st == REG_CLIENT_REVOKED_LOCKED) {
    regState = REG_CLIENT_REVOKED_LOCKED;
    isRevoked = true;
    registered = false;
    if (lastRevokedPoleId == 0 && mscbIsValidAssignedPoleId(assignedPoleId)) {
      lastRevokedPoleId = assignedPoleId;
    }
  } else if (st == REG_CLIENT_REJECTED) {
    regState = REG_CLIENT_REJECTED;
    registered = false;
    assignedPoleId = POLE_UNASSIGNED_NODE_ADDRESS;
    primaryParent = 0;
    backupParent = 0;
    networkRank = 255;
  } else if (registered && st == REG_CLIENT_REGISTERED &&
             assignedPoleId >= 0x0002 && assignedPoleId < MSCB_EPHEMERAL_JOIN_MIN) {
    regState = REG_CLIENT_REGISTERED;
    if (primaryParent != 0 && primaryParent < MSCB_EPHEMERAL_JOIN_MIN &&
        (networkRank == 0 || networkRank > MSCB_DEFAULT_MAX_HOPS)) {
      networkRank = (primaryParent == MSCB_GATEWAY_NODE_ID) ? 1 : 2;
    }
  } else if (st == REG_CLIENT_WAITING_FOR_HANDSHAKE &&
             assignedPoleId >= 0x0002 && assignedPoleId < MSCB_EPHEMERAL_JOIN_MIN) {
    regState = REG_CLIENT_WAITING_FOR_HANDSHAKE;
    registered = false;
    if (primaryParent != 0 && primaryParent < MSCB_EPHEMERAL_JOIN_MIN &&
        (networkRank == 0 || networkRank > MSCB_DEFAULT_MAX_HOPS)) {
      networkRank = (primaryParent == MSCB_GATEWAY_NODE_ID) ? 1 : 2;
    }
  } else {
    regState = (NodeRegClientState)st;
    registered = false;
    primaryParent = 0;
    backupParent = 0;
    networkRank = 255;
    if (st == REG_CLIENT_UNREGISTERED || st == REG_CLIENT_PENDING_APPROVAL) {
      assignedPoleId = POLE_UNASSIGNED_NODE_ADDRESS;
    }
  }
#else
  if (isRevoked || regState == REG_CLIENT_REVOKED_LOCKED) {
    regState = REG_CLIENT_REVOKED_LOCKED;
    isRevoked = true;
    registered = false;
    if (lastRevokedPoleId == 0 && mscbIsValidAssignedPoleId(assignedPoleId)) {
      lastRevokedPoleId = assignedPoleId;
    }
  } else if (!registered && regState != REG_CLIENT_WAITING_FOR_HANDSHAKE) {
    primaryParent = 0;
    backupParent = 0;
    networkRank = 255;
  } else if ((registered || regState == REG_CLIENT_WAITING_FOR_HANDSHAKE) &&
             primaryParent != 0 && primaryParent < MSCB_EPHEMERAL_JOIN_MIN &&
             (networkRank == 0 || networkRank > MSCB_DEFAULT_MAX_HOPS)) {
    networkRank = (primaryParent == MSCB_GATEWAY_NODE_ID) ? 1 : 2;
  }
#endif
  replayProtector.setRxSyncCallback(&PoleStorageManager::onRxReplaySyncCallback, this);
  replayProtector.initReceiverStorage(&rxReplayBank0, &rxReplayBank1);
  return true;
}

void PoleStorageManager::setRevokedLocked(const char* reason) {
  if (mscbIsValidAssignedPoleId(assignedPoleId)) {
    lastRevokedPoleId = assignedPoleId;
  }
  isRevoked = true;
  registered = false;
  regState = REG_CLIENT_REVOKED_LOCKED;
  if (reason && strlen(reason) > 0) {
    strncpy(revocationReason, reason, sizeof(revocationReason) - 1);
    revocationReason[sizeof(revocationReason) - 1] = '\0';
  }

#if defined(ARDUINO)
  prefs.begin("mscb_pole", false);
  prefs.putBool("revoked", true);
  prefs.putBool("reg", false);
  prefs.putUChar("reg_st", REG_CLIENT_REVOKED_LOCKED);
  prefs.putUShort("rev_pid", lastRevokedPoleId);
  prefs.putString("rev_rsn", revocationReason);
  prefs.end();
#endif
}

void PoleStorageManager::setRegistrationState(NodeRegClientState st) {
  regState = st;
  if (st == REG_CLIENT_REGISTERED) {
    registered = true;
    isRevoked = false;
  } else if (st == REG_CLIENT_REVOKED_LOCKED) {
    isRevoked = true;
    registered = false;
  } else {
    registered = false;
  }

#if defined(ARDUINO)
  prefs.begin("mscb_pole", false);
  prefs.putUChar("reg_st", (uint8_t)st);
  prefs.putBool("reg", registered);
  prefs.putBool("revoked", isRevoked);
  prefs.end();
#endif
}

void PoleStorageManager::setSessionToken(uint32_t tok) {
  sessionToken = tok;
#if defined(ARDUINO)
  prefs.begin("mscb_pole", false);
  prefs.putULong("sess_tok", sessionToken);
  prefs.end();
#endif
}

uint32_t PoleStorageManager::nextBootHeartbeatSeqBase() {
#if defined(ARDUINO)
  prefs.begin("mscb_pole", false);
  uint32_t seqBase = prefs.getULong("hb_seq", 0);
  uint32_t nextBase = seqBase + 1024UL;
  if (nextBase == 0) nextBase = 1024UL;
  prefs.putULong("hb_seq", nextBase);
  prefs.end();
  return seqBase;
#else
  static uint32_t s_mockBootBase = 0;
  uint32_t ret = s_mockBootBase;
  s_mockBootBase += 1024UL;
  return ret;
#endif
}

void PoleStorageManager::saveRegistration(uint16_t poleId, const char* name, uint16_t priParent,
                                          uint32_t sessTok, bool handshakePending,
                                          uint8_t rank) {
  assignedPoleId = poleId;
  registered = !handshakePending;
  isRevoked = false;
  regState = handshakePending ? REG_CLIENT_WAITING_FOR_HANDSHAKE : REG_CLIENT_REGISTERED;
  if (sessTok != 0) {
    sessionToken = sessTok;
  }
  if (name && strlen(name) > 0) {
    strncpy(stringId, name, sizeof(stringId) - 1);
    stringId[sizeof(stringId) - 1] = '\0';
  } else {
    snprintf(stringId, sizeof(stringId), "POLE_%02d", poleId);
  }
  primaryParent = priParent;
  if (backupParent == primaryParent || backupParent == assignedPoleId) {
    backupParent = 0;
  }
  if (rank >= 1 && rank <= MSCB_DEFAULT_MAX_HOPS) {
    networkRank = rank;
  } else if (priParent == MSCB_GATEWAY_NODE_ID) {
    networkRank = 1;
  } else if (priParent != 0 && priParent < MSCB_EPHEMERAL_JOIN_MIN) {
    networkRank = 2;
  } else {
    networkRank = 255;
  }

#if defined(ARDUINO)
  prefs.begin("mscb_pole", false);
  prefs.putBool("reg", registered);
  prefs.putBool("revoked", false);
  prefs.putUChar("reg_st", (uint8_t)regState);
  prefs.putUShort("pole_id", assignedPoleId);
  prefs.putULong("sess_tok", sessionToken);
  prefs.putString("str_id", stringId);
  prefs.putUShort("pri_p", primaryParent);
  prefs.putUShort("bkp_p", backupParent);
  prefs.putUChar("rank", networkRank);
  prefs.putULong("req_n_lst", lastReqNonce);
  prefs.end();
#endif
}

bool PoleStorageManager::confirmHandshakeRegistered() {
  if (isRevoked || !mscbIsValidAssignedPoleId(assignedPoleId)) {
    return false;
  }
  registered = true;
  regState = REG_CLIENT_REGISTERED;
#if defined(ARDUINO)
  prefs.begin("mscb_pole", false);
  prefs.putBool("reg", true);
  prefs.putUChar("reg_st", REG_CLIENT_REGISTERED);
  prefs.end();
#endif
  return true;
}

void PoleStorageManager::clearRegistration(bool preserveRecoveryRoute) {
  if (preserveRecoveryRoute && mscbIsValidAssignedPoleId(assignedPoleId)) {
    lastRevokedPoleId = assignedPoleId;
  }
  registered = false;
  if (!isRevoked) {
    regState = REG_CLIENT_UNREGISTERED;
  }
  assignedPoleId = POLE_UNASSIGNED_NODE_ADDRESS;
  sessionToken = 0;
  lastReqNonce = 0;
  persistedChildOwnerId = 0;
  persistedChildCount = 0;
  memset(persistedChildIds, 0, sizeof(persistedChildIds));
  persistedDescOwnerId = 0;
  persistedDescCount = 0;
  memset(persistedDescendants, 0, sizeof(persistedDescendants));
  deactivatedFeederMask = 0;
  strncpy(stringId, POLE_DEFAULT_STRING_ID, sizeof(stringId) - 1);
  stringId[sizeof(stringId) - 1] = '\0';
  if (!preserveRecoveryRoute) {
    primaryParent = 0;
    backupParent = 0;
    networkRank = 255;
  }

#if defined(ARDUINO)
  prefs.begin("mscb_pole", false);
  prefs.putBool("reg", false);
  prefs.putUChar("reg_st", (uint8_t)regState);
  prefs.putUShort("pole_id", assignedPoleId);
  prefs.putULong("sess_tok", 0);
  prefs.putULong("req_n_lst", 0);
  prefs.putUShort("ch_own", 0);
  prefs.putUChar("ch_cnt", 0);
  prefs.putUShort("dsc_own", 0);
  prefs.putUChar("dsc_cnt", 0);
  prefs.putUChar("fdr_lock", 0);
  prefs.putString("str_id", stringId);
  prefs.putUShort("rev_pid", lastRevokedPoleId);
  if (!preserveRecoveryRoute) {
    prefs.putUShort("pri_p", 0);
    prefs.putUShort("bkp_p", 0);
    prefs.putUChar("rank", 255);
  }
  prefs.end();
#endif
}

void PoleStorageManager::clearRevokedLock() {
  isRevoked = false;
  registered = false;
  regState = REG_CLIENT_UNREGISTERED;
  assignedPoleId = POLE_UNASSIGNED_NODE_ADDRESS;
  sessionToken = 0;
  lastReqNonce = 0;
  persistedChildOwnerId = 0;
  persistedChildCount = 0;
  memset(persistedChildIds, 0, sizeof(persistedChildIds));
  persistedDescOwnerId = 0;
  persistedDescCount = 0;
  memset(persistedDescendants, 0, sizeof(persistedDescendants));
  deactivatedFeederMask = 0;
  primaryParent = 0;
  backupParent = 0;
  networkRank = 255;
  strncpy(stringId, POLE_DEFAULT_STRING_ID, sizeof(stringId) - 1);
  stringId[sizeof(stringId) - 1] = '\0';
  strncpy(revocationReason, "RESTORED", sizeof(revocationReason) - 1);
  revocationReason[sizeof(revocationReason) - 1] = '\0';

#if defined(ARDUINO)
  prefs.begin("mscb_pole", false);
  prefs.putBool("revoked", false);
  prefs.putBool("reg", false);
  prefs.putUChar("reg_st", REG_CLIENT_UNREGISTERED);
  prefs.putUShort("pole_id", POLE_UNASSIGNED_NODE_ADDRESS);
  prefs.putULong("sess_tok", 0);
  prefs.putULong("req_n_lst", 0);
  prefs.putUShort("ch_own", 0);
  prefs.putUChar("ch_cnt", 0);
  prefs.putUShort("dsc_own", 0);
  prefs.putUChar("dsc_cnt", 0);
  prefs.putUChar("fdr_lock", 0);
  prefs.putString("str_id", stringId);
  prefs.putString("rev_rsn", revocationReason);
  prefs.putUShort("pri_p", 0);
  prefs.putUShort("bkp_p", 0);
  prefs.putUChar("rank", 255);
  prefs.end();
#endif
}

void PoleStorageManager::setLastRevokedPoleId(uint16_t poleId) {
  lastRevokedPoleId = poleId;
#if defined(ARDUINO)
  prefs.begin("mscb_pole", false);
  prefs.putUShort("rev_pid", lastRevokedPoleId);
  prefs.end();
#endif
}

uint32_t PoleStorageManager::nextReqNonceBase() {
#if defined(ARDUINO)
  prefs.begin("mscb_pole", false);
  uint32_t base = prefs.getULong("req_non", 0);
  uint32_t nextBase = base + 256UL;
  if (nextBase == 0) nextBase = 256UL;
  prefs.putULong("req_non", nextBase);
  prefs.end();
  return base;
#else
  static uint32_t s_mockReqBase = 0;
  uint32_t ret = s_mockReqBase;
  s_mockReqBase += 256UL;
  return ret;
#endif
}

void PoleStorageManager::setLastReqNonce(uint32_t nonce) {
  lastReqNonce = nonce;
#if defined(ARDUINO)
  prefs.begin("mscb_pole", false);
  prefs.putULong("req_n_lst", lastReqNonce);
  prefs.end();
#endif
}

bool PoleStorageManager::saveTrackedChildIds(uint16_t ownerPoleId, const uint16_t* ids, uint8_t count) {
  if (ownerPoleId < 0x0002 || ownerPoleId >= 0xFE00) return false;
  if (count > 12) count = 12;
  persistedChildOwnerId = ownerPoleId;
  persistedChildCount = count;
  memset(persistedChildIds, 0, sizeof(persistedChildIds));
  if (count > 0 && ids) {
    memcpy(persistedChildIds, ids, count * sizeof(uint16_t));
  }
#if defined(ARDUINO)
  prefs.begin("mscb_pole", false);
  prefs.putUShort("ch_own", persistedChildOwnerId);
  prefs.putUChar("ch_cnt", persistedChildCount);
  if (persistedChildCount > 0) {
    prefs.putBytes("ch_ids", persistedChildIds, persistedChildCount * sizeof(uint16_t));
  }
  prefs.end();
#endif
  return true;
}

uint8_t PoleStorageManager::loadTrackedChildIds(uint16_t expectedOwnerPoleId, uint16_t* outIds, uint8_t maxCount) const {
  if (!outIds || maxCount == 0 || expectedOwnerPoleId < 0x0002 || expectedOwnerPoleId >= 0xFE00) {
    return 0;
  }
  if (persistedChildOwnerId != expectedOwnerPoleId || persistedChildCount == 0) {
    return 0;
  }
  uint8_t n = (persistedChildCount < maxCount) ? persistedChildCount : maxCount;
  memcpy(outIds, persistedChildIds, n * sizeof(uint16_t));
  return n;
}

bool PoleStorageManager::saveKnownDescendants(uint16_t ownerPoleId, const uint16_t* nodeIds,
                                              const uint16_t* viaChildIds, uint8_t count) {
  if (ownerPoleId < 0x0002 || ownerPoleId >= 0xFE00) return false;
  if (count > POLE_PERSISTED_DESC_CAP) count = POLE_PERSISTED_DESC_CAP;
  PersistedDescendantEntry nextTab[POLE_PERSISTED_DESC_CAP];
  memset(nextTab, 0, sizeof(nextTab));
  for (uint8_t i = 0; i < count && nodeIds && viaChildIds; i++) {
    nextTab[i].nodeId = nodeIds[i];
    nextTab[i].viaChildId = viaChildIds[i];
  }
  if (persistedDescOwnerId == ownerPoleId && persistedDescCount == count &&
      memcmp(persistedDescendants, nextTab, count * sizeof(PersistedDescendantEntry)) == 0) {
    return true; // Avoid unnecessary flash writes when descendant routes did not change
  }
  persistedDescOwnerId = ownerPoleId;
  persistedDescCount = count;
  memcpy(persistedDescendants, nextTab, sizeof(persistedDescendants));
#if defined(ARDUINO)
  prefs.begin("mscb_pole", false);
  prefs.putUShort("dsc_own", persistedDescOwnerId);
  prefs.putUChar("dsc_cnt", persistedDescCount);
  if (persistedDescCount > 0) {
    prefs.putBytes("dsc_tab", persistedDescendants,
                   persistedDescCount * sizeof(PersistedDescendantEntry));
  }
  prefs.end();
#endif
  return true;
}

uint8_t PoleStorageManager::loadKnownDescendants(uint16_t expectedOwnerPoleId, uint16_t* outNodeIds,
                                                 uint16_t* outViaChildIds, uint8_t maxCount) const {
  if (!outNodeIds || !outViaChildIds || maxCount == 0 ||
      expectedOwnerPoleId < 0x0002 || expectedOwnerPoleId >= 0xFE00) {
    return 0;
  }
  if (persistedDescOwnerId != expectedOwnerPoleId || persistedDescCount == 0) {
    return 0;
  }
  uint8_t n = (persistedDescCount < maxCount) ? persistedDescCount : maxCount;
  for (uint8_t i = 0; i < n; i++) {
    outNodeIds[i] = persistedDescendants[i].nodeId;
    outViaChildIds[i] = persistedDescendants[i].viaChildId;
  }
  return n;
}

bool PoleStorageManager::isRestoreChallengeConsumed(uint32_t sessTok, uint32_t nonce) const {
  if (sessTok == 0 || nonce == 0) return true;
  for (uint8_t i = 0; i < POLE_CONSUMED_RESTORE_CAP; i++) {
    if (consumedRestores[i].sessionToken == sessTok &&
        consumedRestores[i].nonce == nonce) {
      return true;
    }
  }
  return false;
}

bool PoleStorageManager::markRestoreChallengeConsumed(uint32_t sessTok, uint32_t nonce) {
  if (sessTok == 0 || nonce == 0) return false;
  if (isRestoreChallengeConsumed(sessTok, nonce)) return true;
  consumedRestores[consumedRestoreIdx].sessionToken = sessTok;
  consumedRestores[consumedRestoreIdx].nonce = nonce;
  consumedRestoreIdx = (consumedRestoreIdx + 1) % POLE_CONSUMED_RESTORE_CAP;
#if defined(ARDUINO)
  prefs.begin("mscb_pole", false);
  prefs.putUChar("rst_idx", consumedRestoreIdx);
  prefs.putBytes("rst_ring", consumedRestores, sizeof(consumedRestores));
  prefs.end();
#endif
  return true;
}

void PoleStorageManager::saveRouting(uint16_t priParent, uint16_t bkpParent, uint8_t rank) {
  if (primaryParent == priParent && backupParent == bkpParent && networkRank == rank) {
    return;
  }
  primaryParent = priParent;
  backupParent = bkpParent;
  networkRank = rank;

#if defined(ARDUINO)
  prefs.begin("mscb_pole", false);
  prefs.putUShort("pri_p", primaryParent);
  prefs.putUShort("bkp_p", backupParent);
  prefs.putUChar("rank", networkRank);
  prefs.end();
#endif
}

void PoleStorageManager::setHeartbeatIntervalSec(uint16_t sec) {
  if (sec < 5) sec = 5;
  heartbeatIntervalSec = sec;
#if defined(ARDUINO)
  prefs.begin("mscb_pole", false);
  prefs.putUShort("hb_int", heartbeatIntervalSec);
  prefs.end();
#endif
}

bool PoleStorageManager::loadCalibration(ChannelCalibRecord outRecords[MSCB_TOTAL_CHANNELS_PER_POLE]) {
  if (!outRecords) return false;
#if defined(ARDUINO)
  prefs.begin("mscb_cal", true);
  size_t bytesRead = prefs.getBytes("cal_tab", outRecords, sizeof(ChannelCalibRecord) * MSCB_TOTAL_CHANNELS_PER_POLE);
  prefs.end();
  return (bytesRead == sizeof(ChannelCalibRecord) * MSCB_TOTAL_CHANNELS_PER_POLE);
#else
  return false;
#endif
}

bool PoleStorageManager::saveCalibration(const ChannelCalibRecord inRecords[MSCB_TOTAL_CHANNELS_PER_POLE]) {
  if (!inRecords) return false;
#if defined(ARDUINO)
  prefs.begin("mscb_cal", false);
  size_t bytesWritten = prefs.putBytes("cal_tab", inRecords, sizeof(ChannelCalibRecord) * MSCB_TOTAL_CHANNELS_PER_POLE);
  prefs.end();
  return (bytesWritten == sizeof(ChannelCalibRecord) * MSCB_TOTAL_CHANNELS_PER_POLE);
#else
  return true;
#endif
}

uint32_t PoleStorageManager::getFeederSwitchCount(uint8_t feederIdx) const {
  if (feederIdx >= 6) return 0;
  return switchCounts[feederIdx];
}

void PoleStorageManager::incrementFeederSwitchCount(uint8_t feederIdx) {
  if (feederIdx >= 6) return;
  switchCounts[feederIdx]++;
#if defined(ARDUINO)
  // Save periodically or on shutdown
  prefs.begin("mscb_pole", false);
  prefs.putBytes("sw_cnt", switchCounts, sizeof(switchCounts));
  prefs.end();
#endif
}

void PoleStorageManager::logFault(uint8_t faultCode, uint8_t feederId, float val, const char* desc) {
#if defined(ARDUINO)
  Serial.printf("[FAULT_LOG] Code %u | Feeder %u | Val %0.2f | %s\n",
                faultCode, feederId, val, desc ? desc : "UNKNOWN");
#endif
}

bool PoleStorageManager::loadPinConfig(PoleHardwarePinConfig &outConfig) {
#if defined(ARDUINO)
  prefs.begin("mscb_pins", true);
  size_t len = prefs.getBytes("pin_cfg", &outConfig, sizeof(PoleHardwarePinConfig));
  prefs.end();
  if (len == sizeof(PoleHardwarePinConfig) && validateHardwarePinConfig(outConfig)) {
    return true;
  }
#endif
  outConfig = getDefaultHardwarePinConfig();
  return false;
}

bool PoleStorageManager::savePinConfig(const PoleHardwarePinConfig &inConfig) {
  if (!validateHardwarePinConfig(inConfig)) return false;
#if defined(ARDUINO)
  prefs.begin("mscb_pins", false);
  size_t written = prefs.putBytes("pin_cfg", &inConfig, sizeof(PoleHardwarePinConfig));
  prefs.end();
  return (written == sizeof(PoleHardwarePinConfig));
#else
  return true;
#endif
}

bool PoleStorageManager::isFeederDeactivated(uint8_t feederId1Based) const {
  if (feederId1Based < 1 || feederId1Based > 6) return false;
  return (deactivatedFeederMask & (uint8_t)(1U << (feederId1Based - 1))) != 0;
}

void PoleStorageManager::setFeederDeactivated(uint8_t feederId1Based, bool deactivated) {
  if (feederId1Based < 1 || feederId1Based > 6) return;
  uint8_t bit = (uint8_t)(1U << (feederId1Based - 1));
  uint8_t nextMask = deactivated ? (uint8_t)(deactivatedFeederMask | bit)
                                 : (uint8_t)(deactivatedFeederMask & (uint8_t)~bit);
  if (nextMask == deactivatedFeederMask) return;
  deactivatedFeederMask = nextMask;
#if defined(ARDUINO)
  prefs.begin("mscb_pole", false);
  prefs.putUChar("fdr_lock", deactivatedFeederMask);
  prefs.end();
#endif
}

void PoleStorageManager::onRxReplaySyncCallback(const PersistentRxReplayRecord *bank0,
                                                const PersistentRxReplayRecord *bank1,
                                                void *ctx) {
  PoleStorageManager *self = static_cast<PoleStorageManager*>(ctx);
  if (self) {
    self->syncRxReplayBanks(bank0, bank1);
  }
}

void PoleStorageManager::syncRxReplayBanks(const PersistentRxReplayRecord *bank0,
                                             const PersistentRxReplayRecord *bank1) {
#if defined(ARDUINO)
  if (!bank0 || !bank1) return;
  prefs.begin("mscb_pole", false);
  prefs.putBytes("rx_rep0", bank0, sizeof(PersistentRxReplayRecord));
  prefs.putBytes("rx_rep1", bank1, sizeof(PersistentRxReplayRecord));
  prefs.end();
#else
  (void)bank0;
  (void)bank1;
#endif
}

bool PoleStorageManager::reprovisionRxReplayStorage() {
  replayProtector.setRxSyncCallback(&PoleStorageManager::onRxReplaySyncCallback, this);
  return replayProtector.reprovisionReceiverStorage(&rxReplayBank0, &rxReplayBank1);
}
