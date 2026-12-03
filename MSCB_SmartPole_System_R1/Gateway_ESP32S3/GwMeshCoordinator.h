/**
 * @file GwMeshCoordinator.h
 * @brief MSCB Smart Pole Gateway - Root Mesh Coordinator & Multi-Hop Router
 * @version 1.0.0
 *
 * Enforces:
 * - Gateway as Root (Rank 0, Address 0x0001).
 * - Multi-hop packet forwarding and hop count enforcement (<= 6 hops).
 * - Duplicate packet suppression using sequence caching.
 * - Monotonically increasing rank loop prevention.
 * - Downlink routing via primary / backup parent paths.
 */

#ifndef GW_MESH_COORDINATOR_H
#define GW_MESH_COORDINATOR_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if defined(ARDUINO)
#include <Arduino.h>
#else
#include "../Tests/ArduinoMock.h"
#endif

#include "GwConfig.h"
#include "GwNodeRegistry.h"
#include "GwRadioDriver.h"
#if __has_include("../MSCBShared/CommandSecurity.h")
#include "../MSCBShared/CommandSecurity.h"
#include "../MSCBShared/NetworkTypes.h"
#include "../MSCBShared/Protocol.h"
#elif __has_include(<CommandSecurity.h>)
#include <CommandSecurity.h>
#include <NetworkTypes.h>
#include <Protocol.h>
#else
#include "CommandSecurity.h"
#include "NetworkTypes.h"
#include "Protocol.h"
#endif

#define GW_MESH_MAX_HOPS MSCB_DEFAULT_MAX_HOPS // 6
#define GW_DUP_CACHE_SIZE 32
#define GW_MAX_TRACKED_COMMANDS 16
#define GW_REG_RESP_RETRY_INTERVAL_MS 5000UL
#define GW_REG_RESP_MAX_RETRIES 5

struct SeqCacheEntry {
  uint16_t srcAddress;
  uint16_t seqNumber;
  uint32_t macHash;
  uint32_t timestampMs;
};

struct GwTrackedCommand {
  bool inUse;
  uint32_t seqNumber;
  uint16_t poleId;
  uint8_t feederId; // 1..6 for single feeder, 0x00 for ALL, 0xF0 for group
  uint8_t action;   // 0=OFF, 1=ON
  uint8_t groupMask;
  uint8_t expectedMask;    // Bitmask of expected feeders (0x3F for all 6,
                           // (1<<(f-1)) for single)
  uint8_t receivedAckMask; // Bitmask of feeders that returned an ACK
  uint8_t terminalAckMask; // Bitmask of feeders with terminal ACK
                           // (COMPLETED/FAULT/LOCKED)
  uint8_t outputConfirmedMask;
  uint8_t auxConfirmedMask;
  uint8_t mcbFaultMask;
  uint8_t rejectedMask;
  uint8_t feedbackNotConnectedMask;
  uint8_t feedbackUnavailableMask;
  uint8_t timeUnsyncedMask;
  int64_t adminChatId;
  uint32_t sentMs;
  uint32_t timeoutMs;
  uint8_t lastAckState;
  uint8_t currentRelayMask;
  uint8_t currentAuxMask;
  uint8_t currentMcbMask;
  bool completed; // True ONLY when ALL expected feeders have terminal response
                  // or timed out
  bool partialFailure; // True if some feeders failed or timed out
  bool timedOut;       // True if overall timeout was reached
  bool notified;
};

struct GwElectricalFaultAlert {
  bool     inUse;
  uint16_t poleId;
  uint8_t  packetType; // PKT_ALERT_OVERCURRENT or PKT_ALERT_VOLTAGE_FAULT
  uint8_t  alertCode;  // ElectricalAlertCode
  uint8_t  feederMask;
  float    busVoltageV;
  float    totalCurrentA;
  uint32_t timestamp;
  int16_t  rssi;
  int8_t   snr;
};

struct GwDiagPongNotice {
  bool     inUse;
  uint16_t poleId;
  int64_t  adminChatId;
  int16_t  poleRxRssi;
  int8_t   poleRxSnr;
  int16_t  gwRxRssi;
  int8_t   gwRxSnr;
  uint32_t rttMs;
  bool     isAuto;
};

