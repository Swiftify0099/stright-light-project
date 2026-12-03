/**
 * @file GwCommandTypes.h
 * @brief MSCB Smart Pole Gateway - Authoritative Command Service Data Types (R3.4)
 */

#ifndef GW_COMMAND_TYPES_H
#define GW_COMMAND_TYPES_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#if defined(ARDUINO)
  #include <Arduino.h>
#else
  #include "../Tests/ArduinoMock.h"
#endif

#include "GwConfig.h"
#if __has_include("../MSCBShared/NetworkTypes.h")
  #include "../MSCBShared/NetworkTypes.h"
  #include "../MSCBShared/Protocol.h"
#elif __has_include(<NetworkTypes.h>)
  #include <NetworkTypes.h>
  #include <Protocol.h>
#else
  #include "NetworkTypes.h"
  #include "Protocol.h"
#endif

#define GW_CMD_MAX_IN_FLIGHT       3
#define GW_CMD_SINGLE_SLOTS        8
#define GW_CMD_DONE_RING_CAP       8
#define GW_CMD_BATCH_INTERVAL_MS   400UL
#define GW_CMD_EMERG_INTERVAL_MS   120UL
#define GW_CMD_ALL_SETTLE_MS       6500UL
#define GW_CMD_TARGET_TIMEOUT_MS   7000UL
#define GW_CMD_MAX_RETRIES         0

inline const char* commandTargetKindToString(CommandTargetKind kind) {
  switch (kind) {
    case CMD_TARGET_SINGLE_POLE:            return "SINGLE_POLE";
    case CMD_TARGET_SINGLE_FEEDER:          return "SINGLE_FEEDER";
    case CMD_TARGET_POLE_ALL_FEEDERS:       return "POLE_ALL_FEEDERS";
    case CMD_TARGET_POLE_FEEDER_MASK:       return "POLE_FEEDER_MASK";
    case CMD_TARGET_LOGICAL_FEEDER_NETWORK: return "LOGICAL_FEEDER_NETWORK";
    case CMD_TARGET_POLE_GROUP:             return "POLE_GROUP";
    case CMD_TARGET_SUBGW_LOCAL:            return "SUBGW_LOCAL";
    case CMD_TARGET_SUBGW_SUBTREE:          return "SUBGW_SUBTREE";
    case CMD_TARGET_ALL_ACTIVE_POLES:       return "ALL_ACTIVE_POLES";
    case CMD_TARGET_EMERGENCY_OFF:          return "EMERGENCY_OFF";
    default:                                return "UNKNOWN_TARGET";
  }
}

inline const char* commandExecStatusToString(CommandExecStatus st) {
  switch (st) {
    case CMD_EXEC_QUEUED:                  return "QUEUED";
    case CMD_EXEC_DISPATCHED:              return "DISPATCHED";
    case CMD_EXEC_CONFIRMED_AUX:           return "CONFIRMED_AUX";
    case CMD_EXEC_CONFIRMED_OUTPUT_NO_AUX: return "CONFIRMED_OUTPUT";
    case CMD_EXEC_PARTIAL:                 return "PARTIAL";
    case CMD_EXEC_REJECTED:                return "REJECTED";
    case CMD_EXEC_TIME_UNSYNCED:           return "TIME_UNSYNCED";
    case CMD_EXEC_TIMEOUT:                 return "TIMEOUT";
    case CMD_EXEC_DISPATCH_FAILED:         return "DISPATCH_FAILED";
    case CMD_EXEC_UNREACHABLE:             return "UNREACHABLE";
    default:                               return "UNKNOWN";
  }
}

inline bool commandExecIsTerminal(CommandExecStatus st) {
  return (st != CMD_EXEC_QUEUED && st != CMD_EXEC_DISPATCHED);
}

inline bool commandExecIsBatchKind(CommandTargetKind kind) {
  return (kind == CMD_TARGET_LOGICAL_FEEDER_NETWORK ||
          kind == CMD_TARGET_POLE_GROUP ||
          kind == CMD_TARGET_SUBGW_SUBTREE ||
          kind == CMD_TARGET_ALL_ACTIVE_POLES ||
          kind == CMD_TARGET_EMERGENCY_OFF);
}

