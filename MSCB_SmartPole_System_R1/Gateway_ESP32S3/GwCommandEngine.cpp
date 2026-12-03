/**
 * @file GwCommandEngine.cpp
 * @brief MSCB Smart Pole Gateway - Authoritative Single Command & Batch Execution Engine (R3.4)
 */

#include "GwCommandEngine.h"
#include "GwRadioDriver.h"
#include <stdio.h>
#include <string.h>

GwCommandEngine gwCmdEngine;

GwCommandEngine::GwCommandEngine() {
  reset();
}

bool GwCommandEngine::begin() {
  reset();
  return true;
}

void GwCommandEngine::reset() {
  batchActive          = false;
  batchDonePending     = false;
  nextCommandId        = 1;
  batchStartMs         = 0;
  lastDispatchMs       = 0;
  batchInFlightCount   = 0;
  batchDispatchedCount = 0;
  singleDoneHead       = 0;
  singleDoneCount      = 0;
  memset(&activeBatch, 0, sizeof(activeBatch));
  memset(&lastCompletedBatch, 0, sizeof(lastCompletedBatch));
  memset(singleSlots, 0, sizeof(singleSlots));
  memset(singleDoneRing, 0, sizeof(singleDoneRing));
}

void GwCommandEngine::pushSingleDone(const GwSingleCommandResult& res) {
  uint8_t idx = (uint8_t)((singleDoneHead + singleDoneCount) % GW_CMD_DONE_RING_CAP);
  if (singleDoneCount == GW_CMD_DONE_RING_CAP) {
    singleDoneHead = (uint8_t)((singleDoneHead + 1U) % GW_CMD_DONE_RING_CAP);
  } else {
    singleDoneCount++;
  }
  singleDoneRing[idx] = res;
}

bool GwCommandEngine::dispatchTarget(GwCommandTargetExec& t,
                                     const char* sourceTag,
                                     int64_t chatId) {
  (void)chatId;
  uint32_t seq = 0;
  // Pass adminChatId=0 to gwMesh so gwCmdEngine retains authoritative result ownership.
  // Single-feeder packets carry groupMask=0x00 on wire per protocol & FieldPole spec.
  uint8_t wireGroupMask = (t.feederId >= 1 && t.feederId <= MSCB_FEEDERS_PER_POLE)
                              ? 0x00
                              : t.expectedMask;
  bool txOk = gwMesh.sendFeederCommand(t.poleId, t.feederId, t.action,
                                       wireGroupMask, seq, 0);
  if (txOk) {
    t.seqNumber      = seq;
    t.status         = CMD_EXEC_DISPATCHED;
    t.dispatchTimeMs = millis();
    return true;
  }

  if (!cmdSecurity.isKeyProvisioned() || !gwRadio.isDetected()) {
    t.status = CMD_EXEC_DISPATCH_FAILED;
  } else {
    t.status = CMD_EXEC_UNREACHABLE;
  }
  gwAuditLog.recordf(GW_AUD_WARN, GW_CAT_CMD, t.poleId, "CMD_TX_FAIL",
                     "%s fdr=0x%02X %s -> %s",
                     sourceTag ? sourceTag : "CMD",
                     (unsigned)t.expectedMask,
                     (t.action == 1) ? "ON" : ((t.action == 0) ? "OFF" : "ACT"),
                     commandExecStatusToString(t.status));
  return false;
}

static CommandExecStatus classifyTerminalMasks(const GwCommandTargetExec& t) {
  if ((t.outputConfirmedMask & t.expectedMask) == t.expectedMask &&
      t.rejectedMask == 0) {
    if ((t.auxConfirmedMask & t.expectedMask) == t.expectedMask &&
        t.feedbackNotConnectedMask == 0) {
      return CMD_EXEC_CONFIRMED_AUX;
    }
    return CMD_EXEC_CONFIRMED_OUTPUT_NO_AUX;
  }
  if (t.outputConfirmedMask != 0) {
    return CMD_EXEC_PARTIAL;
  }
  if (t.timeUnsyncedMask != 0 && t.timeUnsyncedMask == t.rejectedMask) {
    return CMD_EXEC_TIME_UNSYNCED;
  }
  return CMD_EXEC_REJECTED;
}

