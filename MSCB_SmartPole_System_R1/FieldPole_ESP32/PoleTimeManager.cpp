/**
 * @file PoleTimeManager.cpp
 * @brief MSCB Smart Pole Node - Authenticated Mesh Time Synchronization Implementation
 * @version 1.0.0
 */

#include "PoleTimeManager.h"
#include <stdio.h>

PoleTimeManager poleTimeMgr;

PoleTimeManager::PoleTimeManager() :
  epochAnchorSec(0),
  localAnchorMs(0),
  lastSequenceNumber(0),
  lastSyncState(TIME_SYNC_UNSYNCED),
  synced(false)
{
}

void PoleTimeManager::begin() {
  // Safe initial state: Clock is unsynchronized until authenticated frame arrives
  epochAnchorSec = 0;
  localAnchorMs = millis();
  lastSequenceNumber = 0;
  lastSyncState = TIME_SYNC_UNSYNCED;
  synced = false;
}

bool PoleTimeManager::processTimeSyncPayload(const PktTimeSyncPayload &pkt,
                                             PktTimeSyncAckPayload *outAck) {
  if (outAck) {
    memset(outAck, 0, sizeof(PktTimeSyncAckPayload));
    outAck->sequenceNumber = pkt.sequenceNumber;
    outAck->syncedEpochSec = pkt.epochSec;
    outAck->status = TIME_SYNC_ACK_REJECTED_AUTH;
  }

  // 1. Cryptographic validation: Verify HMAC, network ID, gateway ID, and epoch threshold
  if (!cmdSecurity.verifyTimeSyncPacket(pkt)) {
    lastSyncState = TIME_SYNC_FAILED;
    if (outAck) {
      outAck->status = (pkt.epochSec < 1700000000UL) ? TIME_SYNC_ACK_REJECTED_EPOCH
                                                     : TIME_SYNC_ACK_REJECTED_AUTH;
    }
    #if defined(ARDUINO)
    Serial.println(F("[TIME_SYNC] ❌ Time sync rejected: Invalid HMAC or unauthenticated packet."));
    #endif
    return false;
  }

  // 2. Anti-replay and negative time jump guard
  if (synced && pkt.sequenceNumber <= lastSequenceNumber) {
    lastSyncState = isTimeSynced() ? TIME_SYNC_CONFIRMED : TIME_SYNC_FAILED;
    if (outAck) {
      outAck->status = TIME_SYNC_ACK_REJECTED_STALE;
      outAck->syncedEpochSec = getCurrentEpoch();
    }
    #if defined(ARDUINO)
    Serial.printf("[TIME_SYNC] ⚠️ Time sync ignored: Replay or stale sequence %lu <= %lu\n",
                  (unsigned long)pkt.sequenceNumber, (unsigned long)lastSequenceNumber);
    #endif
    return false;
  }

  // 3. Anchor real UTC epoch with local monotonic time
  epochAnchorSec = pkt.epochSec;
  localAnchorMs = millis();
  lastSequenceNumber = pkt.sequenceNumber;
  lastSyncState = TIME_SYNC_CONFIRMED;
  synced = true;

  if (outAck) {
    outAck->status = TIME_SYNC_ACK_OK;
    outAck->syncedEpochSec = epochAnchorSec;
  }

  #if defined(ARDUINO)
  Serial.printf("[TIME_SYNC] ✅ Authenticated mesh time synced! UTC Epoch: %lu | Seq: %lu\n",
                (unsigned long)epochAnchorSec, (unsigned long)lastSequenceNumber);
  #endif
  return true;
}

TimeSyncNodeState PoleTimeManager::getSyncState() const {
  if (isTimeSynced()) return TIME_SYNC_CONFIRMED;
  return (lastSyncState == TIME_SYNC_FAILED) ? TIME_SYNC_FAILED : TIME_SYNC_UNSYNCED;
}

bool PoleTimeManager::isTimeSynced() const {
  if (!synced) return false;
  if (epochAnchorSec < 1700000000UL) return false;
  // Check anchor freshness
  if (millis() - localAnchorMs > POLE_MAX_TIME_SYNC_AGE_MS) {
    return false;
  }
  return true;
}

uint32_t PoleTimeManager::getCurrentEpoch() const {
  if (!isTimeSynced()) {
    return 0;
  }
  uint32_t elapsedSec = (millis() - localAnchorMs) / 1000UL;
  return epochAnchorSec + elapsedSec;
}

void PoleTimeManager::invalidateSync() {
  synced = false;
  epochAnchorSec = 0;
  lastSyncState = TIME_SYNC_UNSYNCED;
}