class GwMeshCoordinator {
public:
  GwMeshCoordinator();

  bool begin();
  void service(); // Periodic beacon ticker & packet servicing

  // Downlink Transmission
  bool sendDownlinkPacket(uint16_t targetPoleId, uint8_t packetType,
                          const uint8_t *payload, uint16_t payloadLen,
                          uint8_t priority = PRIO_NORMAL);
  bool sendFeederCommand(uint16_t poleId, uint8_t feederId, uint8_t action,
                         uint8_t groupMask, uint32_t &outSeqNumber,
                         int64_t adminChatId = 0);
  bool sendRegisterResponse(const uint8_t mac[6], uint16_t assignedPoleId,
                            uint16_t assignedParent, uint8_t status);
  bool queueRejectionResponse(const uint8_t mac[6], uint8_t status,
                              uint32_t sessionToken = 0, uint32_t nonce = 0,
                              uint16_t firstHop = 0);
  void serviceRegistrationRetries();
  bool sendRevokeCommand(uint16_t poleId, const uint8_t mac[6],
                         uint32_t transactionId, const char *reason);
  bool sendDetachCommand(uint16_t poleId, const uint8_t mac[6],
                         const char *reason, uint16_t nextHopOverride = 0);
  bool sendRestoreChallengeToMac(const uint8_t mac[6],
                                 uint16_t dstAddr = MSCB_BROADCAST_NODE_ID,
                                 uint16_t nextHop = 0);
  bool pollRestoreCompletedNotice(uint8_t outMac[6], uint16_t &outFormerPoleId);
  uint16_t resolveCurrentDownlinkHop(uint16_t poleId) const;
  bool sendSetParentCommand(uint16_t poleId, uint16_t newParentId,
                            uint16_t initialNextHopOverride = 0,
                            uint8_t lockHoldSec = 120);
  void serviceControlRetries();

  // Packet Processing
  bool processIncomingWireFrame(const MeshWireFrame &frame, int16_t rssi,
                                int8_t snr);

  // Statistics & Phase 10 Diagnostics
  uint32_t getPacketsForwarded() const { return packetsForwarded; }
  uint32_t getDuplicatesSuppressed() const { return duplicatesSuppressed; }
  uint32_t getHopExceededCount() const { return hopExceededCount; }
  uint32_t getValidPacketsCount() const { return validPacketsCount; }
  uint32_t getInvalidPacketsCount() const { return invalidPacketsCount; }
  uint32_t getHmacFailureCount() const { return hmacFailureCount; }
  uint32_t getRegResponseRetryCount() const { return regResponseRetryCount; }
  uint32_t getHandshakeTimeoutCount() const { return handshakeTimeoutCount; }

  // Feeder ACK tracking (Non-blocking)
  bool isFeederAckPending() const { return feederAckPending; }
  uint32_t getPendingAckSeq() const { return pendingAckSeq; }
  uint8_t getLastAckState() const { return lastAckState; }
  uint16_t getLastAckPole() const { return lastAckPole; }
  void resetFeederAckTracking();

  // Multi-command Non-blocking Tracking
  bool pollCompletedCommand(GwTrackedCommand &outCmd);
  void releaseTrackedCommandSeq(uint32_t seqNumber);
  bool hasActiveTrackedCommandForPole(uint16_t poleId) const;
  uint8_t getFreeTrackedCommandSlots() const;
  bool pollElectricalFaultAlert(GwElectricalFaultAlert &outAlert);
  bool sendPingToPole(uint16_t poleId, int64_t adminChatId = 0, bool isAuto = false);
  bool pollCompletedPong(GwDiagPongNotice &outPong);
  void serviceDownPoleAutoPing();

private:
  bool isDuplicate(uint16_t src, uint16_t seq, uint32_t macHash = 0);
  void addDuplicate(uint16_t src, uint16_t seq, uint32_t macHash = 0);
  void pushElectricalFaultAlert(const GwElectricalFaultAlert &ev);
  void pushCompletedPong(const GwDiagPongNotice &pong);
  void broadcastBeacon();
  bool sendRegisterResponseFrame(const PktRegisterResponsePayload &resp,
                                 uint16_t nextHop, uint16_t dstAddress);
  uint16_t resolveDownlinkFirstHop(uint16_t targetPoleId,
                                   const RegisteredPole *targetPole) const;
  void recordRecoveryRoute(const uint8_t mac[6], uint16_t srcNodeId, uint16_t returnHop);
  bool lookupRecoveryRoute(const uint8_t mac[6], uint16_t &outDstNode, uint16_t &outReturnHop) const;