bool GwCommandEngine::applyAckToExec(GwCommandTargetExec& t,
                                     const PktFeederAckPayload& ack) {
  if (t.status != CMD_EXEC_DISPATCHED ||
      t.poleId != ack.poleId ||
      t.seqNumber != ack.sequenceNumber) {
    return false;
  }

  uint8_t fBit = 0;
  if (ack.feederId >= 1 && ack.feederId <= MSCB_FEEDERS_PER_POLE) {
    fBit = (uint8_t)(1U << (ack.feederId - 1U));
  } else {
    fBit = t.expectedMask;
  }

  t.receivedAckMask |= fBit;
  t.currentRelayMask = ack.currentRelayMask;
  t.currentAuxMask   = ack.currentAuxMask;
  t.currentMcbMask   = ack.currentMcbMask;
  t.lastAckState     = ack.ackState;

  if (mscbIsConfirmedAuxFeederAck(ack.ackState)) {
    t.auxConfirmedMask    |= fBit;
    t.outputConfirmedMask |= fBit;
  } else if (mscbIsConfirmedOutputFeederAck(ack.ackState)) {
    t.outputConfirmedMask |= fBit;
  }

  if (ack.ackState == FEEDER_ACK_FEEDBACK_NOT_CONNECTED ||
      ack.auxFeedbackValid == AUX_NOT_CONNECTED) {
    t.feedbackNotConnectedMask |= fBit;
  } else if (ack.ackState == FEEDER_ACK_FEEDBACK_UNAVAILABLE ||
             ack.auxFeedbackValid == AUX_UNKNOWN) {
    t.feedbackUnavailableMask |= fBit;
  }

  if ((ack.currentMcbMask & fBit) != 0 || ack.ackState == FEEDER_ACK_MCB_TRIPPED) {
    t.mcbFaultMask |= fBit;
  }
  if (ack.ackState == FEEDER_ACK_REJECTED_TIME_UNSYNCED) {
    t.timeUnsyncedMask |= fBit;
  }
  if (mscbIsRejectedFeederAck(ack.ackState)) {
    t.rejectedMask |= fBit;
  }
  if (mscbIsTerminalFeederAck(ack.ackState)) {
    t.terminalAckMask |= fBit;
  }

  if ((t.terminalAckMask & t.expectedMask) == t.expectedMask) {
    t.status = classifyTerminalMasks(t);
    gwAuditLog.recordf((t.status == CMD_EXEC_CONFIRMED_AUX ||
                        t.status == CMD_EXEC_CONFIRMED_OUTPUT_NO_AUX)
                           ? GW_AUD_INFO
                           : GW_AUD_WARN,
                       GW_CAT_ACK, t.poleId, "CMD_ACK",
                       "seq=%lu m=0x%02X -> %s",
                       (unsigned long)t.seqNumber, (unsigned)t.expectedMask,
                       commandExecStatusToString(t.status));
    return true;
  }
  return false;
}

bool GwCommandEngine::submitRequest(const GwCommandRequest& req,
                                    char* outErr, size_t outErrLen,
                                    GwResolvedTargets* outResolved) {
  if (outErr && outErrLen > 0) outErr[0] = '\0';

  if (req.targetKind == CMD_TARGET_EMERGENCY_OFF && batchActive) {
    cancelBatch("PREEMPTED_BY_EMERGENCY_OFF");
  }

  GwResolvedTargets localRes;
  if (!GwCommandTargetResolver::resolve(req, localRes)) {
    if (outResolved) *outResolved = localRes;
    if (outErr && outErrLen > 0) {
      snprintf(outErr, outErrLen, "%s",
               (localRes.errorReason[0] != '\0') ? localRes.errorReason : "Target resolution failed");
    }
    gwAuditLog.recordf(GW_AUD_WARN, GW_CAT_CMD, req.targetPoleId, "CMD_REJECT",
                       "%s: %s", commandTargetKindToString(req.targetKind),
                       localRes.errorReason);
    return false;
  }
  if (outResolved) *outResolved = localRes;

  if (commandExecIsBatchKind(req.targetKind)) {
    return startBatchFromResolved(req, localRes, outErr, outErrLen);
  }
  return startSingleFromResolved(req, localRes, outErr, outErrLen);
}

