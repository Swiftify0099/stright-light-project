/**
 * @file PoleMeshRouter.cpp
 * @brief MSCB Smart Pole Node - Multi-Hop Mesh Router & Dynamic Parent
 * Selection Implementation
 * @version 1.0.0
 */

#include "PoleMeshRouter.h"
#include "PoleRegistrationClient.h"
#include "PoleTimeManager.h"
#include <string.h>

PoleMeshRouter poleMesh;

PoleMeshRouter::PoleMeshRouter()
    : state(ROUTING_UNINITIALIZED), myNodeId(POLE_UNASSIGNED_NODE_ADDRESS),
      primaryParent(0), backupParent(0),
      myRank(255), seqCounter(1), lastParentPacketMs(0), lastBeaconMs(0),
      lastBeaconRxMs(0), initialBeaconSent(false), lastPrimaryBeaconTs(0),
      routeChangeHeartbeatPending(false), lastRouteChangeHeartbeatMs(0),
      lastParentSwitchMs(0), adminHoldUntilMs(0), lastOrphanRecoveryMs(0),
      packetsForwarded(0), packetsDropped(0),
      packetsDroppedSelfLoop(0), packetsDroppedHopLimit(0),
      packetsDroppedMalformed(0), packetsDroppedDuplicate(0),
      packetsDroppedRouting(0), packetsDroppedAuth(0),
      neighborCount(0), childCount(0), knownDescendantCount(0), knownDescendantIdx(0),
      pendingEventHead(0), pendingEventTail(0), pendingEventCount(0),
      hasLastPropagatedChildEventFrame(false),
      dupCacheIdx(0), reverseRouteIdx(0) {
  memset(failedCooldowns, 0, sizeof(failedCooldowns));
  memset(neighbors, 0, sizeof(neighbors));
  memset(trackedChildren, 0, sizeof(trackedChildren));
  memset(knownDescendants, 0, sizeof(knownDescendants));
  memset(pendingChildEvents, 0, sizeof(pendingChildEvents));
  memset(&lastPropagatedChildEventFrame, 0, sizeof(lastPropagatedChildEventFrame));
  memset(dupCache, 0, sizeof(dupCache));
  memset(reverseRoutes, 0, sizeof(reverseRoutes));
}

bool PoleMeshRouter::setNodeIdentity(uint16_t newId, uint16_t newParent, uint8_t newRank) {
  if (!mscbIsValidAssignedPoleId(newId)) return false;
  if (newId == MSCB_GATEWAY_NODE_ID || newId == MSCB_BROADCAST_NODE_ID) return false;
  if (newParent == newId || newParent == MSCB_BROADCAST_NODE_ID || newParent >= MSCB_EPHEMERAL_JOIN_MIN) {
    return false;
  }

  uint16_t oldId = myNodeId;
  myNodeId = newId;
  if (newParent != 0) {
    primaryParent = newParent;
    if (backupParent == primaryParent || backupParent == myNodeId) {
      backupParent = 0;
    }
    myRank = (newRank >= 1 && newRank <= MESH_MAX_HOPS) ? newRank : 1;
    state = ROUTING_CONNECTED;
  } else {
    primaryParent = 0;
    backupParent = 0;
    myRank = 255;
    state = ROUTING_SEARCHING;
  }

  // Flush duplicate cache to prevent suppressing packets for or from new ID
  memset(dupCache, 0, sizeof(dupCache));
  dupCacheIdx = 0;
  initialBeaconSent = false;
  lastPrimaryBeaconTs = 0;
  lastParentPacketMs = millis();
  lastParentSwitchMs = lastParentPacketMs;
  adminHoldUntilMs = 0;
  if (state == ROUTING_CONNECTED && primaryParent != 0) {
    requestImmediateBeacon();
  }

  Serial.printf("[MESH] Runtime Node Identity updated: 0x%04X -> 0x%04X (Parent: 0x%04X, Rank: %u)\n",
                oldId, myNodeId, primaryParent, myRank);
  return true;
}

void PoleMeshRouter::resetToUnassignedIdentity(const uint8_t mac[6], bool preserveRecoveryRoute) {
  myNodeId = mscbIsValidMac(mac, false) ? mscbMakeEphemeralJoinAddr(mac) : POLE_UNASSIGNED_NODE_ADDRESS;
  if (preserveRecoveryRoute) {
    if (primaryParent == myNodeId || primaryParent == MSCB_BROADCAST_NODE_ID ||
        primaryParent >= MSCB_EPHEMERAL_JOIN_MIN) {
      primaryParent = 0;
    }
    if (backupParent == primaryParent || backupParent == myNodeId ||
        backupParent == MSCB_BROADCAST_NODE_ID || backupParent >= MSCB_EPHEMERAL_JOIN_MIN) {
      backupParent = 0;
    }
    myRank = 255;
    state = ROUTING_SEARCHING;
  } else {
    primaryParent = 0;
    backupParent = 0;
    myRank = 255;
    state = ROUTING_SEARCHING;
  }
  childCount = 0;
  memset(trackedChildren, 0, sizeof(trackedChildren));
  knownDescendantCount = 0;
  knownDescendantIdx = 0;
  memset(knownDescendants, 0, sizeof(knownDescendants));
  initialBeaconSent = false;
  lastPrimaryBeaconTs = 0;
  routeChangeHeartbeatPending = false;
  memset(dupCache, 0, sizeof(dupCache));
  dupCacheIdx = 0;
}

bool PoleMeshRouter::begin() {
  NodeRegClientState regSt = poleStorage.getRegState();
  bool hasAssignedRole =
      poleStorage.isRegistered() ||
      regSt == REG_CLIENT_WAITING_FOR_HANDSHAKE ||
      regSt == REG_CLIENT_APPROVAL_RECEIVED;
  bool isRevokedRecovery = poleStorage.isRevokedLocked();

  if (hasAssignedRole) {
    uint16_t storedId = poleStorage.getAssignedPoleId();
    myNodeId = mscbIsValidAssignedPoleId(storedId) ? storedId : POLE_UNASSIGNED_NODE_ADDRESS;
    primaryParent = poleStorage.getPrimaryParent();
    backupParent = poleStorage.getBackupParent();
    myRank = poleStorage.getNetworkRank();
  } else {
    myNodeId = mscbIsValidMac(poleRegClient.getMacAddress(), false)
                   ? mscbMakeEphemeralJoinAddr(poleRegClient.getMacAddress())
                   : POLE_UNASSIGNED_NODE_ADDRESS;
    if (isRevokedRecovery) {
      primaryParent = poleStorage.getPrimaryParent();
      backupParent = poleStorage.getBackupParent();
      myRank = 255;
    } else {
      primaryParent = 0;
      backupParent = 0;
      myRank = 255;
    }
  }

  if (primaryParent == myNodeId || primaryParent == MSCB_BROADCAST_NODE_ID ||
      primaryParent >= MSCB_EPHEMERAL_JOIN_MIN) {
    primaryParent = 0;
  }
  if (backupParent == primaryParent || backupParent == myNodeId ||
      backupParent == MSCB_BROADCAST_NODE_ID || backupParent >= MSCB_EPHEMERAL_JOIN_MIN) {
    backupParent = 0;
  }
  if (!hasAssignedRole || primaryParent == 0 || myRank == 0 || myRank > MESH_MAX_HOPS) {
    if (!isRevokedRecovery) {
      primaryParent = 0;
      backupParent = 0;
    }
    myRank = 255;
    state = ROUTING_SEARCHING;
  } else {
    state = ROUTING_CONNECTED;
  }

#if defined(ARDUINO) && defined(ESP32)
  seqCounter = (uint16_t)((esp_random() & 0x7FFFU) | 1U);
#endif

  memset(dupCache, 0, sizeof(dupCache));
  dupCacheIdx = 0;
  memset(reverseRoutes, 0, sizeof(reverseRoutes));
  reverseRouteIdx = 0;
  lastParentPacketMs = millis();
  lastBeaconMs = millis();
  lastBeaconRxMs = 0;
  initialBeaconSent = false;
  lastPrimaryBeaconTs = 0;
  routeChangeHeartbeatPending = false;
  lastRouteChangeHeartbeatMs = 0;
  lastParentSwitchMs = lastParentPacketMs;
  adminHoldUntilMs = 0;
  lastOrphanRecoveryMs = 0;
  memset(failedCooldowns, 0, sizeof(failedCooldowns));

  // Restore direct child routes across Sub-Gateway reboots only for the singleton global router
  if (this == &poleMesh && hasAssignedRole && !isRevokedRecovery && mscbIsValidAssignedPoleId(myNodeId)) {
    uint16_t restoredIds[MESH_MAX_TRACKED_CHILDREN];
    uint8_t restoredCount = poleStorage.loadTrackedChildIds(myNodeId, restoredIds, MESH_MAX_TRACKED_CHILDREN);
    for (uint8_t i = 0; i < restoredCount && childCount < MESH_MAX_TRACKED_CHILDREN; i++) {
      uint16_t cid = restoredIds[i];
      if (!mscbIsValidAssignedPoleId(cid) || cid == myNodeId || cid == primaryParent) {
        continue;
      }
      if (findTrackedChild(cid) != nullptr) {
        continue;
      }
      uint8_t idx = childCount++;
      trackedChildren[idx].childPoleId = cid;
      trackedChildren[idx].lastSeenMs = lastParentPacketMs;
      trackedChildren[idx].lastHeartbeatEpoch = 0;
      trackedChildren[idx].lastSeqNumber = 0;
      trackedChildren[idx].lastRssi = 0;
      trackedChildren[idx].lastSnr = 0;
      trackedChildren[idx].state = CHILD_STATE_ONLINE;
      trackedChildren[idx].missedPings = 0;
      trackedChildren[idx].reportedFault = false;
    }

    uint16_t restDescNodes[16];
    uint16_t restDescVias[16];
    uint8_t restDescCnt = poleStorage.loadKnownDescendants(myNodeId, restDescNodes, restDescVias, 16);
    uint32_t restNowMs = millis();
    for (uint8_t i = 0; i < restDescCnt && knownDescendantCount < MESH_MAX_KNOWN_DESCENDANTS; i++) {
      uint16_t nid = restDescNodes[i];
      uint16_t vid = restDescVias[i];
      if (!mscbIsValidAssignedPoleId(nid) || !mscbIsValidAssignedPoleId(vid) ||
          nid == myNodeId || nid == primaryParent || nid == vid ||
          vid == myNodeId || vid == primaryParent ||
          findTrackedChild(nid) != nullptr) {
        continue;
      }
      bool dup = false;
      for (uint8_t k = 0; k < knownDescendantCount; k++) {
        if (knownDescendants[k].nodeId == nid) {
          dup = true;
          break;
        }
      }
      if (!dup) {
        uint8_t dIdx = knownDescendantCount++;
        knownDescendants[dIdx].nodeId = nid;
        knownDescendants[dIdx].viaChildId = vid;
        knownDescendants[dIdx].lastSeenMs = restNowMs;
      }
    }
  }
  return true;
}

