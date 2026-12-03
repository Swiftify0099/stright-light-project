/**
 * @file GwCommandEngine.h
 * @brief MSCB Smart Pole Gateway - Authoritative Single Command & Batch Execution Engine (R3.4)
 *
 * Consolidates all Gateway command paths (Telegram UI/commands, Schedule Engine,
 * Auto-OFF timers, Sub-Gateway local & subtree operations, Emergency OFF, and
 * GwNetworkQueue compatibility wrapper) into one deterministic execution engine.
 */

#ifndef GW_COMMAND_ENGINE_H
#define GW_COMMAND_ENGINE_H

#include "GwCommandTypes.h"
#include "GwCommandTargetResolver.h"
#include "GwMeshCoordinator.h"
#include "GwAuditLog.h"

class GwCommandEngine {
public:
  GwCommandEngine();

  bool begin();
  void reset();
  void service();

  // Submit any of the 10 CommandTargetKinds
  bool submitRequest(const GwCommandRequest& req,
                     char* outErr = nullptr, size_t outErrLen = 0,
                     GwResolvedTargets* outResolved = nullptr);

  // Incoming feeder ACK hook from GwMeshCoordinator
  void onFeederAck(const PktFeederAckPayload& ack);

  // Check whether a mesh sequence number is owned by GwCommandEngine
  bool ownsSequenceNumber(uint32_t seqNumber) const;

  // Poll completed single-pole commands and completed multi-pole batches
  bool pollSingleResult(GwSingleCommandResult& outResult);
  bool pollCompletedBatch(GwCommandBatchSummary& outBatch);
  const GwCommandBatchSummary* peekLastCompletedBatch() const;

  // Active batch inspection & control
  bool isBatchActive() const { return batchActive; }
  void cancelBatch(const char* reason = "ADMIN_CANCEL");
  const GwCommandBatchSummary& getActiveBatch() const { return activeBatch; }
  uint8_t getBatchDispatchedCount() const { return batchDispatchedCount; }
  uint8_t getBatchCompletedCount() const {
    return activeBatch.confirmedAuxCount + activeBatch.confirmedOutputOnlyCount;
  }
  uint8_t getBatchPartialCount() const { return activeBatch.partialCount; }
  uint8_t getBatchFailedCount() const {
    return activeBatch.rejectedCount + activeBatch.timeUnsyncedCount +
           activeBatch.timeoutCount + activeBatch.dispatchFailCount +
           activeBatch.unreachableCount;
  }

  // Formatting helpers for Telegram / diagnostics (shared across all commands)
  static size_t formatBatchStartMarkdown(const GwCommandBatchSummary& b,
                                         const GwResolvedTargets& res,
                                         char* outBuf, size_t maxLen);
  static size_t formatBatchResultMarkdown(const GwCommandBatchSummary& b,
                                          char* outBuf, size_t maxLen);
  static size_t formatSingleResultMarkdown(const GwSingleCommandResult& r,
                                           char* outBuf, size_t maxLen);

private:
  bool startBatchFromResolved(const GwCommandRequest& req, const GwResolvedTargets& res,
                              char* outErr, size_t outErrLen);
  bool startSingleFromResolved(const GwCommandRequest& req, const GwResolvedTargets& res,
                               char* outErr, size_t outErrLen);
  bool dispatchTarget(GwCommandTargetExec& t, const char* sourceTag, int64_t chatId);
  bool applyAckToExec(GwCommandTargetExec& t, const PktFeederAckPayload& ack);
  void checkTargetTimeouts(uint32_t nowMs);
  void dispatchNextBatchTargets(uint32_t nowMs);
  void tallyBatchCounters();
  void finalizeActiveBatch(uint32_t nowMs);
  void pushSingleDone(const GwSingleCommandResult& res);

  bool                  batchActive;
  bool                  batchDonePending;
  uint32_t              nextCommandId;
  uint32_t              batchStartMs;
  uint32_t              lastDispatchMs;
  uint8_t               batchInFlightCount;
  uint8_t               batchDispatchedCount;
  GwCommandBatchSummary activeBatch;
  GwCommandBatchSummary lastCompletedBatch;

  struct SingleExecSlot {
    bool                active;
    uint32_t            commandId;
    CommandTargetKind   targetKind;
    int64_t             adminChatId;
    char                sourceTag[12];
    GwCommandTargetExec exec;
  };
  SingleExecSlot        singleSlots[GW_CMD_SINGLE_SLOTS];

  GwSingleCommandResult singleDoneRing[GW_CMD_DONE_RING_CAP];
  uint8_t               singleDoneHead;
  uint8_t               singleDoneCount;
};

extern GwCommandEngine gwCmdEngine;

#endif // GW_COMMAND_ENGINE_H
