/**
 * @file PoleStorageManager.h
 * @brief MSCB Smart Pole Node - Persistent NVS Storage & Calibration Database
 * @version 1.0.0
 * 
 * Enforces:
 * - Persistent storage of assigned Logical Pole ID & Registration state.
 * - Persistent storage of Primary & Backup Parent routes.
 * - 21-Channel Metrology Calibration Table with CRC32 integrity.
 * - Feeder switch wear counts and fault logs.
 */

#ifndef POLE_STORAGE_MANAGER_H
#define POLE_STORAGE_MANAGER_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#if defined(ARDUINO)
  #include <Arduino.h>
  #include <Preferences.h>
#else
  #include "../Tests/ArduinoMock.h"
#endif

#include "PoleConfig.h"
#if __has_include("../MSCBShared/StorageTypes.h")
  #include "../MSCBShared/StorageTypes.h"
  #include "../MSCBShared/ReplayProtection.h"
#elif __has_include(<StorageTypes.h>)
  #include <StorageTypes.h>
  #include <ReplayProtection.h>
#else
  #include "StorageTypes.h"
  #include "ReplayProtection.h"
#endif

class PoleStorageManager {
public:
  PoleStorageManager();

  bool begin();

  // Registration & Identity
  bool isRegistered() const { return (registered && !isRevoked && regState == REG_CLIENT_REGISTERED); }
  bool isRevokedLocked() const { return (isRevoked || regState == REG_CLIENT_REVOKED_LOCKED); }
  NodeRegClientState getRegState() const { return regState; }
  void setRegistrationState(NodeRegClientState st);
  void setRevokedLocked(const char* reason = "GATEWAY_REVOKED");
  uint16_t getAssignedPoleId() const { return assignedPoleId; }
  uint32_t getSessionToken() const { return sessionToken; }
  void setSessionToken(uint32_t tok);
  uint32_t nextBootHeartbeatSeqBase();
  const char* getStringId() const { return stringId; }
  void saveRegistration(uint16_t poleId, const char* name, uint16_t primaryParent,
                        uint32_t sessTok = 0, bool handshakePending = false,
                        uint8_t rank = 0);
  bool confirmHandshakeRegistered();
  void clearRegistration(bool preserveRecoveryRoute = false);
  void clearRevokedLock();
  uint16_t getLastRevokedPoleId() const { return lastRevokedPoleId; }
  void setLastRevokedPoleId(uint16_t poleId);
  uint32_t nextReqNonceBase();
  uint32_t getLastReqNonce() const { return lastReqNonce; }
  void setLastReqNonce(uint32_t nonce);
  bool saveTrackedChildIds(uint16_t ownerPoleId, const uint16_t* ids, uint8_t count);
  uint8_t loadTrackedChildIds(uint16_t expectedOwnerPoleId, uint16_t* outIds, uint8_t maxCount) const;
  bool saveKnownDescendants(uint16_t ownerPoleId, const uint16_t* nodeIds,
                            const uint16_t* viaChildIds, uint8_t count);
  uint8_t loadKnownDescendants(uint16_t expectedOwnerPoleId, uint16_t* outNodeIds,
                               uint16_t* outViaChildIds, uint8_t maxCount) const;
  bool isRestoreChallengeConsumed(uint32_t sessTok, uint32_t nonce) const;
  bool markRestoreChallengeConsumed(uint32_t sessTok, uint32_t nonce);
  const char* getRevocationReason() const { return revocationReason; }

  // Routing State
  uint16_t getPrimaryParent() const { return primaryParent; }
  uint16_t getBackupParent() const { return backupParent; }
  uint8_t  getNetworkRank() const { return networkRank; }
  void saveRouting(uint16_t priParent, uint16_t bkpParent, uint8_t rank);

  // Calibration API (21 Channels)
  bool loadCalibration(ChannelCalibRecord outRecords[MSCB_TOTAL_CHANNELS_PER_POLE]);
  bool saveCalibration(const ChannelCalibRecord inRecords[MSCB_TOTAL_CHANNELS_PER_POLE]);

  // Hardware Pin Configuration & Profile Persistence (CRC32 Verified)
  bool loadPinConfig(PoleHardwarePinConfig &outConfig);
  bool savePinConfig(const PoleHardwarePinConfig &inConfig);

  // Heartbeat Config
  uint16_t getHeartbeatIntervalSec() const { return heartbeatIntervalSec; }
  void setHeartbeatIntervalSec(uint16_t sec);

  // Wear tracking & faults
  uint32_t getFeederSwitchCount(uint8_t feederIdx) const;
  void incrementFeederSwitchCount(uint8_t feederIdx);
  void logFault(uint8_t faultCode, uint8_t feederId, float val, const char* desc);

  // Per-feeder administrative deactivation lock mask (bits 0..5 = F1..F6)
  uint8_t getDeactivatedFeederMask() const { return deactivatedFeederMask; }
  bool isFeederDeactivated(uint8_t feederId1Based) const;
  void setFeederDeactivated(uint8_t feederId1Based, bool deactivated);

  // Persistent Dual-Bank Receiver Anti-Replay Accessors
  bool isRxReplayStorageHealthy() const { return replayProtector.isReceiverStorageReady() && !replayProtector.isReceiverStorageCorrupt(); }
  bool reprovisionRxReplayStorage();
  void syncRxReplayBanks(const PersistentRxReplayRecord *bank0, const PersistentRxReplayRecord *bank1);
  PersistentRxReplayRecord* getRxReplayBank0() { return &rxReplayBank0; }
  PersistentRxReplayRecord* getRxReplayBank1() { return &rxReplayBank1; }

private:
  static void onRxReplaySyncCallback(const PersistentRxReplayRecord *bank0,
                                     const PersistentRxReplayRecord *bank1,
                                     void *ctx);

  bool               registered;
  bool               isRevoked;
  NodeRegClientState regState;
  uint16_t           assignedPoleId;
  uint16_t           lastRevokedPoleId;
  uint32_t           sessionToken;
  uint32_t           lastReqNonce;
  char               stringId[16];
  uint16_t           primaryParent;
  uint16_t           backupParent;
  uint8_t            networkRank;
  uint16_t           heartbeatIntervalSec;
  char               revocationReason[32];
  uint16_t           persistedChildOwnerId;
  uint8_t            persistedChildCount;
  uint16_t           persistedChildIds[12];
  static const uint8_t POLE_PERSISTED_DESC_CAP = 16;
  struct PersistedDescendantEntry {
    uint16_t nodeId;
    uint16_t viaChildId;
  };
  uint16_t           persistedDescOwnerId;
  uint8_t            persistedDescCount;
  PersistedDescendantEntry persistedDescendants[POLE_PERSISTED_DESC_CAP];

  static const uint8_t POLE_CONSUMED_RESTORE_CAP = 8;
  struct ConsumedRestoreEntry {
    uint32_t sessionToken;
    uint32_t nonce;
  };
  ConsumedRestoreEntry consumedRestores[POLE_CONSUMED_RESTORE_CAP];
  uint8_t              consumedRestoreIdx;

  uint32_t switchCounts[6];
  uint8_t  deactivatedFeederMask;
  PersistentRxReplayRecord rxReplayBank0;
  PersistentRxReplayRecord rxReplayBank1;

#if defined(ARDUINO)
  Preferences prefs;
#endif
};

extern PoleStorageManager poleStorage;

#endif // POLE_STORAGE_MANAGER_H