  uint16_t seqCounter;
  uint32_t lastBeaconMs;
  bool     initialBeaconSent;
  uint32_t packetsForwarded;
  uint32_t duplicatesSuppressed;
  uint32_t hopExceededCount;
  uint32_t validPacketsCount;
  uint32_t invalidPacketsCount;
  uint32_t hmacFailureCount;
  uint32_t regResponseRetryCount;
  uint32_t handshakeTimeoutCount;
  bool     restoreNoticePending;
  uint8_t  restoreNoticeMac[6];
  uint16_t restoreNoticeFormerId;

  SeqCacheEntry dupCache[GW_DUP_CACHE_SIZE];
  uint8_t dupCacheIdx;

  // Feeder ACK synchronization
  bool feederAckPending;
  uint32_t pendingAckSeq;
  uint16_t pendingAckPole;
  uint8_t pendingAckFeeder;
  uint32_t pendingAckStartMs;
  uint8_t lastAckState;
  uint16_t lastAckPole;

  GwTrackedCommand trackedCommands[GW_MAX_TRACKED_COMMANDS];

  static const uint8_t GW_MAX_PENDING_REJECTIONS = 8;
  struct PendingRejectionRetry {
    bool inUse;
    uint8_t mac[6];
    uint8_t status;
    uint32_t sessionToken;
    uint32_t nonce;
    uint16_t firstHop;
    uint8_t attempts;
    uint32_t lastAttemptMs;
  };
  PendingRejectionRetry pendingRejections[GW_MAX_PENDING_REJECTIONS];

  static const uint8_t GW_MAX_RECOVERY_ROUTES = 12;
  struct RecoveryRouteEntry {
    bool inUse;
    uint8_t mac[6];
    uint16_t srcNodeId;
    uint16_t returnHop;
    uint32_t lastSeenMs;
  };
  RecoveryRouteEntry recoveryRoutes[GW_MAX_RECOVERY_ROUTES];

  static const uint8_t GW_MAX_PENDING_CTRL = 8;
  struct PendingControlRetry {
    bool inUse;
    uint8_t type; // PKT_CMD_REVOKE_POLE or PKT_CMD_DETACH_POLE
    uint16_t poleId;
    uint8_t mac[6];
    uint16_t nextHop;
    uint32_t txId;
    char reason[32];
    uint8_t attempts;
    uint32_t lastAttemptMs;
  };
  PendingControlRetry pendingControls[GW_MAX_PENDING_CTRL];

  static const uint8_t GW_MAX_FAULT_ALERTS = 12;
  GwElectricalFaultAlert faultAlerts[GW_MAX_FAULT_ALERTS];
  uint8_t faultAlertHead;
  uint8_t faultAlertTail;
  uint8_t faultAlertCount;

  static const uint8_t GW_MAX_PENDING_PINGS = 8;
  struct PendingPingEntry {
    bool inUse;
    uint16_t poleId;
    int64_t adminChatId;
    uint32_t sentMs;
    bool isAuto;
  };
  PendingPingEntry pendingPings[GW_MAX_PENDING_PINGS];

  static const uint8_t GW_MAX_COMPLETED_PONGS = 8;
  GwDiagPongNotice completedPongs[GW_MAX_COMPLETED_PONGS];
  uint8_t pongHead;
  uint8_t pongTail;
  uint8_t pongCount;

  uint32_t lastAutoPingSweepMs;
  uint16_t lastPoleAutoPingId[GW_MAX_MANAGED_POLES];
  uint32_t lastPoleAutoPingMs[GW_MAX_MANAGED_POLES];
};

extern GwMeshCoordinator gwMesh;

#endif // GW_MESH_COORDINATOR_H
