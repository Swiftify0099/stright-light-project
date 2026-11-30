/**
 * @file GwNodeRegistry.h
 * @brief MSCB Smart Pole Gateway - Persistent Pole Registry & Revocation Blacklist
 * @version 1.0.0
 * 
 * Enforces:
 * - Up to 50 active Managed Pole Nodes.
 * - Discovery & pending registration queue with Admin Approve/Reject.
 * - Permanent hardware MAC revocation blacklist (NVS persisted).
 * - Child route migration trigger upon node deletion.
 */

#ifndef GW_NODE_REGISTRY_H
#define GW_NODE_REGISTRY_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#if defined(ARDUINO)
  #include <Arduino.h>
  #include <Preferences.h>
  #if __has_include(<FFat.h>)
    #include <FFat.h>
    #define MSCB_HAS_FFAT 1
  #endif
#else
  #include "../Tests/ArduinoMock.h"
#endif

#include "GwConfig.h"
#if __has_include("../MSCBShared/StorageTypes.h")
  #include "../MSCBShared/StorageTypes.h"
  #include "../MSCBShared/Protocol.h"
#elif __has_include(<StorageTypes.h>)
  #include <StorageTypes.h>
  #include <Protocol.h>
#else
  #include "StorageTypes.h"
  #include "Protocol.h"
#endif

#define GW_MAX_PENDING_REGISTRATIONS 16
#define GW_POLE_ID_START             0x0002 // Pole 2 (Gateway is 0x0001)

#define MSCB_REG_SCHEMA_V1           1
#define MSCB_REG_SCHEMA_V2           2
#define MSCB_REG_SCHEMA_V3           3
#define MSCB_CURRENT_REG_SCHEMA      MSCB_REG_SCHEMA_V3

enum PoleRegistrationStatus : uint8_t {
  POLE_STATUS_EMPTY        = 0,
  POLE_STATUS_PENDING      = 1,
  POLE_STATUS_ACTIVE       = 2,
  POLE_STATUS_REJECTED     = 3,
  POLE_STATUS_REVOKED      = 4,
  POLE_STATUS_PENDING_ACK  = 5
};

#define MSCB_SLOT_MAGIC 0xA55A1234

struct RegistrySlotHeader {
  uint32_t magic;           // 0xA55A1234 (Commit marker written last)
  uint32_t generation;      // Monotonically increasing generation number
  uint8_t  schemaVersion;   // MSCB_CURRENT_REG_SCHEMA (3)
  uint8_t  activeCount;
  uint8_t  revokedCount;
  uint8_t  pendingCount;
  uint32_t payloadCrc;      // CRC32 of active poles + revoked + pending
};

enum PoleDeleteResult : uint8_t {
  DELETE_SUCCESS                    = 0,
  DELETE_ERR_POLE_NOT_FOUND         = 1,
  DELETE_ERR_REVOCATION_FULL        = 2,
  DELETE_ERR_REVOCATION_SAVE_FAILED = 3,
  DELETE_ERR_REGISTRY_SAVE_FAILED   = 4,
  DELETE_ERR_ROLLED_BACK            = 5,
  DELETE_ERR_ALREADY_REVOKED        = 6
};

inline const char* poleDeleteResultToString(PoleDeleteResult res) {
  switch (res) {
    case DELETE_SUCCESS: return "SUCCESS";
    case DELETE_ERR_POLE_NOT_FOUND: return "POLE_NOT_FOUND";
    case DELETE_ERR_REVOCATION_FULL: return "REVOCATION_CAPACITY_FULL";
    case DELETE_ERR_REVOCATION_SAVE_FAILED: return "REVOCATION_STORAGE_FAILED";
    case DELETE_ERR_REGISTRY_SAVE_FAILED: return "ACTIVE_REGISTRY_WRITE_FAILED";
    case DELETE_ERR_ROLLED_BACK: return "DELETE_TRANSACTION_ROLLED_BACK";
    case DELETE_ERR_ALREADY_REVOKED: return "POLE_REVOKED";
    default: return "UNKNOWN_ERROR";
  }
}