void PoleMeshRouter::requestImmediateBeacon() {
  uint32_t now = millis();
  initialBeaconSent = false;
  lastBeaconMs = (now >= 1500UL) ? (now - 1500UL) : 0;
}

bool PoleMeshRouter::consumeHeartbeatTrigger() {
  if (!routeChangeHeartbeatPending) return false;
  uint32_t now = millis();
  if (lastRouteChangeHeartbeatMs != 0 && (uint32_t)(now - lastRouteChangeHeartbeatMs) < 300UL) {
    return false;
  }
  routeChangeHeartbeatPending = false;
  lastRouteChangeHeartbeatMs = now;
  return true;
}

int PoleMeshRouter::findNeighborIndex(uint16_t nodeAddr) const {
  for (uint8_t i = 0; i < neighborCount; i++) {
    if (neighbors[i].nodeAddress == nodeAddr) {
      return (int)i;
    }
  }
  return -1;
}

int16_t PoleMeshRouter::calculateLinkScore(int16_t rssi, int8_t snr,
                                           uint8_t rank) const {
  // Higher score is better. Penalize high ranks to prevent long paths.
  // Base RSSI (-120 to -30 dBm) + (SNR * 2) - (rank * 15)
  return (int16_t)(rssi + (snr * 2) - (rank * 15));
}

void PoleMeshRouter::recordFailedParentCooldown(uint16_t parentId, uint32_t nowMs) {
  if (parentId == 0) return;
  int slot = -1;
  uint32_t oldest = 0xFFFFFFFFUL;
  int oldestIdx = 0;
  for (uint8_t i = 0; i < MESH_MAX_FAILED_COOLDOWNS; i++) {
    if (failedCooldowns[i].nodeId == parentId) {
      slot = (int)i;
      break;
    }
    if (failedCooldowns[i].nodeId == 0 || (int32_t)(nowMs - failedCooldowns[i].untilMs) >= 0) {
      if (slot < 0) slot = (int)i;
    }
    if (failedCooldowns[i].untilMs < oldest) {
      oldest = failedCooldowns[i].untilMs;
      oldestIdx = (int)i;
    }
  }
  if (slot < 0) slot = oldestIdx;
  failedCooldowns[slot].nodeId = parentId;
  failedCooldowns[slot].untilMs = nowMs + MESH_FAILED_PARENT_COOLDOWN_MS;
}

void PoleMeshRouter::clearFailedParentCooldown(uint16_t parentId) {
  if (parentId == 0) return;
  for (uint8_t i = 0; i < MESH_MAX_FAILED_COOLDOWNS; i++) {
    if (failedCooldowns[i].nodeId == parentId) {
      failedCooldowns[i].nodeId = 0;
      failedCooldowns[i].untilMs = 0;
    }
  }
}

bool PoleMeshRouter::isParentInCooldown(uint16_t parentId, uint32_t nowMs) const {
  if (parentId == 0) return false;
  for (uint8_t i = 0; i < MESH_MAX_FAILED_COOLDOWNS; i++) {
    if (failedCooldowns[i].nodeId == parentId &&
        failedCooldowns[i].untilMs != 0 &&
        (int32_t)(failedCooldowns[i].untilMs - nowMs) > 0) {
      return true;
    }
  }
  return false;
}

int16_t PoleMeshRouter::calculateNeighborScore(const MeshNeighbor &n, uint32_t nowMs) const {
  int32_t score = calculateLinkScore(n.emaRssi, n.emaSnr, n.rank);

  // Direct Main Gateway preference when RF link quality is sufficient
  if (n.nodeAddress == MSCB_GATEWAY_NODE_ID &&
      n.emaRssi >= MESH_GW_DIRECT_MIN_RSSI &&
      n.emaSnr >= MESH_GW_DIRECT_MIN_SNR &&
      !isParentInCooldown(n.nodeAddress, nowMs)) {
    score += 8;
  }

  // Child capacity awareness: avoid saturating full Sub-Gateways
  if (n.nodeAddress != MSCB_GATEWAY_NODE_ID && n.nodeAddress != primaryParent) {
    if (n.capacitySlotsFree == 0) {
      score -= 80;
    } else if (n.capacitySlotsFree <= 2) {
      score -= 10;
    }
  }

  // Delivery reliability tracking (consecutive and historical TX/ACK failures)
  int32_t consecPen = (int32_t)n.consecutiveTxFailures * 20;
  if (consecPen > 60) consecPen = 60;
  score -= consecPen;
  if (n.txAttempts >= 4) {
    score -= (int32_t)(((uint32_t)n.txFailures * 30UL) / n.txAttempts);
  }

  // Cooldown penalty for recently failed parent to stop immediate ping-pong recovery
  if (isParentInCooldown(n.nodeAddress, nowMs)) {
    score -= 100;
  }

  if (score > 30000) score = 30000;
  if (score < -30000) score = -30000;
  return (int16_t)score;
}

bool PoleMeshRouter::canVoluntarilySwitchParent(int candIdx, int curPriIdx, uint32_t nowMs) const {
  if (candIdx < 0 || curPriIdx < 0 || candIdx >= neighborCount || curPriIdx >= neighborCount) {
    return false;
  }
  const MeshNeighbor &cand = neighbors[candIdx];
  const MeshNeighbor &cur  = neighbors[curPriIdx];
  if (cand.nodeAddress == cur.nodeAddress) return false;

  // Respect admin lock hold-down unless current parent actually timed out
  if (adminHoldUntilMs != 0 && (int32_t)(adminHoldUntilMs - nowMs) > 0) {
    return false;
  }
  // Respect anti-flap hold-down timer between voluntary route switches
  if (lastParentSwitchMs != 0 &&
      (uint32_t)(nowMs - lastParentSwitchMs) < MESH_PARENT_SWITCH_HOLD_DOWN_MS) {
    return false;
  }
  // Require consecutive confirmation packets & no failure cooldown on candidate
  if (cand.packetsReceived < MESH_BEACON_CONFIRM_COUNT) {
    return false;
  }
  if (isParentInCooldown(cand.nodeAddress, nowMs)) {
    return false;
  }
  if (cand.nodeAddress != MSCB_GATEWAY_NODE_ID && cand.capacitySlotsFree == 0) {
    return false;
  }

  int16_t candScore = calculateNeighborScore(cand, nowMs);
  int16_t curScore  = calculateNeighborScore(cur, nowMs);
  return (candScore >= (int16_t)(curScore + MESH_PARENT_HYSTERESIS_MARGIN));
}

void PoleMeshRouter::removeNeighbor(uint16_t nodeAddr) {
  int idx = findNeighborIndex(nodeAddr);
  if (idx < 0) return;
  for (uint8_t i = (uint8_t)idx; i + 1 < neighborCount; i++) {
    neighbors[i] = neighbors[i + 1];
  }
  if (neighborCount > 0) {
    memset(&neighbors[neighborCount - 1], 0, sizeof(MeshNeighbor));
    neighborCount--;
  }
}

void PoleMeshRouter::persistTrackedRouteTables() {
  if (this != &poleMesh || !mscbIsValidAssignedPoleId(myNodeId)) {
    return;
  }
  uint16_t ids[MESH_MAX_TRACKED_CHILDREN];
  for (uint8_t k = 0; k < childCount; k++) {
    ids[k] = trackedChildren[k].childPoleId;
  }
  poleStorage.saveTrackedChildIds(myNodeId, ids, childCount);

  uint16_t descNodes[16];
  uint16_t descVias[16];
  uint8_t descCnt = (knownDescendantCount <= 16) ? knownDescendantCount : 16;
  for (uint8_t d = 0; d < descCnt; d++) {
    descNodes[d] = knownDescendants[d].nodeId;
    descVias[d] = knownDescendants[d].viaChildId;
  }
  poleStorage.saveKnownDescendants(myNodeId, descNodes, descVias, descCnt);
}

void PoleMeshRouter::removeTrackedChild(uint16_t childId) {
  if (childId == 0) return;
  bool removed = false;
  for (uint8_t i = 0; i < childCount; i++) {
    if (trackedChildren[i].childPoleId == childId) {
      for (uint8_t j = i; j + 1 < childCount; j++) {
        trackedChildren[j] = trackedChildren[j + 1];
      }
      childCount--;
      memset(&trackedChildren[childCount], 0, sizeof(TrackedChildNode));
      removed = true;
      break;
    }
  }
  if (removed) {
    persistTrackedRouteTables();
  }
}

void PoleMeshRouter::removeKnownDescendant(uint16_t nodeId) {
  if (nodeId == 0) return;
  bool removed = false;
  for (uint8_t i = 0; i < knownDescendantCount; i++) {
    if (knownDescendants[i].nodeId == nodeId) {
      for (uint8_t j = i; j + 1 < knownDescendantCount; j++) {
        knownDescendants[j] = knownDescendants[j + 1];
      }
      knownDescendantCount--;
      memset(&knownDescendants[knownDescendantCount], 0, sizeof(KnownDescendantEntry));
      if (knownDescendantCount == 0) {
        knownDescendantIdx = 0;
      } else {
        knownDescendantIdx %= knownDescendantCount;
      }
      removed = true;
      break;
    }
  }
  if (removed) {
    persistTrackedRouteTables();
  }
}

void PoleMeshRouter::recordKnownDescendant(uint16_t nodeId, uint16_t viaChildId) {
  if (nodeId == 0 || nodeId == myNodeId || nodeId == MSCB_GATEWAY_NODE_ID ||
      nodeId == MSCB_BROADCAST_NODE_ID || viaChildId == 0 || viaChildId == myNodeId ||
      nodeId == viaChildId) {
    return;
  }
  uint32_t now = millis();
  for (uint8_t i = 0; i < knownDescendantCount; i++) {
    if (knownDescendants[i].nodeId == nodeId) {
      bool changed = (knownDescendants[i].viaChildId != viaChildId);
      knownDescendants[i].viaChildId = viaChildId;
      knownDescendants[i].lastSeenMs = now;
      if (changed) {
        persistTrackedRouteTables();
      }
      return;
    }
  }
  if (knownDescendantCount < MESH_MAX_KNOWN_DESCENDANTS) {
    uint8_t slot = knownDescendantCount++;
    knownDescendants[slot].nodeId = nodeId;
    knownDescendants[slot].viaChildId = viaChildId;
    knownDescendants[slot].lastSeenMs = now;
  } else {
    uint8_t slot = knownDescendantIdx % MESH_MAX_KNOWN_DESCENDANTS;
    knownDescendantIdx = (knownDescendantIdx + 1) % MESH_MAX_KNOWN_DESCENDANTS;
    knownDescendants[slot].nodeId = nodeId;
    knownDescendants[slot].viaChildId = viaChildId;
    knownDescendants[slot].lastSeenMs = now;
  }
  persistTrackedRouteTables();
}