struct GwCommandRequest {
  CommandTargetKind targetKind;
  uint16_t          targetPoleId;
  uint8_t           feederId;         // 1..6 for single feeder or logical feeder network; 0 otherwise
  uint8_t           feederMask;       // 6-bit mask for mask/group; 0 means all active feeders
  uint8_t           action;           // 0 = OFF, 1 = ON (or MSCB_FEEDER_ACT_*)
  int64_t           adminChatId;
  char              sourceTag[12];    // "TG", "SCHED", "AUTOOFF", "EMERG", "API"
  uint8_t           explicitPoleCount;
  uint16_t          explicitPoleIds[GW_MAX_MANAGED_POLES];
};

inline void gwInitCommandRequest(GwCommandRequest& req, CommandTargetKind kind,
                                 uint16_t poleId, uint8_t feederId,
                                 uint8_t feederMask, uint8_t action,
                                 int64_t chatId = 0, const char* src = "TG") {
  memset(&req, 0, sizeof(req));
  req.targetKind   = kind;
  req.targetPoleId = poleId;
  req.feederId     = feederId;
  req.feederMask   = feederMask;
  req.action       = (kind == CMD_TARGET_EMERGENCY_OFF) ? 0 : action;
  req.adminChatId  = chatId;
  snprintf(req.sourceTag, sizeof(req.sourceTag), "%s", src ? src : "TG");
}

struct GwResolvedTargetNode {
  uint16_t poleId;
  uint16_t parentPoleId;
  uint8_t  feederId;       // 1..6 single, 0x00 all, 0xF0 mask
  uint8_t  expectedMask;   // 6-bit mask of targeted active feeders
  uint8_t  depthFromRoot;  // 0 for direct/root
  bool     isSubGwRoot;
  bool     offlineHint;
};

struct GwResolvedTargets {
  bool                 valid;
  CommandTargetKind    targetKind;
  uint8_t              action;
  uint16_t             rootPoleId;
  uint8_t              count;
  uint8_t              skippedPendingCount;
  uint8_t              skippedNoFeedersCount;
  uint8_t              skippedOfflineCount;
  uint8_t              cycleDetectedCount;
  char                 errorReason[64];
  GwResolvedTargetNode nodes[GW_MAX_MANAGED_POLES];
};

struct GwCommandTargetExec {
  bool              inUse;
  uint16_t          poleId;
  uint16_t          parentPoleId;
  uint8_t           feederId;
  uint8_t           action;
  uint8_t           expectedMask;
  uint32_t          seqNumber;
  CommandExecStatus status;
  uint32_t          dispatchTimeMs;
  uint8_t           retries;
  uint8_t           maxRetries;
  uint8_t           receivedAckMask;
  uint8_t           terminalAckMask;
  uint8_t           outputConfirmedMask;
  uint8_t           auxConfirmedMask;
  uint8_t           mcbFaultMask;
  uint8_t           rejectedMask;
  uint8_t           timeUnsyncedMask;
  uint8_t           feedbackNotConnectedMask;
  uint8_t           feedbackUnavailableMask;
  uint8_t           currentRelayMask;
  uint8_t           currentAuxMask;
  uint8_t           currentMcbMask;
  uint8_t           lastAckState;
  bool              isSubGwRoot;
  bool              offlineHint;
  uint8_t           depthFromRoot;
};

struct GwCommandBatchSummary {
  bool                valid;
  uint32_t            batchId;
  CommandTargetKind   targetKind;
  uint16_t            rootPoleId;
  uint8_t             action;
  uint8_t             feederId;
  uint8_t             requestedMask;
  int64_t             adminChatId;
  char                sourceTag[12];
  uint32_t            durationSec;
  uint8_t             totalTargets;
  uint8_t             skippedPendingCount;
  uint8_t             skippedNoFeedersCount;
  uint8_t             cycleDetectedCount;
  uint8_t             confirmedAuxCount;
  uint8_t             confirmedOutputOnlyCount;
  uint8_t             partialCount;
  uint8_t             rejectedCount;
  uint8_t             timeUnsyncedCount;
  uint8_t             timeoutCount;
  uint8_t             dispatchFailCount;
  uint8_t             unreachableCount;
  uint8_t             mcbFaultTargetCount;
  GwCommandTargetExec targets[GW_MAX_MANAGED_POLES];
};

struct GwSingleCommandResult {
  bool                valid;
  uint32_t            commandId;
  CommandTargetKind   targetKind;
  int64_t             adminChatId;
  char                sourceTag[12];
  GwCommandTargetExec exec;
};

#endif // GW_COMMAND_TYPES_H