struct RegisteredPole {
  uint8_t  mac[6];
  uint16_t poleId;              // e.g. 0x0002
  char     stringId[16];        // e.g. "POLE_02"
  char     displayName[32];     // Mandatory custom user-facing name
  char     location[48];        // Mandatory installation location / address
  char     area[32];            // Area / Sector
  char     landmark[32];        // Landmark
  float    latitude;
  float    longitude;
  bool     hasGps;
  char     adminId[24];         // Approving admin
  char     feederNames[6][24];  // Custom feeder names F1..F6
  uint8_t  status;              // PoleRegistrationStatus
  uint16_t firmwareVersion;
  uint16_t primaryParent;
  uint16_t backupParent;
  uint8_t  rank;
  uint32_t sessionToken;
  uint32_t registeredTimestamp;
  uint32_t lastSeenTimestamp;
  int16_t  lastRssi;
  int8_t   lastSnr;
  uint8_t  feederStateMask;     // 6 feeders bitmask
  uint8_t  auxFeedbackMask;
  uint8_t  mcbStatusMask;
  uint8_t  auxFeedbackValid;    // 1 = Valid physical contactor feedback, 0 = NOT_CONNECTED / UNKNOWN
  uint8_t  mcbStatusValid;      // 1 = Valid MCB feedback, 0 = NOT_CONNECTED / UNKNOWN
  uint8_t  voltageValid;        // MeasurementValidity
  uint8_t  currentValid;        // MeasurementValidity
  float    lastBusVoltage;
  float    lastCurrent;
  uint32_t lastReqNonce;
  uint16_t firstHopAddress;
  uint8_t  regResponseAttempts;
  uint32_t lastRegResponseMs;
  uint8_t  regDeliveryState;    // 0=PENDING, 1=TX_DISPATCHED, 2=TX_FAILED, 3=HANDSHAKE_CONFIRMED
  bool     handshakeNotifiedAdmin;
  uint32_t lastHeartbeatSeq;
  uint32_t lastUptimeSec;
};

struct PendingRegistration {
  uint8_t  mac[6];
  uint16_t requestedParent;
  uint16_t firmwareVersion;
  uint32_t sessionToken;
  uint32_t lastReqNonce;
  uint16_t firstHopAddress;
  uint16_t lastSrcAddress;
  int16_t  rssi;
  int8_t   snr;
  uint32_t firstSeenTimestamp;
  uint32_t requestTimestamp;
  uint16_t requestCount;
  bool     notifiedAdmin;
  uint8_t  wizardStep;          // 0=Not started, 1=Awaiting Name, 2=Awaiting Location, 3=Awaiting Area, 4=Review
  char     draftDisplayName[32];
  char     draftLocation[48];
  char     draftArea[32];
  char     draftLandmark[32];
  float    draftLatitude;
  float    draftLongitude;
  bool     draftHasGps;
  char     draftFeederNames[6][24];
  uint16_t draftSelectedParent; // 0=Auto/Measured, 1=Gateway Direct, >=2=Sub-Gateway ID
};

#define GW_MAX_REVOKED_INCIDENTS 16

enum FeederLifecycleStatus : uint8_t {
  FEEDER_STATUS_ACTIVE      = 0,
  FEEDER_STATUS_DEACTIVATED = 1,
  FEEDER_STATUS_REMOVED     = 2
};

struct PoleFeederStateRecord {
  uint8_t  mac[6];
  uint16_t poleId;
  uint8_t  status[MSCB_FEEDERS_PER_POLE]; // FeederLifecycleStatus per feeder 0..5
  uint8_t  pendingSyncMask;               // Bit i = waiting for pole ACK on feeder i+1
};

struct GwExtendedMetrology {
  float    busVoltageR;
  float    busVoltageY;
  float    busVoltageB;
  float    frequencyHz;
  float    feederCurrentA[MSCB_FEEDERS_PER_POLE];
  uint8_t  voltageValidMask;       // Bits 0..2 = R, Y, B MEAS_VALID
  uint8_t  feederCurrentValidMask; // Bits 0..5 = Feeder 1..6 valid CT current
  uint8_t  lastAlertCode;          // Latest ElectricalAlertCode (0 = none)
  uint8_t  lastAlertFeederMask;
  uint32_t lastAlertTimestamp;
};

struct RevokedIncidentTracker {
  uint8_t  mac[6];
  uint16_t poleId;
  uint32_t firstSeenEpoch;
  uint32_t lastSeenEpoch;
  uint32_t lastAlertEpoch;
  uint32_t occurrences;
  bool     activeIncident;
};

class GwNodeRegistry {
public:
  GwNodeRegistry();

  bool begin();

  // Registration Engine
  uint8_t handleJoinRequest(const PktRegisterRequestPayload &req,
                            int16_t rssi, int8_t snr,
                            PktRegisterResponsePayload &outResp);