bool PoleMeshRouter::isKnownDescendant(uint16_t nodeId) const {
  if (nodeId == 0 || nodeId == MSCB_GATEWAY_NODE_ID) return false;
  if (findTrackedChild(nodeId) != nullptr) return true;
  uint32_t now = millis();
  for (uint8_t i = 0; i < knownDescendantCount; i++) {
    if (knownDescendants[i].nodeId == nodeId &&
        (uint32_t)(now - knownDescendants[i].lastSeenMs) <= (MESH_PARENT_TIMEOUT_MS * 2UL)) {
      return true;
    }
  }
  return false;
}

uint16_t PoleMeshRouter::lookupDescendantNextHop(uint16_t dstNodeId) const {
  if (findTrackedChild(dstNodeId) != nullptr) return dstNodeId;
  uint32_t now = millis();
  for (uint8_t i = 0; i < knownDescendantCount; i++) {
    if (knownDescendants[i].nodeId == dstNodeId &&
        (uint32_t)(now - knownDescendants[i].lastSeenMs) <= (MESH_PARENT_TIMEOUT_MS * 2UL)) {
      return knownDescendants[i].viaChildId;
    }
  }
  return 0;
}

bool PoleMeshRouter::wouldCreateCycle(uint16_t candidateNode) const {
  if (candidateNode == 0 || candidateNode == myNodeId ||
      candidateNode == MSCB_BROADCAST_NODE_ID) {
    return true;
  }
  if (candidateNode == MSCB_GATEWAY_NODE_ID) {
    return false;
  }
  if (isKnownDescendant(candidateNode)) {
    return true;
  }

  uint16_t visited[MESH_MAX_HOPS + 4];
  uint8_t visitedCount = 0;
  uint16_t curr = candidateNode;

  for (uint8_t depth = 0; depth < MESH_MAX_HOPS + 2; depth++) {
    if (curr == 0 || curr == myNodeId || isKnownDescendant(curr)) {
      return true;
    }
    if (curr == MSCB_GATEWAY_NODE_ID) {
      return false;
    }
    for (uint8_t v = 0; v < visitedCount; v++) {
      if (visited[v] == curr) return true;
    }
    if (visitedCount < (uint8_t)(sizeof(visited) / sizeof(visited[0]))) {
      visited[visitedCount++] = curr;
    }
    int nIdx = findNeighborIndex(curr);
    if (nIdx < 0) {
      return false;
    }
    uint16_t nextP = neighbors[nIdx].primaryParent;
    if (nextP == curr || nextP == myNodeId || isKnownDescendant(nextP)) {
      return true;
    }
    curr = nextP;
  }
  return true;
}

void PoleMeshRouter::updateNeighborsFromBeacon(uint16_t sender, uint8_t rank,
                                               uint16_t priParent, int16_t rssi,
                                               int8_t snr, uint8_t capacitySlotsFree) {
  auto invalidateSenderIfCached = [this](uint16_t addr) {
    removeNeighbor(addr);
    if (addr == backupParent) {
      backupParent = 0;
    }
    if (addr == primaryParent) {
      triggerFailover();
    }
  };

  // Reject self, broadcast, or zero/ephemeral sender IDs
  if (sender == myNodeId || sender == 0 || sender == MSCB_BROADCAST_NODE_ID ||
      sender >= MSCB_EPHEMERAL_JOIN_MIN) {
    return;
  }

  // Strict rank validation (R3.2.2 P0):
  // Gateway MUST remain rank 0 with parent 0
  if (sender == MSCB_GATEWAY_NODE_ID && (rank != 0 || priParent != 0)) {
    invalidateSenderIfCached(sender);
    return;
  }
  // Field pole cannot be rank 0
  if (sender != MSCB_GATEWAY_NODE_ID && rank == 0) {
    invalidateSenderIfCached(sender);
    return;
  }
  // Rank boundary checks: reject rank >= MESH_MAX_HOPS and boundaries (254, 255)
  if (rank >= MESH_MAX_HOPS || rank >= 254) {
    invalidateSenderIfCached(sender);
    return;
  }
  // Overflow check: increment cannot exceed MESH_MAX_HOPS or wrap to zero
  uint8_t nextRank = (uint8_t)(rank + 1U);
  if (nextRank <= rank || nextRank > MESH_MAX_HOPS || nextRank == 0) {
    invalidateSenderIfCached(sender);
    return;
  }

  // Require a non-parent candidate neighbor to have strictly lower rank while CONNECTED.
  // If our existing primaryParent legitimately stepped deeper (within MESH_MAX_HOPS and loop-free),
  // adjust our own rank instead of dropping the parent link.
  // Special case: when attached directly to Main Gateway (rank 0 -> myRank == 1), still cache
  // loop-free Rank-1 Sub-Gateways so they can serve as backupParent or upgrade targets if GW link is poor.
  bool allowPeerRankOneForDirectGw =
      (state == ROUTING_CONNECTED &&
       myRank == 1 &&
       primaryParent == MSCB_GATEWAY_NODE_ID &&
       rank == 1 &&
       sender != MSCB_GATEWAY_NODE_ID);
  if (state == ROUTING_CONNECTED &&
      myRank >= 1 && myRank <= MESH_MAX_HOPS &&
      rank >= myRank && sender != primaryParent &&
      !allowPeerRankOneForDirectGw) {
    invalidateSenderIfCached(sender);
    return;
  }

  // Transitive cycle and descendant checks:
  if (priParent == myNodeId || priParent == sender || isKnownDescendant(sender) ||
      (priParent != 0 && wouldCreateCycle(priParent))) {
    invalidateSenderIfCached(sender);
    return;
  }

  int idx = findNeighborIndex(sender);
  bool isNewEntry = false;
  if (idx < 0) {
    isNewEntry = true;
    if (neighborCount < MESH_MAX_NEIGHBORS) {
      idx = neighborCount++;
      memset(&neighbors[idx], 0, sizeof(MeshNeighbor));
      neighbors[idx].nodeAddress = sender;
    } else {
      // Evict lowest score neighbor (never evict active primary or backup parent if replaceable)
      uint32_t evNow = millis();
      int lowestIdx = -1;
      int16_t lowestScore = 32000;
      for (uint8_t i = 0; i < neighborCount; i++) {
        if (neighbors[i].nodeAddress == primaryParent || neighbors[i].nodeAddress == backupParent) {
          continue;
        }
        int16_t s = calculateNeighborScore(neighbors[i], evNow);
        if (lowestIdx < 0 || s < lowestScore) {
          lowestScore = s;
          lowestIdx = i;
        }
      }
      if (lowestIdx < 0) lowestIdx = 0;
      idx = lowestIdx;
      memset(&neighbors[idx], 0, sizeof(MeshNeighbor));
      neighbors[idx].nodeAddress = sender;
    }
  }

  uint32_t now = millis();
  neighbors[idx].rank = rank;
  neighbors[idx].primaryParent = priParent;
  neighbors[idx].lastRssi = rssi;
  neighbors[idx].lastSnr = snr;
  if (isNewEntry || neighbors[idx].packetsReceived == 0) {
    neighbors[idx].emaRssi = rssi;
    neighbors[idx].emaSnr = snr;
  } else {
    neighbors[idx].emaRssi = (int16_t)(((int32_t)neighbors[idx].emaRssi * 3 + rssi) / 4);
    neighbors[idx].emaSnr  = (int8_t)(((int16_t)neighbors[idx].emaSnr * 3 + snr) / 4);
  }
  neighbors[idx].capacitySlotsFree = (sender == MSCB_GATEWAY_NODE_ID && capacitySlotsFree == 0)
                                         ? capacitySlotsFree
                                         : capacitySlotsFree;
  neighbors[idx].lastSeenMs = now;
  if (neighbors[idx].packetsReceived < 0xFFFFU) {
    neighbors[idx].packetsReceived++;
  }
  neighbors[idx].linkScore = calculateNeighborScore(neighbors[idx], now);

  if (state == ROUTING_CONNECTED && sender == primaryParent) {
    lastParentPacketMs = now;
    uint8_t newMyRank = (uint8_t)(rank + 1U);
    if (newMyRank != myRank && newMyRank >= 1 && newMyRank <= MESH_MAX_HOPS) {
      myRank = newMyRank;
      if (backupParent != 0) {
        int curBkpIdx = findNeighborIndex(backupParent);
        bool invalidBkpRank = (curBkpIdx < 0) ||
                              (neighbors[curBkpIdx].rank >= myRank &&
                               !(myRank == 1 && primaryParent == MSCB_GATEWAY_NODE_ID &&
                                 neighbors[curBkpIdx].rank == 1));
        if (invalidBkpRank) {
          backupParent = 0;
        }
      }
      poleStorage.saveRouting(primaryParent, backupParent, myRank);
      if (mscbIsValidAssignedPoleId(myNodeId)) {
        routeChangeHeartbeatPending = true;
      }
    }
  }

  // If searching/orphan (or primaryParent == 0), acquire valid route right away.
  // While CONNECTED or FAILOVER: keep backup updated immediately, but guard primary switches
  // with hold-down timers, multi-beacon confirmation & hysteresis margin to stop RSSI flapping.
  if (state == ROUTING_SEARCHING || state == ROUTING_ORPHAN || primaryParent == 0) {
    selectBestParents();
  } else if ((state == ROUTING_CONNECTED || state == ROUTING_FAILOVER) && sender != primaryParent) {
    int curBkpIdx = (backupParent != 0) ? findNeighborIndex(backupParent) : -1;
    bool curBkpMissing = (backupParent == 0 || curBkpIdx < 0 ||
                          (uint32_t)(now - neighbors[curBkpIdx].lastSeenMs) > MESH_PARENT_TIMEOUT_MS);
    bool eligibleRank = (state == ROUTING_FAILOVER)
                            ? (neighbors[idx].rank < MESH_MAX_HOPS)
                            : (neighbors[idx].rank < myRank || allowPeerRankOneForDirectGw);
    if (eligibleRank && !wouldCreateCycle(sender) &&
        (neighbors[idx].capacitySlotsFree > 0 || sender == MSCB_GATEWAY_NODE_ID || sender == backupParent) &&
        (curBkpMissing ||
         (sender != backupParent &&
          calculateNeighborScore(neighbors[idx], now) >=
              (int16_t)(calculateNeighborScore(neighbors[curBkpIdx], now) + 10)))) {
      backupParent = sender;
      poleStorage.saveRouting(primaryParent, backupParent, myRank);
    }

    int curPriIdx = findNeighborIndex(primaryParent);
    bool curPriExpired = (curPriIdx < 0) ||
                         ((uint32_t)(now - neighbors[curPriIdx].lastSeenMs) > MESH_PARENT_TIMEOUT_MS);
    if (state == ROUTING_FAILOVER) {
      if (curPriExpired || canVoluntarilySwitchParent(idx, curPriIdx, now)) {
        selectBestParents();
      }
    } else if (curPriIdx >= 0 && canVoluntarilySwitchParent(idx, curPriIdx, now)) {
      // Proactive stable route recovery / upgrade (e.g. Direct Main Gateway or healthy lower-rank parent)
      selectBestParents();
    }
  }
}

