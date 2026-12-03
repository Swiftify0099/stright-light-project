/**
 * @file PoleMeshRouter.h
 * @brief MSCB Smart Pole Node - Multi-Hop Mesh Router & Dynamic Parent
 * Selection
 * @version 1.0.0
 *
 * Enforces:
 * - Neighbor discovery & real link quality evaluation (RSSI, SNR, packet
 * delivery).
 * - Monotonically increasing rank loop prevention (Rank = Parent Rank + 1).
 * - Primary Parent + Independent Backup Parent architecture.
 * - Automatic failover to backup parent upon link loss.
 * - Orphan state detection and autonomous route recovery.
 * - Multi-hop packet forwarding with duplicate suppression and hop count <= 6
 * limit.
 */

#ifndef POLE_MESH_ROUTER_H
#define POLE_MESH_ROUTER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if defined(ARDUINO)
#include <Arduino.h>
#else
#include "../Tests/ArduinoMock.h"
#endif

#include "PoleBoardPins.h"
#include "PoleConfig.h"
#include "PoleRadioDriver.h"
#include "PoleStorageManager.h"
#if __has_include("../MSCBShared/Protocol.h")
#include "../MSCBShared/CommandSecurity.h"
#include "../MSCBShared/NetworkTypes.h"
#include "../MSCBShared/Protocol.h"
#elif __has_include(<Protocol.h>)
#include <CommandSecurity.h>
#include <NetworkTypes.h>
#include <Protocol.h>
#else
#include "CommandSecurity.h"
#include "NetworkTypes.h"
#include "Protocol.h"
#endif

#define MESH_MAX_NEIGHBORS 12
#define MESH_DUP_CACHE_SIZE 32
#define MESH_MAX_HOPS MSCB_DEFAULT_MAX_HOPS // 6
#define MESH_PARENT_TIMEOUT_MS                                                 \
  90000UL // 90 seconds without parent packet = link loss
#define MESH_MAX_TRACKED_CHILDREN 12
#define MESH_CHILD_SUSPECTED_MS 45000UL // 45 seconds without packet = suspected
#define MESH_CHILD_TIMEOUT_MS 90000UL   // 90 seconds without packet = offline
#define MESH_PARENT_SWITCH_HOLD_DOWN_MS 60000UL // Min hold-down between voluntary parent switches
#define MESH_PARENT_HYSTERESIS_MARGIN   15      // Min composite score improvement required to switch
#define MESH_BEACON_CONFIRM_COUNT       2       // Consecutive packets needed before voluntary upgrade
#define MESH_FAILED_PARENT_COOLDOWN_MS  120000UL // Penalty window for recently failed parent
#define MESH_GW_DIRECT_MIN_RSSI         (-90)   // Direct Gateway link considered sufficient
#define MESH_GW_DIRECT_MIN_SNR          (-5)
#define MESH_LINK_FAIL_PROACTIVE_THRESHOLD 3    // Consecutive TX/ACK failures triggering proactive failover

enum NodeRoutingState : uint8_t {
  ROUTING_UNINITIALIZED = 0,
  ROUTING_SEARCHING = 1, // Listening for beacons / soliciting parents
  ROUTING_CONNECTED = 2, // Primary parent active
  ROUTING_FAILOVER = 3,  // Switched to backup parent
  ROUTING_ORPHAN = 4     // Both parents lost; searching for route
};

inline const char *routingStateToString(NodeRoutingState st) {
  switch (st) {
  case ROUTING_UNINITIALIZED:
    return "UNINITIALIZED";
  case ROUTING_SEARCHING:
    return "SEARCHING_PARENTS";
  case ROUTING_CONNECTED:
    return "CONNECTED_PRIMARY";
  case ROUTING_FAILOVER:
    return "FAILOVER_BACKUP";
  case ROUTING_ORPHAN:
    return "ORPHAN_RECOVERY";
  default:
    return "UNKNOWN";
  }
}

enum ChildNodeState : uint8_t {
  CHILD_STATE_UNKNOWN = 0,
  CHILD_STATE_ONLINE = 1,
  CHILD_STATE_SUSPECTED = 2,
  CHILD_STATE_OFFLINE = 3,
  CHILD_STATE_RECOVERED = 4
};

inline const char *childNodeStateToString(ChildNodeState st) {
  switch (st) {
  case CHILD_STATE_ONLINE:
    return "ONLINE";
  case CHILD_STATE_SUSPECTED:
    return "SUSPECTED";
  case CHILD_STATE_OFFLINE:
    return "OFFLINE";
  case CHILD_STATE_RECOVERED:
    return "RECOVERED";
  default:
    return "UNKNOWN";
  }
}

struct TrackedChildNode {
  uint16_t childPoleId;
  uint32_t lastSeenMs;
  uint32_t lastHeartbeatEpoch;
  uint32_t lastSeqNumber;
  int16_t lastRssi;
  int8_t lastSnr;
  ChildNodeState state;
  uint16_t missedPings;
  bool reportedFault;
};