  bool approvePending(const uint8_t mac[6], uint16_t &outAssignedId, const char* displayName = nullptr, const char* location = nullptr, const char* adminId = nullptr);
  bool rejectPending(const uint8_t mac[6]);

  // Pole Metadata & Feeder Naming
  bool isDisplayNameDuplicate(const char* name, const uint8_t excludeMac[6] = nullptr) const;
  bool updatePoleMetadata(uint16_t poleId, const char* displayName, const char* location, const char* area = nullptr, const char* landmark = nullptr);
  bool setPoleFeederName(uint16_t poleId, uint8_t feederId, const char* name);
  const char* getPoleFeederName(uint16_t poleId, uint8_t feederId) const;

  // Interactive Registration Wizard Helpers
  PendingRegistration* getPendingByMac(const uint8_t mac[6]);
  bool setPendingWizardName(const uint8_t mac[6], const char* name);
  bool setPendingWizardLocation(const uint8_t mac[6], const char* loc);
  bool setPendingWizardParent(const uint8_t mac[6], uint16_t parentId);
  bool setPendingWizardAreaLandmark(const uint8_t mac[6], const char* area, const char* landmark);
  bool setPendingWizardGps(const uint8_t mac[6], float lat, float lon);
  bool setPendingWizardFeederName(const uint8_t mac[6], uint8_t feederId, const char* name);
  bool isValidEligibleParent(uint16_t parentId, uint16_t excludePoleId = 0) const;
  bool wouldCreateTopologyCycle(uint16_t poleId, uint16_t candidateParentId) const;
  uint8_t getSubtreeMaxDepth(uint16_t rootPoleId) const;
  bool reassignPoleParent(uint16_t poleId, uint16_t newParentId,
                          const char* adminId = "GATEWAY");

  // Node Temporary Removal (Detach) & Permanent Revocation + Restore Lifecycle
  PoleDeleteResult removePoleTemporarily(uint16_t poleId, const char* adminId, const char* reason,
                                         uint16_t* outFormerFirstHop = nullptr,
                                         uint16_t* outFormerParent = nullptr,
                                         uint8_t outFormerMac[6] = nullptr);
  void confirmDetachDelivery(const uint8_t mac[6], uint16_t poleId);
  PoleDeleteResult deleteAndRevokePoleEx(uint16_t poleId, const char* adminId, const char* reason);
  bool deleteAndRevokePole(uint16_t poleId, const char* adminId, const char* reason);
  bool isMacRevoked(const uint8_t mac[6]) const;
  bool unrevokePole(const uint8_t mac[6], const char* adminId, const char* reason);
  void markRevokeSent(const uint8_t mac[6], uint16_t poleId);
  void markRevokeUnreachable(const uint8_t mac[6], uint16_t poleId);
  bool initiatePoleRestore(const uint8_t mac[6], const char* adminId, const char* reason,
                           GwRestoreIdentityPolicy idPolicy = RESTORE_POLICY_ALLOCATE_NEW_ID,
                           uint32_t ttlSec = 300, uint32_t nowEpochOverride = 0);
  bool setRestoreIdentityPolicy(const uint8_t mac[6], GwRestoreIdentityPolicy policy);
  bool markRestoreChallengeSent(const uint8_t mac[6], uint32_t nowEpoch);
  bool completePoleRestore(const uint8_t mac[6], uint32_t sessTok, uint32_t challengeNonce,
                           uint32_t nowEpoch, GwRestoreIdentityPolicy &outPolicy,
                           uint16_t &outFormerId);
  bool isRestoreIdPolicyReuse(const uint8_t mac[6], uint16_t &outFormerId) const;
  bool isPoleIdAvailableForAssignment(uint16_t poleId) const;

  static const uint8_t GW_MAX_DETACHED_POLES = 8;
  uint8_t getDetachedCount() const { return detachedCount; }
  const DetachedPoleHistory* getDetachedByIndex(uint8_t idx) const;
  const DetachedPoleHistory* findDetachedByMac(const uint8_t mac[6]) const;
  uint8_t getPendingRestoreCount() const;
  void getLastJoinRejectInfo(uint8_t outMac[6], char* outReason, size_t maxLen, uint32_t &outTs) const;

  // Query API
  RegisteredPole* findPoleById(uint16_t poleId);
  RegisteredPole* findActivePoleById(uint16_t poleId);
  const RegisteredPole* findActivePoleById(uint16_t poleId) const;
  RegisteredPole* findPoleByIdIncludingRevoked(uint16_t poleId);
  RegisteredPole* findPoleByMac(const uint8_t mac[6]);
  const RegisteredPole* getPoleByIndex(uint8_t index) const;