bool PoleMeshRouter::selectBestParents() {
  if (neighborCount == 0)
    return false;

  int bestIdx = -1;
  int secondBestIdx = -1;
  int16_t bestScore = -32000;
  int16_t secondScore = -32000;
  uint32_t now = millis();

  for (uint8_t i = 0; i < neighborCount; i++) {
    // 1. Stale beacon filter: older than MESH_PARENT_TIMEOUT_MS cannot authorize parent selection
    if ((uint32_t)(now - neighbors[i].lastSeenMs) > MESH_PARENT_TIMEOUT_MS)
      continue;

    // 2. Strict rank validation (R3.2.2 P0):
    if (neighbors[i].rank >= MESH_MAX_HOPS || neighbors[i].rank >= 254)
      continue;

    uint8_t candNextRank = (uint8_t)(neighbors[i].rank + 1U);
    if (candNextRank <= neighbors[i].rank || candNextRank > MESH_MAX_HOPS || candNextRank == 0)
      continue;

    // Gateway rank must be 0 with parent 0; field pole cannot be rank 0
    if (neighbors[i].nodeAddress == MSCB_GATEWAY_NODE_ID &&
        (neighbors[i].rank != 0 || neighbors[i].primaryParent != 0))
      continue;
    if (neighbors[i].nodeAddress != MSCB_GATEWAY_NODE_ID && neighbors[i].rank == 0)
      continue;

    // When connected (not in failover), candidate parent must have strictly lower rank than current node,
    // except when attached directly to Main Gateway (myRank == 1), where Rank-1 Sub-Gateways remain valid
    // backup / weak-GW fallback candidates without introducing loops.
    bool peerSubGwForDirectGw = (myRank == 1 &&
                                 primaryParent == MSCB_GATEWAY_NODE_ID &&
                                 neighbors[i].rank == 1 &&
                                 neighbors[i].nodeAddress != MSCB_GATEWAY_NODE_ID);
    if (state == ROUTING_CONNECTED &&
        myRank >= 1 && myRank <= MESH_MAX_HOPS &&
        neighbors[i].rank >= myRank &&
        !peerSubGwForDirectGw)
      continue;

    // 3. Cycle & descendant resistance (direct and transitive)
    if (wouldCreateCycle(neighbors[i].nodeAddress))
      continue;

    int16_t effScore = calculateNeighborScore(neighbors[i], now);
    neighbors[i].linkScore = effScore;

    if (effScore > bestScore) {
      secondBestIdx = bestIdx;
      secondScore = bestScore;
      bestIdx = i;
      bestScore = effScore;
    } else if (effScore > secondScore) {
      secondBestIdx = i;
      secondScore = effScore;
    }
  }

  if (bestIdx >= 0) {
    uint16_t prevParent = primaryParent;
    primaryParent = neighbors[bestIdx].nodeAddress;
    myRank = (uint8_t)(neighbors[bestIdx].rank + 1U);
    state = ROUTING_CONNECTED;

    // Revalidate backup parent independently: distinct, non-cyclic, fresh, within max hops
    if (secondBestIdx >= 0 &&
        neighbors[secondBestIdx].nodeAddress != primaryParent &&
        neighbors[secondBestIdx].nodeAddress != 0 &&
        neighbors[secondBestIdx].nodeAddress != myNodeId &&
        !wouldCreateCycle(neighbors[secondBestIdx].nodeAddress) &&
        neighbors[secondBestIdx].rank < MESH_MAX_HOPS &&
        (uint32_t)(now - neighbors[secondBestIdx].lastSeenMs) <= MESH_PARENT_TIMEOUT_MS) {
      backupParent = neighbors[secondBestIdx].nodeAddress;
    } else {
      backupParent = 0; // Clear backup if no distinct valid candidate exists
    }

    state = ROUTING_CONNECTED;
    poleStorage.saveRouting(primaryParent, backupParent, myRank);
    lastParentPacketMs = now;
    if (primaryParent != prevParent) {
      lastPrimaryBeaconTs = 0;
      lastParentSwitchMs = now;
      if (prevParent != 0 && mscbIsValidAssignedPoleId(myNodeId)) {
        routeChangeHeartbeatPending = true;
      }
    }
    return true;
  }

  return false;
}

void PoleMeshRouter::triggerFailover() {
  uint32_t now = millis();
  uint16_t failedPrimary = primaryParent;
  uint32_t prevParentPacketMs = lastParentPacketMs;
  bool primaryTimedOut = (failedPrimary != 0) &&
                         ((uint32_t)(now - prevParentPacketMs) > MESH_PARENT_TIMEOUT_MS);

  if (failedPrimary != 0) {
    recordFailedParentCooldown(failedPrimary, now);
    int fIdx = findNeighborIndex(failedPrimary);
    if (fIdx >= 0 && (uint32_t)(now - neighbors[fIdx].lastSeenMs) > MESH_PARENT_TIMEOUT_MS) {
      primaryTimedOut = true;
      removeNeighbor(failedPrimary);
    } else if (primaryTimedOut) {
      removeNeighbor(failedPrimary);
    }
  }

  if (backupParent != 0 && backupParent != failedPrimary && backupParent != myNodeId) {
    int bIdx = findNeighborIndex(backupParent);
    if (bIdx >= 0 &&
        (uint32_t)(now - neighbors[bIdx].lastSeenMs) <= MESH_PARENT_TIMEOUT_MS &&
        neighbors[bIdx].rank < MESH_MAX_HOPS &&
        neighbors[bIdx].rank < 254 &&
        (uint8_t)(neighbors[bIdx].rank + 1U) <= MESH_MAX_HOPS &&
        !(neighbors[bIdx].nodeAddress == MSCB_GATEWAY_NODE_ID && neighbors[bIdx].rank != 0) &&
        !(neighbors[bIdx].nodeAddress != MSCB_GATEWAY_NODE_ID && neighbors[bIdx].rank == 0) &&
        !wouldCreateCycle(backupParent)) {
      primaryParent = backupParent;
      backupParent = 0; // Never demote failed primary back into backup slot
      myRank = (uint8_t)(neighbors[bIdx].rank + 1U);
      state = ROUTING_FAILOVER;
      lastParentPacketMs = now;
      lastParentSwitchMs = now;
      lastPrimaryBeaconTs = 0;
      if (mscbIsValidAssignedPoleId(myNodeId)) {
        routeChangeHeartbeatPending = true;
      }
      poleStorage.saveRouting(primaryParent, backupParent, myRank);
      return;
    }
  }

  declareOrphan();
  lastPrimaryBeaconTs = 0;

  // If the primary parent timed out or was evicted as invalid, switch immediately to valid alternate
  bool primaryGoneOrTimedOut = primaryTimedOut ||
                             (failedPrimary != 0 && findNeighborIndex(failedPrimary) < 0);
  if (primaryGoneOrTimedOut && selectBestParents()) {
    state = ROUTING_FAILOVER;
    lastParentSwitchMs = now;
    if (mscbIsValidAssignedPoleId(myNodeId)) {
      routeChangeHeartbeatPending = true;
    }
  }
}

void PoleMeshRouter::declareOrphan() {
  state = ROUTING_ORPHAN;
  primaryParent = 0;
  backupParent = 0;
  myRank = 255; // Unreachable rank
  lastParentSwitchMs = millis();
  adminHoldUntilMs = 0;
}

void PoleMeshRouter::reportParentDeliveryOutcome(uint16_t parentId, bool success) {
  if (parentId == 0) return;
  uint32_t now = millis();
  int idx = findNeighborIndex(parentId);
  if (idx >= 0) {
    if (neighbors[idx].txAttempts < 0xFFFFU) neighbors[idx].txAttempts++;
    if (success) {
      neighbors[idx].consecutiveTxFailures = 0;
      clearFailedParentCooldown(parentId);
      neighbors[idx].lastSeenMs = now;
    } else {
      if (neighbors[idx].txFailures < 0xFFFFU) neighbors[idx].txFailures++;
      if (neighbors[idx].consecutiveTxFailures < 255) neighbors[idx].consecutiveTxFailures++;
    }
    neighbors[idx].linkScore = calculateNeighborScore(neighbors[idx], now);
  }
  if (parentId == primaryParent) {
    if (success) {
      lastParentPacketMs = now;
      clearFailedParentCooldown(parentId);
      if (state == ROUTING_FAILOVER) {
        state = ROUTING_CONNECTED;
      }
    } else if (idx >= 0 &&
               neighbors[idx].consecutiveTxFailures >= MESH_LINK_FAIL_PROACTIVE_THRESHOLD &&
               (state == ROUTING_CONNECTED || state == ROUTING_FAILOVER)) {
      // Only fail over proactively if a distinct fresh valid alternate route exists
      int altIdx = (backupParent != 0 && backupParent != primaryParent)
                       ? findNeighborIndex(backupParent)
                       : -1;
      bool hasValidAlt = (altIdx >= 0 &&
                          (uint32_t)(now - neighbors[altIdx].lastSeenMs) <= MESH_PARENT_TIMEOUT_MS &&
                          !wouldCreateCycle(backupParent));
      if (!hasValidAlt) {
        for (uint8_t i = 0; i < neighborCount; i++) {
          if (neighbors[i].nodeAddress != primaryParent &&
              (uint32_t)(now - neighbors[i].lastSeenMs) <= MESH_PARENT_TIMEOUT_MS &&
              neighbors[i].rank < MESH_MAX_HOPS &&
              !wouldCreateCycle(neighbors[i].nodeAddress) &&
              !isParentInCooldown(neighbors[i].nodeAddress, now)) {
            hasValidAlt = true;
            break;
          }
        }
      }
      if (hasValidAlt) {
        recordFailedParentCooldown(primaryParent, now);
        removeNeighbor(primaryParent);
        triggerFailover();
      }
    }
  }
}

bool PoleMeshRouter::applyAuthorizedParentAssignment(uint16_t newParentId, uint8_t expectedRank,
                                                     uint16_t bkpParentId, uint8_t lockHoldSec) {
  if (!mscbIsValidAssignedPoleId(myNodeId) || newParentId == 0 ||
      newParentId == myNodeId || newParentId == MSCB_BROADCAST_NODE_ID ||
      newParentId >= MSCB_EPHEMERAL_JOIN_MIN ||
      expectedRank == 0 || expectedRank > MESH_MAX_HOPS) {
    return false;
  }
  if (newParentId != MSCB_GATEWAY_NODE_ID && expectedRank == 1) {
    return false;
  }
  if (newParentId == MSCB_GATEWAY_NODE_ID && expectedRank != 1) {
    expectedRank = 1;
  }
  if (wouldCreateCycle(newParentId)) {
    return false;
  }

  uint32_t now = millis();
  uint16_t prevParent = primaryParent;
  primaryParent = newParentId;
  myRank = expectedRank;

  uint16_t effBackup = bkpParentId;
  if (effBackup == 0 && prevParent != 0 && prevParent != newParentId && prevParent != myNodeId &&
      !wouldCreateCycle(prevParent)) {
    int prevIdx = findNeighborIndex(prevParent);
    if (prevIdx >= 0 && neighbors[prevIdx].rank < myRank) {
      effBackup = prevParent;
    }
  }
  if (effBackup == primaryParent || effBackup == myNodeId ||
      effBackup == MSCB_BROADCAST_NODE_ID || effBackup >= MSCB_EPHEMERAL_JOIN_MIN ||
      wouldCreateCycle(effBackup)) {
    effBackup = 0;
  }
  backupParent = effBackup;

  state = ROUTING_CONNECTED;
  lastParentPacketMs = now;
  lastParentSwitchMs = now;
  lastPrimaryBeaconTs = 0;
  adminHoldUntilMs = (lockHoldSec > 0) ? (now + (uint32_t)lockHoldSec * 1000UL) : 0;
  clearFailedParentCooldown(primaryParent);

  int pIdx = findNeighborIndex(primaryParent);
  if (pIdx >= 0) {
    neighbors[pIdx].consecutiveTxFailures = 0;
    neighbors[pIdx].lastSeenMs = now;
  }

  poleStorage.saveRouting(primaryParent, backupParent, myRank);
  routeChangeHeartbeatPending = true;
  requestImmediateBeacon();
  return true;
}