bool GwCommandEngine::startSingleFromResolved(const GwCommandRequest& req,
                                              const GwResolvedTargets& res,
                                              char* outErr, size_t outErrLen) {
  if (res.count == 0) {
    if (outErr && outErrLen > 0) snprintf(outErr, outErrLen, "No resolved target node");
    return false;
  }

  int freeIdx = -1;
  for (int i = 0; i < GW_CMD_SINGLE_SLOTS; i++) {
    if (!singleSlots[i].active) {
      freeIdx = i;
      break;
    }
  }
  if (freeIdx < 0) {
    if (outErr && outErrLen > 0) snprintf(outErr, outErrLen, "Command engine single queue busy");
    return false;
  }

  SingleExecSlot& s = singleSlots[freeIdx];
  memset(&s, 0, sizeof(s));
  s.active      = true;
  s.commandId   = nextCommandId++;
  s.targetKind  = req.targetKind;
  s.adminChatId = req.adminChatId;
  snprintf(s.sourceTag, sizeof(s.sourceTag), "%s", req.sourceTag);

  const GwResolvedTargetNode& rn = res.nodes[0];
  s.exec.inUse        = true;
  s.exec.poleId       = rn.poleId;
  s.exec.parentPoleId = rn.parentPoleId;
  s.exec.feederId     = rn.feederId;
  s.exec.action       = res.action;
  s.exec.expectedMask = rn.expectedMask;
  s.exec.maxRetries   = rn.offlineHint ? 0 : GW_CMD_MAX_RETRIES;
  s.exec.offlineHint  = rn.offlineHint;
  s.exec.status       = CMD_EXEC_QUEUED;

  if (!dispatchTarget(s.exec, s.sourceTag, s.adminChatId)) {
    if (outErr && outErrLen > 0) {
      snprintf(outErr, outErrLen,
               (s.exec.status == CMD_EXEC_DISPATCH_FAILED)
                   ? "Dispatch failed: key not provisioned or LoRa radio unavailable"
                   : "Target unreachable: no active route to pole");
    }
    s.active = false;
    return false;
  }

  gwAuditLog.recordf(GW_AUD_INFO, GW_CAT_CMD, rn.poleId, "CMD_TX",
                     "%s %s fdr=0x%02X act=%u seq=%lu",
                     s.sourceTag, commandTargetKindToString(req.targetKind),
                     (unsigned)rn.expectedMask, (unsigned)res.action,
                     (unsigned long)s.exec.seqNumber);
  return true;
}

bool GwCommandEngine::startBatchFromResolved(const GwCommandRequest& req,
                                             const GwResolvedTargets& res,
                                             char* outErr, size_t outErrLen) {
  if (batchActive) {
    if (outErr && outErrLen > 0) {
      snprintf(outErr, outErrLen, "Batch already in progress (%u/%u completed)",
               (unsigned)getBatchCompletedCount(), (unsigned)activeBatch.totalTargets);
    }
    return false;
  }
  if (res.count == 0) {
    if (outErr && outErrLen > 0) snprintf(outErr, outErrLen, "No active targets resolved");
    return false;
  }

  memset(&activeBatch, 0, sizeof(activeBatch));
  activeBatch.valid                 = true;
  activeBatch.batchId               = nextCommandId++;
  activeBatch.targetKind            = req.targetKind;
  activeBatch.rootPoleId            = res.rootPoleId;
  activeBatch.action                = res.action;
  activeBatch.feederId              = req.feederId;
  activeBatch.requestedMask         = req.feederMask;
  activeBatch.adminChatId           = req.adminChatId;
  snprintf(activeBatch.sourceTag, sizeof(activeBatch.sourceTag), "%s", req.sourceTag);
  activeBatch.totalTargets          = res.count;
  activeBatch.skippedPendingCount   = res.skippedPendingCount;
  activeBatch.skippedNoFeedersCount = res.skippedNoFeedersCount;
  activeBatch.cycleDetectedCount    = res.cycleDetectedCount;

  for (uint8_t i = 0; i < res.count; i++) {
    GwCommandTargetExec& t = activeBatch.targets[i];
    const GwResolvedTargetNode& rn = res.nodes[i];
    t.inUse         = true;
    t.poleId        = rn.poleId;
    t.parentPoleId  = rn.parentPoleId;
    t.feederId      = rn.feederId;
    t.action        = res.action;
    t.expectedMask  = rn.expectedMask;
    t.status        = CMD_EXEC_QUEUED;
    t.maxRetries    = (req.targetKind == CMD_TARGET_EMERGENCY_OFF)
                          ? 2
                          : (rn.offlineHint ? 0 : GW_CMD_MAX_RETRIES);
    t.isSubGwRoot   = rn.isSubGwRoot;
    t.offlineHint   = rn.offlineHint;
    t.depthFromRoot = rn.depthFromRoot;
  }

  batchActive          = true;
  batchStartMs         = millis();
  lastDispatchMs       = 0;
  batchInFlightCount   = 0;
  batchDispatchedCount = 0;

  gwAuditLog.recordf(GW_AUD_INFO, GW_CAT_CMD, res.rootPoleId, "BATCH_START",
                     "%s n=%u skipP=%u act=%u",
                     commandTargetKindToString(req.targetKind),
                     (unsigned)res.count, (unsigned)res.skippedPendingCount,
                     (unsigned)res.action);

  dispatchNextBatchTargets(batchStartMs);
  tallyBatchCounters();
  if ((uint16_t)getBatchCompletedCount() + activeBatch.partialCount + getBatchFailedCount() >=
      activeBatch.totalTargets) {
    finalizeActiveBatch(millis());
  }
  return true;
}