  uint8_t getActiveCount() const { return activeCount; }
  uint8_t getPendingCount() const { return pendingCount; }
  uint8_t getRevokedCount() const { return revokedCount; }
  const PendingRegistration* getPendingByIndex(uint8_t index) const;
  const PermanentRevocationRecord* getRevokedByIndex(uint8_t index) const;
  const PermanentRevocationRecord* findRevokedByMac(const uint8_t mac[6]) const;
  const PermanentRevocationRecord* findRevokedByPoleId(uint16_t poleId) const;

  // Reappearance Alert Management (R3.2.2 P0 Deduplication + Multi-MAC FIFO Queue)
  bool hasReappearedRevokedAlert() const { return revokedAlertCount > 0; }
  uint8_t getReappearedRevokedAlertCount() const { return revokedAlertCount; }
  const char* getReappearedRevokedAlertText() const {
    return (revokedAlertCount > 0) ? revokedAlertQueue[revokedAlertHead].text : "";
  }
  void clearReappearedRevokedAlert();
  bool setReappearedRevokedAlert(const uint8_t mac[6], const char* prevLogicalId, uint16_t prevPoleId);
  void resetRevokedIncidentDeduplication(const uint8_t mac[6] = nullptr);
  uint32_t getRevokedIncidentOccurrences(const uint8_t mac[6]) const;

  // Pending Registration & Final Handshake Notifications (R3.2.2 P0 One-Time Alert)
  bool hasPendingRegistrationAlert() const;
  const char* getNextPendingRegistrationAlertText(int &outPendingIndex);
  void markPendingRegistrationNotified(int pendingIndex);
  void setPendingSourceRoute(const uint8_t mac[6], uint32_t reqNonce, uint16_t firstHop, uint16_t srcAddr);
  void recordRegResponseAttempt(const uint8_t mac[6], bool txSuccess);
  bool hasHandshakeConfirmAlert() const;
  const char* getNextHandshakeConfirmAlertText(int &outPoleIndex);
  void markHandshakeConfirmNotified(int poleIndex);
  bool hasHandshakeTimeoutAlert() const;
  const char* getNextHandshakeTimeoutAlertText(int &outPoleIndex);
  void markHandshakeTimeoutNotified(int poleIndex);

  // Per-Feeder Lifecycle & Activation Management (Active / Deactivated / Removed)
  bool setFeederStatus(uint16_t poleId, uint8_t feederId, FeederLifecycleStatus status, bool pendingAck = true);
  FeederLifecycleStatus getFeederStatus(uint16_t poleId, uint8_t feederId) const;
  uint8_t getFeederDisabledMask(uint16_t poleId) const;
  uint8_t getFeederRemovedMask(uint16_t poleId) const;
  bool isFeederControllable(uint16_t poleId, uint8_t feederId) const;
  void confirmFeederStatusAck(uint16_t poleId, uint8_t feederId, bool success);
  void clearFeederStatesForPole(uint16_t poleId, const uint8_t mac[6] = nullptr);
  static const char* feederStatusToString(FeederLifecycleStatus st) {
    switch (st) {
      case FEEDER_STATUS_ACTIVE:      return "ACTIVE";
      case FEEDER_STATUS_DEACTIVATED: return "DEACTIVATED";
      case FEEDER_STATUS_REMOVED:     return "REMOVED";
      default:                        return "UNKNOWN";
    }
  }

  // Heartbeat & Telemetry update
  void updateNodeTelemetry(uint16_t poleId, uint16_t priParent, uint16_t bkpParent,
                           uint8_t rank, uint8_t feederMask, uint8_t auxMask, uint8_t mcbMask,
                           float busVolt, float current, int16_t rssi, int8_t snr,
                           uint8_t auxValid = 0, uint8_t mcbValid = 0);
  void updateFeederHardwareStatus(uint16_t poleId, uint8_t relayMask, uint8_t auxMask,
                                  uint8_t mcbMask, uint8_t auxValid, uint8_t mcbValid);
  void updateExtendedMetrology(uint16_t poleId, float vR, float vY, float vB, float freqHz,
                               const float feederCurr[MSCB_FEEDERS_PER_POLE],
                               uint8_t vValidMask, uint8_t fValidMask);
  bool getExtendedMetrology(uint16_t poleId, GwExtendedMetrology &out) const;
  void recordElectricalFault(uint16_t poleId, uint8_t alertCode, uint8_t feederMask,
                             float busVolt, float peakCurr, uint32_t tsSec);
  uint16_t getAuthorizedParentTarget(uint16_t poleId) const;
  void clearStaleParentLockIfNeeded(uint16_t poleId);
  bool confirmParentReassignAck(uint16_t poleId, uint16_t appliedParentId,
                                uint8_t appliedRank, uint16_t backupParentId);

