/**
 * @file GwNetworkQueue.cpp
 * @brief MSCB Smart Pole Gateway - Network-Wide Batch Facade Delegating to GwCommandEngine (R3.4)
 */

#include "GwNetworkQueue.h"
#include <string.h>

GwNetworkQueue gwNetworkQueue;

static NetworkTaskState mapExecToNetworkTaskState(CommandExecStatus st) {
  switch (st) {
    case CMD_EXEC_QUEUED:                  return NET_TASK_QUEUED;
    case CMD_EXEC_DISPATCHED:              return NET_TASK_DISPATCHED;
    case CMD_EXEC_CONFIRMED_AUX:
    case CMD_EXEC_CONFIRMED_OUTPUT_NO_AUX: return NET_TASK_CONFIRMED;
    case CMD_EXEC_PARTIAL:                 return NET_TASK_PARTIAL;
    case CMD_EXEC_TIMEOUT:                 return NET_TASK_TIMEOUT;
    case CMD_EXEC_UNREACHABLE:             return NET_TASK_OFFLINE;
    case CMD_EXEC_REJECTED:
    case CMD_EXEC_TIME_UNSYNCED:
    case CMD_EXEC_DISPATCH_FAILED:
    default:                               return NET_TASK_FAILED;
  }
}

GwNetworkQueue::GwNetworkQueue()
  : ownsEngineBatch(false),
    batchAction(0),
    totalPoles(0),
    dispatchedCount(0),
    completedCount(0),
    partialCount(0),
    failedCount(0) {
  memset(tasks, 0, sizeof(tasks));
}

bool GwNetworkQueue::begin() {
  ownsEngineBatch = false;
  if (gwCmdEngine.isBatchActive()) {
    gwCmdEngine.cancelBatch("NET_QUEUE_RESET");
  }
  totalPoles = 0;
  dispatchedCount = 0;
  completedCount = 0;
  partialCount = 0;
  failedCount = 0;
  memset(tasks, 0, sizeof(tasks));
  return true;
}

void GwNetworkQueue::syncFromEngine() {
  const GwCommandBatchSummary* b = nullptr;
  if (gwCmdEngine.isBatchActive()) {
    b = &gwCmdEngine.getActiveBatch();
    ownsEngineBatch = true;
  } else {
    ownsEngineBatch = false;
    b = gwCmdEngine.peekLastCompletedBatch();
  }
  if (!b || !b->valid) {
    return;
  }

  batchAction     = b->action;
  totalPoles      = b->totalTargets;
  dispatchedCount = gwCmdEngine.isBatchActive() ? gwCmdEngine.getBatchDispatchedCount() : b->totalTargets;
  completedCount  = b->confirmedAuxCount + b->confirmedOutputOnlyCount;
  partialCount    = b->partialCount;
  failedCount     = b->rejectedCount + b->timeUnsyncedCount + b->timeoutCount +
                    b->dispatchFailCount + b->unreachableCount;

  for (uint8_t i = 0; i < totalPoles && i < GW_MAX_MANAGED_POLES; i++) {
    const GwCommandTargetExec& src = b->targets[i];
    NetworkPoleTask& dst           = tasks[i];
    dst.poleId              = src.poleId;
    dst.action              = src.action;
    dst.feederId            = src.feederId;
    dst.expectedMask        = src.expectedMask;
    dst.seqNumber           = src.seqNumber;
    dst.state               = mapExecToNetworkTaskState(src.status);
    dst.dispatchTimeMs      = src.dispatchTimeMs;
    dst.retries             = src.retries;
    dst.receivedAckMask     = src.receivedAckMask;
    dst.terminalAckMask     = src.terminalAckMask;
    dst.outputConfirmedMask = src.outputConfirmedMask;
    dst.auxConfirmedMask    = src.auxConfirmedMask;
    dst.mcbFaultMask        = src.mcbFaultMask;
    dst.rejectedMask        = src.rejectedMask;
  }
}

bool GwNetworkQueue::startNetworkBatch(uint8_t action, int64_t chatId) {
  GwCommandRequest req;
  gwInitCommandRequest(req, CMD_TARGET_ALL_ACTIVE_POLES, 0, 0,
                       MSCB_FEEDER_MASK_ALL, action, chatId, "NETQ");
  if (!gwCmdEngine.submitRequest(req)) {
    return false;
  }
  syncFromEngine();
  return true;
}

void GwNetworkQueue::onFeederAck(const PktFeederAckPayload& ack) {
  gwCmdEngine.onFeederAck(ack);
  syncFromEngine();
}

void GwNetworkQueue::service() {
  gwCmdEngine.service();
  syncFromEngine();
}

bool GwNetworkQueue::isInProgress() const {
  return ownsEngineBatch && gwCmdEngine.isBatchActive();
}

uint8_t GwNetworkQueue::getAction() const {
  return batchAction;
}

void GwNetworkQueue::cancelBatch() {
  if (gwCmdEngine.isBatchActive()) {
    gwCmdEngine.cancelBatch("NET_QUEUE_CANCEL");
  }
  syncFromEngine();
}