void GwCommandEngine::dispatchNextBatchTargets(uint32_t nowMs) {
  if (!batchActive) return;
  uint32_t intervalMs = (activeBatch.targetKind == CMD_TARGET_EMERGENCY_OFF)
                            ? GW_CMD_EMERG_INTERVAL_MS
                            : GW_CMD_BATCH_INTERVAL_MS;
  bool holdAllFeederSettle = false;
  if (activeBatch.targetKind != CMD_TARGET_EMERGENCY_OFF && batchInFlightCount > 0) {
    for (uint8_t i = 0; i < activeBatch.totalTargets; i++) {
      const GwCommandTargetExec& cur = activeBatch.targets[i];
      if (cur.status == CMD_EXEC_DISPATCHED &&
          (cur.feederId == 0x00 || cur.feederId == 0xF0)) {
        holdAllFeederSettle = true;
        break;
      }
    }
  }

  for (uint8_t i = 0; i < activeBatch.totalTargets; i++) {
    if (batchInFlightCount >= GW_CMD_MAX_IN_FLIGHT) break;
    if (batchDispatchedCount > 0 && (nowMs - lastDispatchMs) < intervalMs) break;

    GwCommandTargetExec& t = activeBatch.targets[i];
    if (t.status != CMD_EXEC_QUEUED) continue;

    // Multi-feeder / ALL-FEEDER commands generate up to 6 verification ACKs over
    // half-duplex LoRa; serialize behind active ALL-FEEDER in-flight slot until
    // ACKs return or GW_CMD_ALL_SETTLE_MS elapses (except EMERGENCY_OFF).
    if (holdAllFeederSettle &&
        batchDispatchedCount > 0 &&
        (t.feederId == 0x00 || t.feederId == 0xF0) &&
        (nowMs - lastDispatchMs) < GW_CMD_ALL_SETTLE_MS) {
      break;
    }

    lastDispatchMs = nowMs;
    if (dispatchTarget(t, activeBatch.sourceTag, activeBatch.adminChatId)) {
      batchDispatchedCount++;
      batchInFlightCount++;
      if (activeBatch.targetKind != CMD_TARGET_EMERGENCY_OFF &&
          (t.feederId == 0x00 || t.feederId == 0xF0)) {
        holdAllFeederSettle = true;
      }
    }
  }
}