bool PoleMeshRouter::handleSetParentCommand(const PktSetParentCmdPayload &cmd) {
  if (!mscbIsValidAssignedPoleId(myNodeId) || cmd.targetPoleId != myNodeId) {
    return false;
  }
  uint32_t nowEp = poleTimeMgr.getCurrentEpoch();
  CommandAuthResult authRes = cmdSecurity.verifySetParentCommand(cmd, myNodeId, nowEp);

  PktSetParentAckPayload ack;
  memset(&ack, 0, sizeof(ack));
  ack.poleId = myNodeId;
  ack.sequenceNumber = cmd.sequenceNumber;
  uint32_t nowSec = (nowEp >= 1700000000UL) ? nowEp : (uint32_t)(millis() / 1000UL);
  ack.timestampSec = nowSec;

  if (authRes != AUTH_SUCCESS) {
    ack.appliedParentId = primaryParent;
    ack.backupParentId = backupParent;
    ack.appliedRank = myRank;
    ack.status = SET_PARENT_ACK_REJECTED_AUTH;
    if (cmdSecurity.computeSetParentAckAuth(ack, ack.hmacTag)) {
      sendUplinkPacket(PKT_CMD_SET_PARENT_ACK, (const uint8_t *)&ack, sizeof(ack), PRIO_COMMAND);
    }
    return false;
  }

  bool ok = applyAuthorizedParentAssignment(cmd.newParentId, cmd.expectedRank,
                                            cmd.backupParentId, cmd.lockHoldSec);
  ack.appliedParentId = primaryParent;
  ack.backupParentId = backupParent;
  ack.appliedRank = myRank;
  ack.status = ok ? SET_PARENT_ACK_ACCEPTED : SET_PARENT_ACK_REJECTED_CYCLE_RANK;
  if (cmdSecurity.computeSetParentAckAuth(ack, ack.hmacTag)) {
    sendUplinkPacket(PKT_CMD_SET_PARENT_ACK, (const uint8_t *)&ack, sizeof(ack), PRIO_COMMAND);
  }
  return ok;
}

static uint32_t computeMacDupHash(const uint8_t mac[6]) {
  if (!mac) return 0;
  uint32_t h = 2166136261UL;
  for (uint8_t i = 0; i < 6; i++) {
    h ^= mac[i];
    h *= 16777619UL;
  }
  return (h == 0) ? 1UL : h;
}

bool PoleMeshRouter::isDuplicate(uint16_t src, uint16_t seq, uint32_t macHash) {
  uint32_t now = millis();
  for (uint8_t i = 0; i < MESH_DUP_CACHE_SIZE; i++) {
    if (dupCache[i].srcAddress == src &&
        dupCache[i].seqNumber == seq &&
        dupCache[i].macHash == macHash) {
      if ((uint32_t)(now - dupCache[i].timestampMs) <= 10000UL) {
        return true;
      }
      dupCache[i].srcAddress = 0;
    }
  }
  return false;
}

void PoleMeshRouter::addDuplicate(uint16_t src, uint16_t seq, uint32_t macHash) {
  dupCache[dupCacheIdx].srcAddress = src;
  dupCache[dupCacheIdx].seqNumber = seq;
  dupCache[dupCacheIdx].macHash = macHash;
  dupCache[dupCacheIdx].timestampMs = millis();
  dupCacheIdx = (dupCacheIdx + 1) % MESH_DUP_CACHE_SIZE;
}

bool PoleMeshRouter::sendUplinkPacket(uint8_t packetType,
                                      const uint8_t *payload,
                                      uint16_t payloadLen, uint8_t priority) {
  if (payloadLen > MSCB_MAX_PAYLOAD_SIZE)
    return false;
  bool discoveryOrRecoveryUplink =
      (packetType == PKT_REGISTER_REQUEST ||
       packetType == PKT_BEACON_ANNOUNCE ||
       packetType == PKT_ALERT_REVOKED_REAPPEAR ||
       packetType == PKT_CMD_RESTORE_ACK ||
       packetType == PKT_CMD_REVOKE_ACK ||
       packetType == PKT_CMD_DETACH_ACK);
  if (!discoveryOrRecoveryUplink) {
    if (!isGatewayReachable()) {
      return false;
    }
  }

  MeshWireFrame frame;
  memset(&frame, 0, sizeof(MeshWireFrame));

  frame.header.magic[0] = MSCB_PROTOCOL_MAGIC_0;
  frame.header.magic[1] = MSCB_PROTOCOL_MAGIC_1;
  frame.header.version = MSCB_PROTOCOL_VERSION;
  frame.header.type = packetType;
  frame.header.priority = priority;
  frame.header.hopCount = 0;
  frame.header.maxHops = MESH_MAX_HOPS;
  frame.header.seqNumber = seqCounter++;
  frame.header.srcAddress = myNodeId;
  frame.header.dstAddress = MSCB_GATEWAY_NODE_ID;
  bool validPriParent = (primaryParent != 0 && primaryParent != myNodeId &&
                         primaryParent != MSCB_BROADCAST_NODE_ID &&
                         primaryParent < MSCB_EPHEMERAL_JOIN_MIN);
  frame.header.nextHop =
      (validPriParent && packetType != PKT_BEACON_ANNOUNCE) ? primaryParent : MSCB_BROADCAST_NODE_ID;
  frame.header.previousHopAddress = myNodeId; // Authenticated immediate-hop identity (R3.2.2 P0)
  frame.header.payloadLen = payloadLen;

  if (payload && payloadLen > 0) {
    memcpy(frame.payload, payload, payloadLen);
  }
  frame.header.hopAuthToken = cmdSecurity.computeFrameHopAuthToken(frame);

  bool txOk = poleRadio.sendPacket(frame);
  if (!txOk && !discoveryOrRecoveryUplink && validPriParent && frame.header.nextHop == primaryParent) {
    reportParentDeliveryOutcome(primaryParent, false);
  }
  return txOk;
}

static bool extractPacketMacAddress(const MeshWireFrame &frame, uint8_t outMac[6]) {
  if (!outMac) return false;
  switch (frame.header.type) {
    case PKT_REGISTER_REQUEST:
      if (frame.header.payloadLen >= sizeof(PktRegisterRequestPayload)) {
        memcpy(outMac, ((const PktRegisterRequestPayload*)frame.payload)->macAddress, 6);
        return mscbIsValidMac(outMac, false);
      }
      break;
    case PKT_REGISTER_RESPONSE:
      if (frame.header.payloadLen >= sizeof(PktRegisterResponsePayload)) {
        memcpy(outMac, ((const PktRegisterResponsePayload*)frame.payload)->macAddress, 6);
        return mscbIsValidMac(outMac, false);
      }
      break;
    case PKT_CMD_REVOKE_POLE:
      if (frame.header.payloadLen >= sizeof(PktRevokeCmdPayload)) {
        memcpy(outMac, ((const PktRevokeCmdPayload*)frame.payload)->macAddress, 6);
        return mscbIsValidMac(outMac, false);
      }
      break;
    case PKT_CMD_REVOKE_ACK:
      if (frame.header.payloadLen >= sizeof(PktRevokeAckPayload)) {
        memcpy(outMac, ((const PktRevokeAckPayload*)frame.payload)->macAddress, 6);
        return mscbIsValidMac(outMac, false);
      }
      break;
    case PKT_CMD_DETACH_POLE:
      if (frame.header.payloadLen >= sizeof(PktDetachCmdPayload)) {
        memcpy(outMac, ((const PktDetachCmdPayload*)frame.payload)->macAddress, 6);
        return mscbIsValidMac(outMac, false);
      }
      break;
    case PKT_CMD_DETACH_ACK:
      if (frame.header.payloadLen >= sizeof(PktDetachAckPayload)) {
        memcpy(outMac, ((const PktDetachAckPayload*)frame.payload)->macAddress, 6);
        return mscbIsValidMac(outMac, false);
      }
      break;
    case PKT_ALERT_REVOKED_REAPPEAR:
      if (frame.header.payloadLen >= sizeof(PktRevokedReappearPayload)) {
        memcpy(outMac, ((const PktRevokedReappearPayload*)frame.payload)->macAddress, 6);
        return mscbIsValidMac(outMac, false);
      }
      break;
    case PKT_CMD_RESTORE_CHALLENGE:
      if (frame.header.payloadLen >= sizeof(PktRestoreChallengePayload)) {
        memcpy(outMac, ((const PktRestoreChallengePayload*)frame.payload)->macAddress, 6);
        return mscbIsValidMac(outMac, false);
      }
      break;
    case PKT_CMD_RESTORE_ACK:
      if (frame.header.payloadLen >= sizeof(PktRestoreAckPayload)) {
        memcpy(outMac, ((const PktRestoreAckPayload*)frame.payload)->macAddress, 6);
        return mscbIsValidMac(outMac, false);
      }
      break;
    case PKT_CMD_RESTORE_COMPLETE:
      if (frame.header.payloadLen >= sizeof(PktRestoreCompletePayload)) {
        memcpy(outMac, ((const PktRestoreCompletePayload*)frame.payload)->macAddress, 6);
        return mscbIsValidMac(outMac, false);
      }
      break;
    default:
      break;
  }
  return false;
}