  // Handshake & Revocation Delivery Confirmations
  void confirmPoleHandshake(uint16_t poleId);
  void confirmRevokeDelivery(const uint8_t mac[6], uint16_t poleId = 0);
  void confirmRevokeDelivery(uint16_t poleId) { confirmRevokeDelivery(nullptr, poleId); }

  // Persistence (Durable A/B Transactional Architecture)
  bool saveRegistry();
  bool loadRegistry();

  uint32_t getCurrentGeneration() const { return currentGeneration; }
  uint8_t  getActiveSlot() const { return activeSlot; }

  // Test Harness / Simulation Helpers for Power Loss & Interrupted Writes
  void simulateCorruptSlot(uint8_t slotIdx);
  void simulatePowerFailureMidWrite(bool enable);
  void resetStorageToDefault();

private:
  uint16_t allocateNextPoleId();
  int findPendingIndex(const uint8_t mac[6]) const;

  uint8_t             activeCount;
  uint8_t             pendingCount;
  uint8_t             revokedCount;

  uint32_t            currentGeneration;
  uint8_t             activeSlot; // 0 = Slot A ("mscb_reg_a"), 1 = Slot B ("mscb_reg_b")
  bool                simulateInterruptedWrite;

  RegisteredPole      poles[GW_MAX_MANAGED_POLES];
  PendingRegistration pending[GW_MAX_PENDING_REGISTRATIONS];
  PermanentRevocationRecord revoked[MSCB_MAX_REVOCATION_RECORDS];

  static const uint8_t GW_MAX_PENDING_REVOKE_ROUTES = 16;
  struct PendingRevokeRoute {
    bool           inUse;
    uint32_t       createdMs;
    RegisteredPole snapshot;
  };
  PendingRevokeRoute  pendingRevokeRoutes[GW_MAX_PENDING_REVOKE_ROUTES];
  PoleFeederStateRecord feederStates[GW_MAX_MANAGED_POLES];
  uint8_t             feederStateCount;

  static const uint8_t GW_REVOKED_ALERT_QUEUE_CAP = 8;
  struct GwRevokedAlertItem {
    char     text[280];
    uint8_t  mac[6];
    uint16_t poleId;
    uint32_t occurrences;
  };
  GwRevokedAlertItem  revokedAlertQueue[GW_REVOKED_ALERT_QUEUE_CAP];
  uint8_t             revokedAlertHead;
  uint8_t             revokedAlertTail;
  uint8_t             revokedAlertCount;
  RevokedIncidentTracker revokedIncidents[GW_MAX_REVOKED_INCIDENTS];
  uint8_t             revokedIncidentCount;
  DetachedPoleHistory detachedHistory[GW_MAX_DETACHED_POLES];
  uint8_t             detachedCount;
  uint8_t             lastRejectedMac[6];
  uint32_t            lastRejectedTimestamp;
  char                lastRejectedReason[32];

  bool saveRevokedIncidents();
  bool loadRevokedIncidents();
  bool saveDetachedHistory();
  bool loadDetachedHistory();
  bool saveFeederStates();
  bool loadFeederStates();
  void storePendingRevokeRoute(const RegisteredPole &snapshot);
  void clearPendingRevokeRoute(const uint8_t mac[6], uint16_t poleId);
  void sanitizeRegistryDuplicates();
  void refreshDescendantTopology(uint16_t rootPoleId);

  uint16_t authorizedParentTarget[GW_MAX_MANAGED_POLES];
  uint16_t authorizedRejectedOldParent[GW_MAX_MANAGED_POLES];
  GwExtendedMetrology extendedMetrology[GW_MAX_MANAGED_POLES];
  void resetExtendedMetrologyEntry(int idx);
  void sanitizeLoadedPoleTelemetry();

#if defined(ARDUINO)
  Preferences         prefsA;
  Preferences         prefsB;
  bool                ffatReady;
  bool initStorageBackend();
#endif
};

extern GwNodeRegistry gwRegistry;

#endif // GW_NODE_REGISTRY_H