void GwCommandEngine::checkTargetTimeouts(uint32_t nowMs) {
  for (int i = 0; i < GW_CMD_SINGLE_SLOTS; i++) {
    if (!singleSlots[i].active) continue;
    GwCommandTargetExec& t = singleSlots[i].exec;
    if (t.status == CMD_EXEC_DISPATCHED &&
        (nowMs - t.dispatchTimeMs) >= GW_CMD_TARGET_TIMEOUT_MS) {
      if (t.retries < t.maxRetries) {
        gwMesh.releaseTrackedCommandSeq(t.seqNumber);
        t.retries++;
        if (dispatchTarget(t, singleSlots[i].sourceTag, singleSlots[i].adminChatId)) {
          continue;
        }
      } else {
        gwMesh.releaseTrackedCommandSeq(t.seqNumber);
        t.status = t.offlineHint ? CMD_EXEC_UNREACHABLE : CMD_EXEC_TIMEOUT;
      }
      GwSingleCommandResult done;
      done.valid       = true;
      done.commandId   = singleSlots[i].commandId;
      done.targetKind  = singleSlots[i].targetKind;
      done.adminChatId = singleSlots[i].adminChatId;
      snprintf(done.sourceTag, sizeof(done.sourceTag), "%s", singleSlots[i].sourceTag);
      done.exec        = t;
      singleSlots[i].active = false;
      pushSingleDone(done);
    }
  }

  if (!batchActive) return;
  for (uint8_t i = 0; i < activeBatch.totalTargets; i++) {
    GwCommandTargetExec& t = activeBatch.targets[i];
    if (t.status == CMD_EXEC_DISPATCHED &&
        (nowMs - t.dispatchTimeMs) >= GW_CMD_TARGET_TIMEOUT_MS) {
      if (t.retries < t.maxRetries) {
        gwMesh.releaseTrackedCommandSeq(t.seqNumber);
        t.retries++;
        if (dispatchTarget(t, activeBatch.sourceTag, activeBatch.adminChatId)) {
          continue;
        }
        if (batchInFlightCount > 0) batchInFlightCount--;
      } else {
        gwMesh.releaseTrackedCommandSeq(t.seqNumber);
        if ((t.outputConfirmedMask & t.expectedMask) != 0) {
          t.status = CMD_EXEC_PARTIAL;
        } else {
          t.status = t.offlineHint ? CMD_EXEC_UNREACHABLE : CMD_EXEC_TIMEOUT;
        }
        if (batchInFlightCount > 0) batchInFlightCount--;
      }
    }
  }
}

void GwCommandEngine::tallyBatchCounters() {
  activeBatch.confirmedAuxCount        = 0;
  activeBatch.confirmedOutputOnlyCount = 0;
  activeBatch.partialCount             = 0;
  activeBatch.rejectedCount            = 0;
  activeBatch.timeUnsyncedCount        = 0;
  activeBatch.timeoutCount             = 0;
  activeBatch.dispatchFailCount        = 0;
  activeBatch.unreachableCount         = 0;
  activeBatch.mcbFaultTargetCount    = 0;

  for (uint8_t i = 0; i < activeBatch.totalTargets; i++) {
    const GwCommandTargetExec& t = activeBatch.targets[i];
    if (t.mcbFaultMask != 0) activeBatch.mcbFaultTargetCount++;
    switch (t.status) {
      case CMD_EXEC_CONFIRMED_AUX:           activeBatch.confirmedAuxCount++; break;
      case CMD_EXEC_CONFIRMED_OUTPUT_NO_AUX: activeBatch.confirmedOutputOnlyCount++; break;
      case CMD_EXEC_PARTIAL:                 activeBatch.partialCount++; break;
      case CMD_EXEC_REJECTED:                activeBatch.rejectedCount++; break;
      case CMD_EXEC_TIME_UNSYNCED:           activeBatch.timeUnsyncedCount++; break;
      case CMD_EXEC_TIMEOUT:                 activeBatch.timeoutCount++; break;
      case CMD_EXEC_DISPATCH_FAILED:         activeBatch.dispatchFailCount++; break;
      case CMD_EXEC_UNREACHABLE:             activeBatch.unreachableCount++; break;
      default: break;
    }
  }
}

void GwCommandEngine::finalizeActiveBatch(uint32_t nowMs) {
  tallyBatchCounters();
  activeBatch.durationSec = (nowMs >= batchStartMs) ? ((nowMs - batchStartMs) / 1000UL) : 0;
  batchActive       = false;
  batchInFlightCount = 0;
  lastCompletedBatch = activeBatch;
  batchDonePending   = true;

  gwAuditLog.recordf((getBatchFailedCount() == 0 && activeBatch.partialCount == 0)
                         ? GW_AUD_INFO
                         : GW_AUD_WARN,
                     GW_CAT_CMD, activeBatch.rootPoleId, "BATCH_DONE",
                     "%s ok=%u/%u fail=%u skipP=%u",
                     commandTargetKindToString(activeBatch.targetKind),
                     (unsigned)getBatchCompletedCount(),
                     (unsigned)activeBatch.totalTargets,
                     (unsigned)(getBatchFailedCount() + activeBatch.partialCount),
                     (unsigned)activeBatch.skippedPendingCount);
}