bool PoleMeshRouter::handleReceivedWireFrame(const MeshWireFrame &frame,
                                             int16_t rssi, int8_t snr,
                                             MeshWireFrame &outActionFrame,
                                             bool &outSendAction) {
  outSendAction = false;

  // A. Self-Loop Prevention: Reject self-originated or self-relayed packets immediately
  if (frame.header.srcAddress == myNodeId) {
    packetsDropped++;
    packetsDroppedSelfLoop++;
    return false;
  }

  // B. Validate packet metadata & protocol version
  if (frame.header.magic[0] != MSCB_PROTOCOL_MAGIC_0 ||
      frame.header.magic[1] != MSCB_PROTOCOL_MAGIC_1 ||
      frame.header.version != MSCB_PROTOCOL_VERSION) {
    packetsDropped++;
    packetsDroppedMalformed++;
    return false;
  }

  // Validate source and destination metadata
  if (frame.header.srcAddress == 0 || frame.header.srcAddress == MSCB_BROADCAST_NODE_ID ||
      frame.header.dstAddress == 0) {
    packetsDropped++;
    packetsDroppedMalformed++;
    return false;
  }
  if (frame.header.previousHopAddress == myNodeId) {
    packetsDropped++;
    packetsDroppedSelfLoop++;
    return false;
  }

  // Check payload length limit
  if (frame.header.payloadLen > MSCB_MAX_PAYLOAD_SIZE) {
    packetsDropped++;
    packetsDroppedMalformed++;
    return false;
  }

  uint8_t payloadMac[6];
  bool hasPayloadMac = extractPacketMacAddress(frame, payloadMac);
  bool macMatchesSelf = hasPayloadMac && poleRegClient.getMacAddress() &&
                        (memcmp(payloadMac, poleRegClient.getMacAddress(), 6) == 0);

  // Special multi-hop handling for MAC-targeted control packets:
  // Accept ONLY if payload MAC matches our MAC (or dstAddress matches our ID).
  bool isForMe = false;
  if (frame.header.type == PKT_REGISTER_RESPONSE ||
      frame.header.type == PKT_CMD_RESTORE_CHALLENGE ||
      frame.header.type == PKT_CMD_RESTORE_COMPLETE) {
    if ((frame.header.type == PKT_REGISTER_RESPONSE && frame.header.payloadLen < sizeof(PktRegisterResponsePayload)) ||
        (frame.header.type == PKT_CMD_RESTORE_CHALLENGE && frame.header.payloadLen < sizeof(PktRestoreChallengePayload)) ||
        (frame.header.type == PKT_CMD_RESTORE_COMPLETE && frame.header.payloadLen < sizeof(PktRestoreCompletePayload))) {
      packetsDropped++;
      packetsDroppedMalformed++;
      return false;
    }
    if (macMatchesSelf) {
      isForMe = true;
    }
  } else if (frame.header.type == PKT_CMD_REVOKE_POLE || frame.header.type == PKT_CMD_DETACH_POLE) {
    isForMe = macMatchesSelf || (frame.header.dstAddress == myNodeId) ||
              (frame.header.dstAddress == MSCB_BROADCAST_NODE_ID);
  } else {
    isForMe = (frame.header.dstAddress == myNodeId) ||
              (frame.header.dstAddress == MSCB_BROADCAST_NODE_ID);
  }

  // Next-Hop Validation (R3.2.2 P0):
  // If packet specifies an explicit nextHop that is neither this node nor broadcast and not intended for this node,
  // bystander nodes MUST drop it and not forward it.
  if (!isForMe &&
      frame.header.nextHop != 0 &&
      frame.header.nextHop != MSCB_BROADCAST_NODE_ID &&
      frame.header.nextHop != myNodeId) {
    packetsDropped++;
    packetsDroppedRouting++;
    return false;
  }

  // Strict Maximum Hop Validation (R3.2.2 P0): 1 <= maxHops <= MESH_MAX_HOPS (6)
  if (frame.header.maxHops == 0 || frame.header.maxHops > MESH_MAX_HOPS) {
    packetsDropped++;
    packetsDroppedMalformed++;
    return false;
  }

  // Hop Count Limit Enforcement (hopCount >= maxHops or >= MESH_MAX_HOPS cannot be forwarded)
  if (frame.header.hopCount >= frame.header.maxHops || frame.header.hopCount >= MESH_MAX_HOPS) {
    packetsDropped++;
    packetsDroppedHopLimit++;
    return false;
  }

  // Fail-closed immediate-hop and frame integrity authentication
  bool authOk = true;
  if (frame.header.previousHopAddress != 0 && frame.header.hopAuthToken != 0) {
    authOk = cmdSecurity.verifyHopAuthToken(frame.header.previousHopAddress,
                                            frame.header.nextHop,
                                            frame.header.seqNumber,
                                            frame.header.type,
                                            frame.header.hopAuthToken) ||
             cmdSecurity.verifyFrameHopAuthToken(frame);
    if (!authOk) {
      packetsDropped++;
      packetsDroppedAuth++;
      packetsDroppedMalformed++;
      return false;
    }
  } else if (frame.header.hopAuthToken != 0) {
    packetsDropped++;
    packetsDroppedAuth++;
    packetsDroppedMalformed++;
    return false;
  }

  // Reject frames not intended for this node before polluting duplicate cache
  bool controlledBcastRelay = (frame.header.nextHop == MSCB_BROADCAST_NODE_ID) &&
                              (frame.header.type == PKT_REGISTER_REQUEST ||
                               frame.header.type == PKT_REGISTER_RESPONSE ||
                               frame.header.type == PKT_ALERT_REVOKED_REAPPEAR ||
                               frame.header.type == PKT_CMD_RESTORE_CHALLENGE ||
                               frame.header.type == PKT_CMD_RESTORE_ACK ||
                               frame.header.type == PKT_CMD_RESTORE_COMPLETE);
  if (!isForMe && frame.header.nextHop != myNodeId && !controlledBcastRelay) {
    packetsDropped++;
    packetsDroppedRouting++;
    return false;
  }

  // Duplicate Suppression (use MAC hash for unassigned ephemeral 0xFE.. sources so distinct poles never collide)
  uint32_t dupMacHash = (frame.header.srcAddress >= MSCB_EPHEMERAL_JOIN_MIN && hasPayloadMac)
                            ? computeMacDupHash(payloadMac)
                            : 0;
  if (isDuplicate(frame.header.srcAddress, frame.header.seqNumber, dupMacHash)) {
    packetsDropped++;
    packetsDroppedDuplicate++;
    return false;
  }
  addDuplicate(frame.header.srcAddress, frame.header.seqNumber, dupMacHash);

  // If authenticated immediate hop was our primary parent, update activity timer
  if (frame.header.previousHopAddress == primaryParent) {
    lastParentPacketMs = millis();
    if (state == ROUTING_FAILOVER) {
      state = ROUTING_CONNECTED;
    }
  }

  // Only confirmed registered (non-pending, non-revoked) nodes act as Sub-Gateways for children/JOIN relay
  bool handshakeBlocksSubGw =
      (this == &poleMesh) &&
      (poleRegClient.getState() == REG_CLIENT_PENDING_APPROVAL ||
       poleRegClient.getState() == REG_CLIENT_APPROVAL_RECEIVED ||
       poleRegClient.getState() == REG_CLIENT_WAITING_FOR_HANDSHAKE);
  bool canServeAsSubGateway = isGatewayReachable() && !handshakeBlocksSubGw;

  // Child Packet Tracking & Reverse Route Recording (R3.2.2 P0 + R3.3.1 Recovery Reverse Routes):
  uint16_t prevHop = frame.header.previousHopAddress;
  bool isUplinkForUsOrBcastDiscovery =
      canServeAsSubGateway &&
      (frame.header.dstAddress == MSCB_GATEWAY_NODE_ID) &&
      (frame.header.nextHop == myNodeId ||
       (frame.header.nextHop == MSCB_BROADCAST_NODE_ID && frame.header.hopCount == 0));
  if (isUplinkForUsOrBcastDiscovery) {
    if (hasPayloadMac && prevHop != 0 && prevHop != myNodeId) {
      recordReverseRoute(frame.header.srcAddress, prevHop, payloadMac);
    } else if (frame.header.srcAddress < MSCB_EPHEMERAL_JOIN_MIN && prevHop != 0 && prevHop != myNodeId) {
      recordReverseRoute(frame.header.srcAddress, prevHop, nullptr);
    }

    if (frame.header.nextHop == myNodeId) {
      if (frame.header.srcAddress == prevHop) {
        if (frame.header.srcAddress < MSCB_EPHEMERAL_JOIN_MIN) {
          onChildPacketReceived(frame.header.srcAddress, frame.header.seqNumber, rssi, snr,
                                frame.header.type, prevHop, authOk, false);
        }
      } else {
        // Multi-hop relayed grandchild packet: remove stale direct entry if roamed deeper
        if (frame.header.srcAddress < MSCB_EPHEMERAL_JOIN_MIN) {
          removeTrackedChild(frame.header.srcAddress);
        }
        recordKnownDescendant(frame.header.srcAddress, prevHop);
        if (prevHop < MSCB_EPHEMERAL_JOIN_MIN) {
          touchDirectChildFromRelay(prevHop, rssi, snr);
        }
      }
    }
  }

  // Process Beacons
  if (frame.header.type == PKT_BEACON_ANNOUNCE) {
    if (frame.header.payloadLen >= sizeof(PktBeaconAnnouncePayload)) {
      lastBeaconRxMs = millis();
      PktBeaconAnnouncePayload beacon;
      memcpy(&beacon, frame.payload, sizeof(PktBeaconAnnouncePayload));
      if (beacon.senderId == primaryParent && primaryParent != 0) {
        // Detect parent reboot from uptime timestamp rollback and prompt immediate heartbeat re-sync
        if (lastPrimaryBeaconTs != 0 && (beacon.beaconTimestamp + 5UL) < lastPrimaryBeaconTs) {
          if (mscbIsValidAssignedPoleId(myNodeId)) {
            routeChangeHeartbeatPending = true;
          }
        }
        lastPrimaryBeaconTs = beacon.beaconTimestamp;
      }
      updateNeighborsFromBeacon(beacon.senderId, beacon.rank,
                                beacon.primaryParent, rssi, snr,
                                beacon.capacitySlotsFree);
    }
    return true;
  }

  if (isForMe) {
    // Also forward critical broadcast downlinks (Time Sync / Emergency Shutdown) down the mesh from upstream
    if ((frame.header.type == PKT_CMD_TIME_SYNC ||
         frame.header.type == PKT_CMD_EMERGENCY_SHUTDOWN) &&
        frame.header.dstAddress == MSCB_BROADCAST_NODE_ID &&
        canServeAsSubGateway &&
        myRank < MESH_MAX_HOPS &&
        (prevHop == primaryParent || prevHop == MSCB_GATEWAY_NODE_ID)) {
      uint8_t nextBcastHop = (uint8_t)(frame.header.hopCount + 1U);
      if (nextBcastHop > frame.header.hopCount &&
          nextBcastHop <= frame.header.maxHops &&
          nextBcastHop <= MESH_MAX_HOPS) {
        outActionFrame = frame;
        outActionFrame.header.hopCount = nextBcastHop;
        outActionFrame.header.nextHop = MSCB_BROADCAST_NODE_ID;
        outActionFrame.header.previousHopAddress = myNodeId;
        outActionFrame.header.hopAuthToken = cmdSecurity.computeFrameHopAuthToken(outActionFrame);
        outSendAction = true;
        packetsForwarded++;
      }
    }
    // Deliver to local node services (registration, feeder command, restore, etc.)
    return true;
  }

  // Prevent unregistered/pending/revoked nodes from relaying mesh traffic for others
  if (!canServeAsSubGateway) {
    packetsDropped++;
    packetsDroppedRouting++;
    return false;
  }

  // Multi-hop Forwarding (strict hop + route + impossible-transition checks)
  uint8_t nextHopCount = (uint8_t)(frame.header.hopCount + 1U);
  if (nextHopCount <= frame.header.hopCount ||
      nextHopCount > frame.header.maxHops ||
      nextHopCount > MESH_MAX_HOPS) {
    packetsDropped++;
    packetsDroppedHopLimit++;
    return false;
  }

  outActionFrame = frame;
  outActionFrame.header.hopCount = nextHopCount;

  // Determine direction:
  if (frame.header.dstAddress == MSCB_GATEWAY_NODE_ID) {
    if (!isGatewayReachable() || primaryParent == prevHop || primaryParent == frame.header.srcAddress) {
      packetsDropped++;
      packetsDroppedRouting++;
      return false;
    }
    outActionFrame.header.nextHop = primaryParent;
  } else if (frame.header.type == PKT_REGISTER_RESPONSE ||
             frame.header.type == PKT_CMD_RESTORE_CHALLENGE ||
             frame.header.type == PKT_CMD_RESTORE_COMPLETE) {
    uint16_t revHop = hasPayloadMac ? lookupReverseHopByMac(payloadMac) : 0;
    if (revHop == 0 && frame.header.dstAddress != MSCB_BROADCAST_NODE_ID) {
      revHop = lookupDescendantNextHop(frame.header.dstAddress);
      if (revHop == 0) {
        revHop = lookupReverseHopByNode(frame.header.dstAddress);
      }
    }
    if (revHop != 0 && revHop != myNodeId && revHop != prevHop && revHop != primaryParent) {
      outActionFrame.header.nextHop = revHop;
    } else if (frame.header.nextHop == myNodeId || frame.header.nextHop == MSCB_BROADCAST_NODE_ID) {
      outActionFrame.header.nextHop = MSCB_BROADCAST_NODE_ID;
    } else {
      packetsDropped++;
      packetsDroppedRouting++;
      return false;
    }
  } else {
    // Downlink: route towards known direct child, descendant, MAC reverse route, or node reverse breadcrumb
    if (frame.header.nextHop != myNodeId) {
      packetsDropped++;
      packetsDroppedRouting++;
      return false;
    }
    uint16_t revHop = lookupDescendantNextHop(frame.header.dstAddress);
    if (revHop == 0 && hasPayloadMac) {
      revHop = lookupReverseHopByMac(payloadMac);
    }
    if (revHop == 0) {
      revHop = lookupReverseHopByNode(frame.header.dstAddress);
    }
    if (revHop == 0 || revHop == myNodeId || revHop == prevHop || revHop == primaryParent) {
      packetsDropped++;
      packetsDroppedRouting++;
      return false;
    }
    outActionFrame.header.nextHop = revHop;
  }

  // Update immediate-hop transmitter identity and full-frame MAC before transmission
  outActionFrame.header.previousHopAddress = myNodeId;
  outActionFrame.header.hopAuthToken = cmdSecurity.computeFrameHopAuthToken(outActionFrame);

  outSendAction = true;
  packetsForwarded++;
  return true;
}