struct MeshNeighbor {
  uint16_t nodeAddress;
  uint8_t rank;
  uint16_t primaryParent;
  int16_t lastRssi;
  int8_t lastSnr;
  int16_t emaRssi;
  int8_t emaSnr;
  uint8_t capacitySlotsFree;
  uint16_t txAttempts;
  uint16_t txFailures;
  uint8_t consecutiveTxFailures;
  uint32_t lastSeenMs;
  uint16_t packetsReceived;
  int16_t linkScore; // Calculated composite score
};

struct DupCacheEntry {
  uint16_t srcAddress;
  uint16_t seqNumber;
  uint32_t macHash;
  uint32_t timestampMs;
};

class PoleMeshRouter {
public:
  PoleMeshRouter();

  bool begin();
  void service(); // Periodic state machine ticker

  // Packet Processing
  bool handleReceivedWireFrame(const MeshWireFrame &frame, int16_t rssi,
                               int8_t snr, MeshWireFrame &outActionFrame,
                               bool &outSendAction);

  // Packet Transmission Uplink (towards Gateway)
  bool sendUplinkPacket(uint8_t packetType, const uint8_t *payload,
                        uint16_t payloadLen, uint8_t priority = PRIO_NORMAL);

  // Parent Selection & Failover
  void updateNeighborsFromBeacon(uint16_t sender, uint8_t rank,
                                 uint16_t priParent, int16_t rssi, int8_t snr,
                                 uint8_t capacitySlotsFree = 255);
  bool selectBestParents();
  void triggerFailover();
  void declareOrphan();
  void reportParentDeliveryOutcome(uint16_t parentId, bool success);
  bool applyAuthorizedParentAssignment(uint16_t newParentId, uint8_t expectedRank,
                                       uint16_t bkpParentId = 0, uint8_t lockHoldSec = 120);
  bool handleSetParentCommand(const PktSetParentCmdPayload &cmd);

  // Child Node Tracking (Parent monitors children)
  void onChildPacketReceived(uint16_t childId, uint32_t seq, int16_t rssi = 0,
                             int8_t snr = 0, uint8_t pktType = 0,
                             uint16_t prevHop = 0, bool authValid = true,
                             bool isBroadcast = false);
  uint8_t getTrackedChildCount() const { return childCount; }
  const TrackedChildNode *getTrackedChild(uint8_t idx) const;
  const TrackedChildNode *findTrackedChild(uint16_t childId) const;
  bool isKnownDescendant(uint16_t nodeId) const;
  void checkChildTimeouts(uint32_t nowMs);
  bool propagateChildStatusEvent(uint16_t childId, uint8_t eventType,
                                 uint8_t reason);
  uint8_t getPendingChildEventCount() const { return pendingEventCount; }
  bool dequeuePendingChildEvent(MeshWireFrame &outFrame);
  bool getLastPropagatedChildEventFrame(MeshWireFrame &outFrame) const;
  void flushPendingChildEvents();

  // Gateway Reachability Verification (requires approved pole ID & non-revoked state)
  bool isGatewayReachable() const {
    return !poleStorage.isRevokedLocked() &&
           mscbIsValidAssignedPoleId(myNodeId) &&
           (state == ROUTING_CONNECTED || state == ROUTING_FAILOVER) &&
           (primaryParent != 0) && (primaryParent != myNodeId) &&
           (myRank >= 1) && (myRank <= MESH_MAX_HOPS);
  }

  // Trigger prompt beacon broadcast after confirmation/boot & immediate HB after route change
  void requestImmediateBeacon();
  bool consumeHeartbeatTrigger();

  // Runtime Identity & Reinitialization without Reboot (R3.2.2 P0)
  bool setNodeIdentity(uint16_t newId, uint16_t newParent = 0,
                       uint8_t newRank = 0);
  void resetToUnassignedIdentity(const uint8_t mac[6] = nullptr,
                                 bool preserveRecoveryRoute = false);

  // Status & Metrics
  NodeRoutingState getState() const { return state; }
  uint16_t getMyNodeId() const { return myNodeId; }
  uint16_t getPrimaryParent() const { return primaryParent; }
  uint16_t getBackupParent() const { return backupParent; }
  uint8_t getMyRank() const { return myRank; }
  uint8_t getNeighborCount() const { return neighborCount; }
  const MeshNeighbor *getNeighbor(uint8_t idx) const;
  uint32_t getLastBeaconAgeMs() const {
    return (lastBeaconRxMs == 0) ? 0xFFFFFFFFUL : (millis() - lastBeaconRxMs);
  }
  bool hasReceivedBeacon() const { return lastBeaconRxMs != 0; }