void GwCommandEngine::onFeederAck(const PktFeederAckPayload& ack) {
  for (int i = 0; i < GW_CMD_SINGLE_SLOTS; i++) {
    if (!singleSlots[i].active) continue;
    if (applyAckToExec(singleSlots[i].exec, ack)) {
      gwMesh.releaseTrackedCommandSeq(singleSlots[i].exec.seqNumber);
      GwSingleCommandResult done;
      done.valid       = true;
      done.commandId   = singleSlots[i].commandId;
      done.targetKind  = singleSlots[i].targetKind;
      done.adminChatId = singleSlots[i].adminChatId;
      snprintf(done.sourceTag, sizeof(done.sourceTag), "%s", singleSlots[i].sourceTag);
      done.exec        = singleSlots[i].exec;
      singleSlots[i].active = false;
      pushSingleDone(done);
      return;
    }
  }

  if (!batchActive) return;
  for (uint8_t i = 0; i < activeBatch.totalTargets; i++) {
    GwCommandTargetExec& t = activeBatch.targets[i];
    if (applyAckToExec(t, ack)) {
      gwMesh.releaseTrackedCommandSeq(t.seqNumber);
      if (batchInFlightCount > 0) batchInFlightCount--;
      break;
    }
  }
}

void GwCommandEngine::service() {
  uint32_t now = millis();
  checkTargetTimeouts(now);
  if (!batchActive) return;

  dispatchNextBatchTargets(now);
  tallyBatchCounters();
  uint16_t doneCount = (uint16_t)getBatchCompletedCount() +
                       (uint16_t)activeBatch.partialCount +
                       (uint16_t)getBatchFailedCount();
  if (doneCount >= activeBatch.totalTargets) {
    finalizeActiveBatch(now);
  }
}

bool GwCommandEngine::ownsSequenceNumber(uint32_t seqNumber) const {
  if (seqNumber == 0) return false;
  for (int i = 0; i < GW_CMD_SINGLE_SLOTS; i++) {
    if (singleSlots[i].active && singleSlots[i].exec.seqNumber == seqNumber) {
      return true;
    }
  }
  for (uint8_t i = 0; i < singleDoneCount; i++) {
    uint8_t idx = (uint8_t)((singleDoneHead + i) % GW_CMD_DONE_RING_CAP);
    if (singleDoneRing[idx].valid && singleDoneRing[idx].exec.seqNumber == seqNumber) {
      return true;
    }
  }
  if (batchActive || batchDonePending) {
    for (uint8_t i = 0; i < activeBatch.totalTargets; i++) {
      if (activeBatch.targets[i].seqNumber == seqNumber) return true;
    }
  }
  return false;
}

bool GwCommandEngine::pollSingleResult(GwSingleCommandResult& outResult) {
  if (singleDoneCount == 0) return false;
  outResult = singleDoneRing[singleDoneHead];
  singleDoneRing[singleDoneHead].valid = false;
  singleDoneHead = (uint8_t)((singleDoneHead + 1U) % GW_CMD_DONE_RING_CAP);
  singleDoneCount--;
  return true;
}

bool GwCommandEngine::pollCompletedBatch(GwCommandBatchSummary& outBatch) {
  if (!batchDonePending) return false;
  outBatch = lastCompletedBatch;
  batchDonePending = false;
  return true;
}

const GwCommandBatchSummary* GwCommandEngine::peekLastCompletedBatch() const {
  return lastCompletedBatch.valid ? &lastCompletedBatch : nullptr;
}

void GwCommandEngine::cancelBatch(const char* reason) {
  if (!batchActive) return;
  for (uint8_t i = 0; i < activeBatch.totalTargets; i++) {
    gwMesh.releaseTrackedCommandSeq(activeBatch.targets[i].seqNumber);
    if (!commandExecIsTerminal(activeBatch.targets[i].status)) {
      activeBatch.targets[i].status = CMD_EXEC_REJECTED;
    }
  }
  gwAuditLog.record(GW_AUD_WARN, GW_CAT_CMD, activeBatch.rootPoleId, "BATCH_CANCEL",
                    reason ? reason : "Cancelled");
  finalizeActiveBatch(millis());
}