void PoleMeshRouter::touchDirectChildFromRelay(uint16_t directChildId, int16_t rssi, int8_t snr) {
  if (directChildId == 0 || directChildId == myNodeId ||
      directChildId == primaryParent || directChildId == MSCB_GATEWAY_NODE_ID ||
      directChildId == MSCB_BROADCAST_NODE_ID || directChildId >= MSCB_EPHEMERAL_JOIN_MIN) {
    return;
  }
  uint32_t now = millis();
  for (uint8_t i = 0; i < childCount; i++) {
    if (trackedChildren[i].childPoleId == directChildId) {
      // Never allow indirect grandchild relay alone to restore an OFFLINE child
      if (trackedChildren[i].state == CHILD_STATE_OFFLINE) {
        return;
      }
      trackedChildren[i].lastSeenMs = now;
      if (rssi != 0) trackedChildren[i].lastRssi = rssi;
      if (snr != 0) trackedChildren[i].lastSnr = snr;
      trackedChildren[i].missedPings = 0;
      if (trackedChildren[i].state != CHILD_STATE_ONLINE) {
        trackedChildren[i].state = CHILD_STATE_ONLINE;
      }
      return;
    }
  }
  // Relayed frames must never create new direct child records (R3.2.2 P0)
}

void PoleMeshRouter::onChildPacketReceived(uint16_t srcAddress, uint32_t seq,
                                           int16_t rssi, int8_t snr,
                                           uint8_t pktType, uint16_t prevHop,
                                           bool authValid, bool isBroadcast) {
  (void)pktType;

  // Rule 1: Broadcast nextHop must not prove direct-child identity
  if (isBroadcast) {
    return;
  }

  // Rule 2: Immediate-hop identity must be cryptographically verified
  if (!authValid || prevHop == 0 || srcAddress == 0) {
    return;
  }

  // Rule 3: If frame was relayed (srcAddress != prevHop), record descendant and only touch prevHop
  if (srcAddress != prevHop) {
    recordKnownDescendant(srcAddress, prevHop);
    touchDirectChildFromRelay(prevHop, rssi, snr);
    return;
  }

  uint16_t directChildId = prevHop;

  // Topological & identity sanity checks
  if (directChildId == 0 || directChildId == myNodeId ||
      directChildId == primaryParent || directChildId == MSCB_GATEWAY_NODE_ID ||
      directChildId == MSCB_BROADCAST_NODE_ID || directChildId >= MSCB_EPHEMERAL_JOIN_MIN) {
    return;
  }

  // Node is now communicating directly; clear any stale multi-hop descendant indirection
  removeKnownDescendant(directChildId);

  uint32_t now = millis();
  int foundIdx = -1;

  for (uint8_t i = 0; i < childCount; i++) {
    if (trackedChildren[i].childPoleId == directChildId) {
      foundIdx = (int)i;
      break;
    }
  }

  if (foundIdx >= 0) {
    // Sequence replay / staleness guard (RFC 1982 for 16-bit sequences), with reboot resync support
    uint32_t prevSeq = trackedChildren[foundIdx].lastSeqNumber;
    bool seqIsNewer = false;
    if (prevSeq == 0) {
      seqIsNewer = true;
    } else if (seq > 0xFFFFUL || prevSeq > 0xFFFFUL) {
      seqIsNewer = (seq > prevSeq);
    } else {
      uint16_t s16 = (uint16_t)seq;
      uint16_t p16 = (uint16_t)prevSeq;
      seqIsNewer = (s16 != p16) && (((uint16_t)(s16 - p16)) < 0x8000U);
    }
    bool allowRebootResync = (trackedChildren[foundIdx].state == CHILD_STATE_OFFLINE) ||
                             ((uint32_t)(now - trackedChildren[foundIdx].lastSeenMs) >= 15000UL);
    if (!seqIsNewer && !allowRebootResync) {
      return;
    }

    trackedChildren[foundIdx].lastSeenMs = now;
    trackedChildren[foundIdx].lastSeqNumber = seq;
    if (rssi != 0) trackedChildren[foundIdx].lastRssi = rssi;
    if (snr != 0) trackedChildren[foundIdx].lastSnr = snr;
    trackedChildren[foundIdx].missedPings = 0;

    if (trackedChildren[foundIdx].state == CHILD_STATE_OFFLINE) {
      trackedChildren[foundIdx].state = CHILD_STATE_ONLINE;
      trackedChildren[foundIdx].reportedFault = false;
      propagateChildStatusEvent(directChildId, 1, 2);
    } else if (trackedChildren[foundIdx].state != CHILD_STATE_ONLINE) {
      trackedChildren[foundIdx].state = CHILD_STATE_ONLINE;
      trackedChildren[foundIdx].reportedFault = false;
    }
  } else {
    // New child node: add if capacity allows (never overwrite active child!)
    bool childAddedOrUpdated = false;
    if (childCount < MESH_MAX_TRACKED_CHILDREN) {
      uint8_t idx = childCount++;
      trackedChildren[idx].childPoleId = directChildId;
      trackedChildren[idx].lastSeenMs = now;
      trackedChildren[idx].lastHeartbeatEpoch = 0;
      trackedChildren[idx].lastSeqNumber = seq;
      trackedChildren[idx].lastRssi = rssi;
      trackedChildren[idx].lastSnr = snr;
      trackedChildren[idx].state = CHILD_STATE_ONLINE;
      trackedChildren[idx].missedPings = 0;
      trackedChildren[idx].reportedFault = false;
      childAddedOrUpdated = true;
    } else {
      // Table full: safely evict oldest offline child if available
      int offlineIdx = -1;
      uint32_t oldestMs = now;
      for (uint8_t i = 0; i < childCount; i++) {
        if (trackedChildren[i].state == CHILD_STATE_OFFLINE && trackedChildren[i].lastSeenMs <= oldestMs) {
          oldestMs = trackedChildren[i].lastSeenMs;
          offlineIdx = (int)i;
        }
      }
      if (offlineIdx >= 0) {
        trackedChildren[offlineIdx].childPoleId = directChildId;
        trackedChildren[offlineIdx].lastSeenMs = now;
        trackedChildren[offlineIdx].lastHeartbeatEpoch = 0;
        trackedChildren[offlineIdx].lastSeqNumber = seq;
        trackedChildren[offlineIdx].lastRssi = rssi;
        trackedChildren[offlineIdx].lastSnr = snr;
        trackedChildren[offlineIdx].state = CHILD_STATE_ONLINE;
        trackedChildren[offlineIdx].missedPings = 0;
        trackedChildren[offlineIdx].reportedFault = false;
        childAddedOrUpdated = true;
      }
    }
    if (childAddedOrUpdated) {
      persistTrackedRouteTables();
    }
  }
}

bool PoleMeshRouter::propagateChildStatusEvent(uint16_t childId, uint8_t eventType, uint8_t reason) {
  if (!isGatewayReachable()) return false;

  PktChildStatusEventPayload ev;
  ev.parentPoleId = myNodeId;
  ev.childPoleId = childId;
  ev.eventType = eventType;
  ev.reason = reason;
  ev.eventTimestamp = (uint32_t)(millis() / 1000);
  ev.eventSeqNumber = seqCounter++;

  uint8_t pktType = (eventType == 0) ? PKT_ALERT_CHILD_OFFLINE : PKT_ALERT_CHILD_RECOVERED;

  MeshWireFrame evFrame;
  memset(&evFrame, 0, sizeof(evFrame));
  evFrame.header.magic[0] = MSCB_PROTOCOL_MAGIC_0;
  evFrame.header.magic[1] = MSCB_PROTOCOL_MAGIC_1;
  evFrame.header.version = MSCB_PROTOCOL_VERSION;
  evFrame.header.type = pktType;
  evFrame.header.priority = PRIO_CRITICAL;
  evFrame.header.hopCount = 0;
  evFrame.header.maxHops = MESH_MAX_HOPS;
  evFrame.header.seqNumber = ev.eventSeqNumber;
  evFrame.header.srcAddress = myNodeId;
  evFrame.header.dstAddress = MSCB_GATEWAY_NODE_ID;
  evFrame.header.nextHop = primaryParent;
  evFrame.header.previousHopAddress = myNodeId;
  evFrame.header.payloadLen = sizeof(PktChildStatusEventPayload);
  memcpy(evFrame.payload, &ev, sizeof(PktChildStatusEventPayload));
  evFrame.header.hopAuthToken = cmdSecurity.computeFrameHopAuthToken(evFrame);

  lastPropagatedChildEventFrame = evFrame;
  hasLastPropagatedChildEventFrame = true;

  bool sent = poleRadio.sendPacket(evFrame);
  if (!sent && pendingEventCount < MESH_MAX_PENDING_CHILD_EVENTS) {
    pendingChildEvents[pendingEventTail] = evFrame;
    pendingEventTail = (pendingEventTail + 1) % MESH_MAX_PENDING_CHILD_EVENTS;
    pendingEventCount++;
  }
  return true;
}