  uint32_t getPacketsForwarded() const { return packetsForwarded; }
  uint32_t getPacketsDropped() const { return packetsDropped; }
  uint32_t getPacketsDroppedSelfLoop() const { return packetsDroppedSelfLoop; }
  uint32_t getPacketsDroppedHopLimit() const { return packetsDroppedHopLimit; }
  uint32_t getPacketsDroppedMalformed() const {
    return packetsDroppedMalformed;
  }
  uint32_t getPacketsDroppedDuplicate() const {
    return packetsDroppedDuplicate;
  }
  uint32_t getPacketsDroppedRouting() const { return packetsDroppedRouting; }
  uint32_t getPacketsDroppedAuth() const { return packetsDroppedAuth; }

private:
  bool isDuplicate(uint16_t src, uint16_t seq, uint32_t macHash = 0);
  void addDuplicate(uint16_t src, uint16_t seq, uint32_t macHash = 0);
  int findNeighborIndex(uint16_t nodeAddr) const;
  void removeNeighbor(uint16_t nodeAddr);
  int16_t calculateLinkScore(int16_t rssi, int8_t snr, uint8_t rank) const;
  int16_t calculateNeighborScore(const MeshNeighbor &n, uint32_t nowMs) const;
  bool canVoluntarilySwitchParent(int candIdx, int curPriIdx, uint32_t nowMs) const;
  void recordFailedParentCooldown(uint16_t parentId, uint32_t nowMs);
  void clearFailedParentCooldown(uint16_t parentId);
  bool isParentInCooldown(uint16_t parentId, uint32_t nowMs) const;
  bool wouldCreateCycle(uint16_t candidateNode) const;
  void recordKnownDescendant(uint16_t nodeId, uint16_t viaChildId);
  void removeKnownDescendant(uint16_t nodeId);
  void removeTrackedChild(uint16_t childId);
  void persistTrackedRouteTables();
  uint16_t lookupDescendantNextHop(uint16_t dstNodeId) const;
  void touchDirectChildFromRelay(uint16_t directChildId, int16_t rssi, int8_t snr);

  NodeRoutingState state;
  uint16_t myNodeId;
  uint16_t primaryParent;
  uint16_t backupParent;
  uint8_t myRank;
  uint16_t seqCounter;

  uint32_t lastParentPacketMs;
  uint32_t lastBeaconMs;
  uint32_t lastBeaconRxMs;
  bool initialBeaconSent;
  uint32_t lastPrimaryBeaconTs;
  bool routeChangeHeartbeatPending;
  uint32_t lastRouteChangeHeartbeatMs;
  uint32_t lastParentSwitchMs;
  uint32_t adminHoldUntilMs;
  uint32_t lastOrphanRecoveryMs;
  static const uint8_t MESH_MAX_FAILED_COOLDOWNS = 4;
  struct FailedParentCooldown {
    uint16_t nodeId;
    uint32_t untilMs;
  };
  FailedParentCooldown failedCooldowns[MESH_MAX_FAILED_COOLDOWNS];
  uint32_t packetsForwarded;
  uint32_t packetsDropped;
  uint32_t packetsDroppedSelfLoop;
  uint32_t packetsDroppedHopLimit;
  uint32_t packetsDroppedMalformed;
  uint32_t packetsDroppedDuplicate;
  uint32_t packetsDroppedRouting;
  uint32_t packetsDroppedAuth;

  MeshNeighbor neighbors[MESH_MAX_NEIGHBORS];
  uint8_t neighborCount;

  TrackedChildNode trackedChildren[MESH_MAX_TRACKED_CHILDREN];
  uint8_t childCount;

  static const uint8_t MESH_MAX_KNOWN_DESCENDANTS = 32;
  struct KnownDescendantEntry {
    uint16_t nodeId;
    uint16_t viaChildId;
    uint32_t lastSeenMs;
  };
  KnownDescendantEntry knownDescendants[MESH_MAX_KNOWN_DESCENDANTS];
  uint8_t knownDescendantCount;
  uint8_t knownDescendantIdx;

  static const uint8_t MESH_MAX_PENDING_CHILD_EVENTS = 16;
  MeshWireFrame pendingChildEvents[MESH_MAX_PENDING_CHILD_EVENTS];
  uint8_t pendingEventHead;
  uint8_t pendingEventTail;
  uint8_t pendingEventCount;
  MeshWireFrame lastPropagatedChildEventFrame;
  bool hasLastPropagatedChildEventFrame;

  DupCacheEntry dupCache[MESH_DUP_CACHE_SIZE];
  uint8_t dupCacheIdx;

  static const uint8_t MESH_REVERSE_ROUTE_SIZE = 16;
  struct ReverseRouteEntry {
    uint16_t srcNodeId;
    uint16_t prevHop;
    uint8_t  macAddress[6];
    bool     hasMac;
    uint32_t lastSeenMs;
  };
  ReverseRouteEntry reverseRoutes[MESH_REVERSE_ROUTE_SIZE];
  uint8_t reverseRouteIdx;

  void recordReverseRoute(uint16_t srcNodeId, uint16_t prevHop, const uint8_t* mac);
  uint16_t lookupReverseHopByMac(const uint8_t mac[6]) const;
  uint16_t lookupReverseHopByNode(uint16_t dstNodeId) const;
};

extern PoleMeshRouter poleMesh;

#endif // POLE_MESH_ROUTER_H