size_t GwCommandEngine::formatBatchStartMarkdown(const GwCommandBatchSummary& b,
                                                 const GwResolvedTargets& res,
                                                 char* outBuf, size_t maxLen) {
  if (!outBuf || maxLen == 0) return 0;
  const char* actStr = (b.action == 1) ? "ON" : "OFF";
  int n = 0;
  if (b.targetKind == CMD_TARGET_SUBGW_SUBTREE) {
    n = snprintf(outBuf, maxLen,
                 "⏳ *SUB-GW SUBTREE %s STARTED*\n"
                 "Root Sub-GW: `0x%04X`\n"
                 "Resolved Subtree Targets: *%u* pole(s) (max %d in-flight)\n"
                 "Skipped Pending ACK: %u | No Active Feeders: %u\n"
                 "Completion report follows real Field Pole ACKs.",
                 actStr, b.rootPoleId, (unsigned)b.totalTargets,
                 (int)GW_CMD_MAX_IN_FLIGHT,
                 (unsigned)res.skippedPendingCount,
                 (unsigned)res.skippedNoFeedersCount);
  } else if (b.targetKind == CMD_TARGET_LOGICAL_FEEDER_NETWORK) {
    n = snprintf(outBuf, maxLen,
                 "⏳ *FEEDER CIRCUIT F%u %s STARTED*\n"
                 "Active Targets: *%u* pole(s) | Skipped Pending: %u\n"
                 "Awaiting real Pole ACKs...",
                 (unsigned)b.feederId, actStr, (unsigned)b.totalTargets,
                 (unsigned)res.skippedPendingCount);
  } else if (b.targetKind == CMD_TARGET_EMERGENCY_OFF) {
    n = snprintf(outBuf, maxLen,
                 "🛑 *EMERGENCY ALL-OFF STARTED*\n"
                 "Dispatching OFF to *%u* active pole(s) at high priority...",
                 (unsigned)b.totalTargets);
  } else {
    n = snprintf(outBuf, maxLen,
                 "⏳ *NETWORK ALL %s STARTED*\n"
                 "Targeted Active Poles: *%u* | Skipped Pending: %u\n"
                 "Completion report follows real Field Pole ACKs.",
                 actStr, (unsigned)b.totalTargets, (unsigned)res.skippedPendingCount);
  }
  return (n > 0) ? (((size_t)n < maxLen) ? (size_t)n : (maxLen - 1)) : 0;
}

size_t GwCommandEngine::formatBatchResultMarkdown(const GwCommandBatchSummary& b,
                                                  char* outBuf, size_t maxLen) {
  if (!outBuf || maxLen == 0) return 0;
  uint8_t okTotal = b.confirmedAuxCount + b.confirmedOutputOnlyCount;
  uint8_t failTotal = b.rejectedCount + b.timeUnsyncedCount + b.timeoutCount +
                      b.dispatchFailCount + b.unreachableCount;
  const char* actStr = (b.action == 1) ? "ON" : "OFF";
  const char* hdr =
      (b.targetKind == CMD_TARGET_SUBGW_SUBTREE)
          ? ((failTotal == 0 && b.partialCount == 0)
                 ? "✅ *SUB-GW SUBTREE COMPLETE*"
                 : "⚠️ *SUB-GW SUBTREE COMPLETE WITH ISSUES*")
      : (b.targetKind == CMD_TARGET_LOGICAL_FEEDER_NETWORK)
          ? ((failTotal == 0 && b.partialCount == 0)
                 ? "✅ *FEEDER CIRCUIT COMPLETE*"
                 : "⚠️ *FEEDER CIRCUIT COMPLETE WITH ISSUES*")
      : (b.targetKind == CMD_TARGET_EMERGENCY_OFF)
          ? ((failTotal == 0 && b.partialCount == 0)
                 ? "✅ *EMERGENCY OFF COMPLETE*"
                 : "⚠️ *EMERGENCY OFF PARTIAL/FAILED*")
          : ((failTotal == 0 && b.partialCount == 0)
                 ? "✅ *NETWORK BATCH COMPLETE*"
                 : "⚠️ *NETWORK BATCH PARTIAL/FAILED*");

  size_t off = 0;
  int n = snprintf(outBuf, maxLen,
                   "%s (%s, %lus)\n"
                   "Targets: *%u* | Confirmed: *%u* (AUX:%u Out:%u)\n"
                   "Partial: %u | Timeout: %u | Unreachable: %u | Rej: %u | TimeUnsync: %u\n"
                   "Skipped Pending: %u | No Active Feeders: %u",
                   hdr, actStr, (unsigned long)b.durationSec,
                   (unsigned)b.totalTargets, (unsigned)okTotal,
                   (unsigned)b.confirmedAuxCount, (unsigned)b.confirmedOutputOnlyCount,
                   (unsigned)b.partialCount, (unsigned)b.timeoutCount,
                   (unsigned)b.unreachableCount, (unsigned)b.rejectedCount,
                   (unsigned)b.timeUnsyncedCount,
                   (unsigned)b.skippedPendingCount, (unsigned)b.skippedNoFeedersCount);
  if (n > 0) off = ((size_t)n < maxLen) ? (size_t)n : (maxLen - 1);

  if (b.mcbFaultTargetCount > 0 && off + 32 < maxLen) {
    n = snprintf(outBuf + off, maxLen - off, "\n🚨 MCB Tripped Poles: %u",
                 (unsigned)b.mcbFaultTargetCount);
    if (n > 0) off += (size_t)n;
  }

  // Append per-target failure summary (bounded so message fits Telegram cleanly)
  uint8_t listed = 0;
  for (uint8_t i = 0; i < b.totalTargets && listed < 6 && (off + 40) < maxLen; i++) {
    const GwCommandTargetExec& t = b.targets[i];
    if (t.status == CMD_EXEC_CONFIRMED_AUX ||
        t.status == CMD_EXEC_CONFIRMED_OUTPUT_NO_AUX) {
      continue;
    }
    if (listed == 0) {
      n = snprintf(outBuf + off, maxLen - off, "\nFailures:");
      if (n > 0) off += (size_t)n;
    }
    n = snprintf(outBuf + off, maxLen - off, " 0x%04X(%s)",
                 t.poleId, commandExecStatusToString(t.status));
    if (n > 0) off += (size_t)n;
    listed++;
  }
  outBuf[maxLen - 1] = '\0';
  return off;
}