bool PoleMeshRouter::dequeuePendingChildEvent(MeshWireFrame &outFrame) {
  if (pendingEventCount == 0) return false;
  outFrame = pendingChildEvents[pendingEventHead];
  pendingEventHead = (pendingEventHead + 1) % MESH_MAX_PENDING_CHILD_EVENTS;
  pendingEventCount--;
  return true;
}

bool PoleMeshRouter::getLastPropagatedChildEventFrame(MeshWireFrame &outFrame) const {
  if (!hasLastPropagatedChildEventFrame) return false;
  outFrame = lastPropagatedChildEventFrame;
  return true;
}

void PoleMeshRouter::flushPendingChildEvents() {
  if (!isGatewayReachable() || pendingEventCount == 0) return;
  uint8_t attempts = pendingEventCount;
  while (attempts-- > 0 && pendingEventCount > 0) {
    MeshWireFrame &f = pendingChildEvents[pendingEventHead];
    f.header.nextHop = primaryParent;
    f.header.previousHopAddress = myNodeId;
    f.header.hopAuthToken = cmdSecurity.computeFrameHopAuthToken(f);
    if (!poleRadio.sendPacket(f)) {
      break;
    }
    pendingEventHead = (pendingEventHead + 1) % MESH_MAX_PENDING_CHILD_EVENTS;
    pendingEventCount--;
  }
}

const TrackedChildNode *PoleMeshRouter::getTrackedChild(uint8_t idx) const {
  if (idx >= childCount)
    return NULL;
  return &trackedChildren[idx];
}

const TrackedChildNode *PoleMeshRouter::findTrackedChild(uint16_t childId) const {
  for (uint8_t i = 0; i < childCount; i++) {
    if (trackedChildren[i].childPoleId == childId) {
      return &trackedChildren[i];
    }
  }
  return NULL;
}

void PoleMeshRouter::checkChildTimeouts(uint32_t nowMs) {
  for (uint8_t i = 0; i < childCount; i++) {
    uint32_t elapsed = (nowMs >= trackedChildren[i].lastSeenMs) ? (nowMs - trackedChildren[i].lastSeenMs) : 0;
    if (elapsed >= MESH_CHILD_TIMEOUT_MS) {
      if (trackedChildren[i].state != CHILD_STATE_OFFLINE) {
        trackedChildren[i].state = CHILD_STATE_OFFLINE;
        trackedChildren[i].reportedFault = true;
        propagateChildStatusEvent(trackedChildren[i].childPoleId, 0, 1);
      }
    } else if (elapsed >= MESH_CHILD_SUSPECTED_MS) {
      if (trackedChildren[i].state == CHILD_STATE_ONLINE) {
        trackedChildren[i].state = CHILD_STATE_SUSPECTED;
      }
    }
  }
}

void PoleMeshRouter::service() {
  uint32_t now = millis();

  // 0. Prune long-expired neighbor entries so newly recovered routes always fit in cache
  for (int i = (int)neighborCount - 1; i >= 0; i--) {
    uint16_t addr = neighbors[i].nodeAddress;
    if (addr != primaryParent && addr != backupParent &&
        (uint32_t)(now - neighbors[i].lastSeenMs) > (MESH_PARENT_TIMEOUT_MS * 2UL)) {
      removeNeighbor(addr);
    }
  }

  // 1. Check parent availability timeout (90 seconds) & Orphan autonomous recovery
  if (state == ROUTING_CONNECTED || state == ROUTING_FAILOVER) {
    if (now - lastParentPacketMs > MESH_PARENT_TIMEOUT_MS) {
      triggerFailover();
    }
  } else if (state == ROUTING_ORPHAN || state == ROUTING_SEARCHING) {
    if (neighborCount > 0 &&
        (lastOrphanRecoveryMs == 0 || (uint32_t)(now - lastOrphanRecoveryMs) >= 5000UL)) {
      lastOrphanRecoveryMs = now;
      if (selectBestParents() && mscbIsValidAssignedPoleId(myNodeId)) {
        routeChangeHeartbeatPending = true;
      }
    }
  }

  // 2. Check child node timeouts (suspected / offline) & flush queued child events
  checkChildTimeouts(now);
  flushPendingChildEvents();

  // 3. Periodic Beacon Broadcast (1.5s initial prompt beacon, then every 30s) ONLY when confirmed & registered
  bool handshakeBlocksSubGw =
      (this == &poleMesh) &&
      (poleRegClient.getState() == REG_CLIENT_PENDING_APPROVAL ||
       poleRegClient.getState() == REG_CLIENT_APPROVAL_RECEIVED ||
       poleRegClient.getState() == REG_CLIENT_WAITING_FOR_HANDSHAKE);
  bool eligibleToBeacon = isGatewayReachable() && !handshakeBlocksSubGw &&
                          (state == ROUTING_CONNECTED || state == ROUTING_FAILOVER);
  bool beaconDue = (!initialBeaconSent && (uint32_t)(now - lastBeaconMs) >= 1500UL) ||
                   ((uint32_t)(now - lastBeaconMs) >= MSCB_BEACON_INTERVAL_MS);
  if (eligibleToBeacon && beaconDue) {
    initialBeaconSent = true;
    lastBeaconMs = now;

    MeshWireFrame beaconFrame;
    memset(&beaconFrame, 0, sizeof(MeshWireFrame));
    beaconFrame.header.magic[0] = MSCB_PROTOCOL_MAGIC_0;
    beaconFrame.header.magic[1] = MSCB_PROTOCOL_MAGIC_1;
    beaconFrame.header.version = MSCB_PROTOCOL_VERSION;
    beaconFrame.header.type = PKT_BEACON_ANNOUNCE;
    beaconFrame.header.priority = PRIO_ROUTINE;
    beaconFrame.header.hopCount = 0;
    beaconFrame.header.maxHops = MESH_MAX_HOPS;
    beaconFrame.header.seqNumber = seqCounter++;
    beaconFrame.header.srcAddress = myNodeId;
    beaconFrame.header.dstAddress = MSCB_BROADCAST_NODE_ID;
    beaconFrame.header.nextHop = MSCB_BROADCAST_NODE_ID;
    beaconFrame.header.previousHopAddress = myNodeId;

    PktBeaconAnnouncePayload payload;
    payload.senderId = myNodeId;
    payload.rank = myRank;
    payload.primaryParent = primaryParent;
    payload.capacitySlotsFree = (childCount < MESH_MAX_TRACKED_CHILDREN)
                                    ? (uint8_t)(MESH_MAX_TRACKED_CHILDREN - childCount)
                                    : 0;
    payload.beaconTimestamp = now / 1000;

    beaconFrame.header.payloadLen = sizeof(PktBeaconAnnouncePayload);
    memcpy(beaconFrame.payload, &payload, sizeof(PktBeaconAnnouncePayload));
    beaconFrame.header.hopAuthToken = cmdSecurity.computeFrameHopAuthToken(beaconFrame);

    poleRadio.sendPacket(beaconFrame);
  }
}

const MeshNeighbor *PoleMeshRouter::getNeighbor(uint8_t idx) const {
  if (idx >= neighborCount)
    return NULL;
  return &neighbors[idx];
}

void PoleMeshRouter::recordReverseRoute(uint16_t srcNodeId, uint16_t prevHop, const uint8_t* mac) {
  if (prevHop == 0 || prevHop == myNodeId || prevHop == MSCB_BROADCAST_NODE_ID) return;
  uint32_t now = millis();
  for (uint8_t i = 0; i < MESH_REVERSE_ROUTE_SIZE; i++) {
    bool macMatch = (mac && reverseRoutes[i].hasMac && memcmp(reverseRoutes[i].macAddress, mac, 6) == 0);
    bool nodeMatch = (!mac && srcNodeId != 0 && reverseRoutes[i].srcNodeId == srcNodeId);
    if (macMatch || nodeMatch) {
      reverseRoutes[i].srcNodeId = srcNodeId;
      reverseRoutes[i].prevHop = prevHop;
      if (mac) {
        memcpy(reverseRoutes[i].macAddress, mac, 6);
        reverseRoutes[i].hasMac = true;
      }
      reverseRoutes[i].lastSeenMs = now;
      return;
    }
  }
  uint8_t slot = reverseRouteIdx % MESH_REVERSE_ROUTE_SIZE;
  reverseRouteIdx = (reverseRouteIdx + 1) % MESH_REVERSE_ROUTE_SIZE;
  reverseRoutes[slot].srcNodeId = srcNodeId;
  reverseRoutes[slot].prevHop = prevHop;
  if (mac) {
    memcpy(reverseRoutes[slot].macAddress, mac, 6);
    reverseRoutes[slot].hasMac = true;
  } else {
    memset(reverseRoutes[slot].macAddress, 0, 6);
    reverseRoutes[slot].hasMac = false;
  }
  reverseRoutes[slot].lastSeenMs = now;
}

uint16_t PoleMeshRouter::lookupReverseHopByMac(const uint8_t mac[6]) const {
  if (!mac) return 0;
  uint32_t now = millis();
  for (uint8_t i = 0; i < MESH_REVERSE_ROUTE_SIZE; i++) {
    if (reverseRoutes[i].hasMac && memcmp(reverseRoutes[i].macAddress, mac, 6) == 0) {
      if (now - reverseRoutes[i].lastSeenMs <= 1800000UL) {
        return reverseRoutes[i].prevHop;
      }
    }
  }
  return 0;
}

uint16_t PoleMeshRouter::lookupReverseHopByNode(uint16_t dstNodeId) const {
  if (dstNodeId == 0 || dstNodeId == MSCB_BROADCAST_NODE_ID) return 0;
  uint32_t now = millis();
  for (uint8_t i = 0; i < MESH_REVERSE_ROUTE_SIZE; i++) {
    if (reverseRoutes[i].srcNodeId == dstNodeId && reverseRoutes[i].prevHop != 0) {
      if (now - reverseRoutes[i].lastSeenMs <= 1800000UL) {
        return reverseRoutes[i].prevHop;
      }
    }
  }
  return 0;
}