size_t GwCommandEngine::formatSingleResultMarkdown(const GwSingleCommandResult& r,
                                                   char* outBuf, size_t maxLen) {
  if (!outBuf || maxLen == 0) return 0;
  const GwCommandTargetExec& e = r.exec;
  const char* fdrLabel = (e.feederId >= 1 && e.feederId <= 6) ? "F" : "Mask";
  unsigned fdrVal = (e.feederId >= 1 && e.feederId <= 6) ? e.feederId : e.expectedMask;
  const char* actStr = (e.action == MSCB_FEEDER_ACT_ACTIVATE)   ? "ACTIVATE"
                     : (e.action == MSCB_FEEDER_ACT_DEACTIVATE) ? "DEACTIVATE"
                     : (e.action == 1)                          ? "ON"
                                                                : "OFF";

  const char* hdr = "⚠️ *COMMAND RESULT*";
  if (e.status == CMD_EXEC_CONFIRMED_AUX) {
    hdr = "✅ *CONFIRMED (Contactor AUX Closed)*";
  } else if (e.status == CMD_EXEC_CONFIRMED_OUTPUT_NO_AUX) {
    hdr = "✅ *OUTPUT CONFIRMED (AUX Not Connected)*";
  } else if (e.status == CMD_EXEC_PARTIAL) {
    hdr = "⚠️ *PARTIAL EXECUTION*";
  } else if (e.status == CMD_EXEC_TIME_UNSYNCED) {
    hdr = "⚠️ *REJECTED (Pole Time Unsynced)*";
  } else if (e.status == CMD_EXEC_TIMEOUT) {
    hdr = "⏱️ *COMMAND TIMED OUT*";
  } else if (e.status == CMD_EXEC_UNREACHABLE) {
    hdr = "🔴 *TARGET UNREACHABLE*";
  } else if (e.status == CMD_EXEC_REJECTED) {
    hdr = (e.mcbFaultMask != 0) ? "🚨 *MCB TRIPPED / FAULT*" : "❌ *COMMAND REJECTED*";
  }

  int n = snprintf(outBuf, maxLen,
                   "%s\n"
                   "Pole: `0x%04X` | %s %u | Action: %s | Seq: #%lu\n"
                   "Status: *%s*\n"
                   "Relay=0x%02X AUX=0x%02X MCB=0x%02X",
                   hdr, e.poleId, fdrLabel, fdrVal, actStr,
                   (unsigned long)e.seqNumber,
                   commandExecStatusToString(e.status),
                   (unsigned)e.currentRelayMask,
                   (unsigned)e.currentAuxMask,
                   (unsigned)e.currentMcbMask);
  return (n > 0) ? (((size_t)n < maxLen) ? (size_t)n : (maxLen - 1)) : 0;
}
