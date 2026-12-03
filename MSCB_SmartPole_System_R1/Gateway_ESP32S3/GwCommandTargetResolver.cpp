/**
 * @file GwCommandTargetResolver.cpp
 * @brief MSCB Smart Pole Gateway - Authoritative Command Target Resolver (R3.4)
 */

#include "GwCommandTargetResolver.h"
#include <stdio.h>
#include <string.h>

static bool isPoleInList(const uint16_t* ids, uint8_t count, uint16_t poleId) {
  for (uint8_t i = 0; i < count; i++) {
    if (ids[i] == poleId) return true;
  }
  return false;
}

static bool isPoleOfflineOrUnreachable(uint16_t poleId) {
  return gwHeartbeat.isPoleConfirmedOffline(poleId) ||
         gwHeartbeat.isPoleUnreachableViaParent(poleId);
}

uint8_t GwCommandTargetResolver::computeControllableMask(uint16_t poleId,
                                                         uint8_t requestedMask,
                                                         bool emergencyOff) {
  uint8_t baseMask = (requestedMask == 0) ? (uint8_t)MSCB_FEEDER_MASK_ALL
                                          : (uint8_t)(requestedMask & MSCB_FEEDER_MASK_ALL);
  uint8_t removedMask = gwRegistry.getFeederRemovedMask(poleId);
  uint8_t outMask = (uint8_t)(baseMask & (~removedMask) & MSCB_FEEDER_MASK_ALL);
  if (!emergencyOff) {
    uint8_t disabledMask = gwRegistry.getFeederDisabledMask(poleId);
    outMask = (uint8_t)(outMask & (~disabledMask) & MSCB_FEEDER_MASK_ALL);
  }
  return outMask;
}

uint8_t GwCommandTargetResolver::countDirectActiveChildren(uint16_t poleId) {
  if (!mscbIsValidAssignedPoleId(poleId)) return 0;
  uint8_t cnt = 0;
  uint8_t total = gwRegistry.getActiveCount();
  for (uint8_t i = 0; i < total; i++) {
    const RegisteredPole* p = gwRegistry.getPoleByIndex(i);
    if (p && p->status == POLE_STATUS_ACTIVE && p->primaryParent == poleId) {
      cnt++;
    }
  }
  return cnt;
}

uint8_t GwCommandTargetResolver::countSubtreeActiveDescendants(uint16_t rootPoleId,
                                                               bool* outCycleDetected) {
  if (outCycleDetected) *outCycleDetected = false;
  if (!mscbIsValidAssignedPoleId(rootPoleId)) return 0;

  uint16_t queue[GW_MAX_MANAGED_POLES];
  uint16_t visited[GW_MAX_MANAGED_POLES];
  uint8_t qHead = 0, qTail = 0, visCount = 0;
  uint8_t descCount = 0;

  queue[qTail++] = rootPoleId;
  visited[visCount++] = rootPoleId;

  uint8_t total = gwRegistry.getActiveCount();
  while (qHead < qTail) {
    uint16_t currId = queue[qHead++];
    for (uint8_t i = 0; i < total; i++) {
      const RegisteredPole* c = gwRegistry.getPoleByIndex(i);
      if (!c || c->primaryParent != currId) continue;
      if (isPoleInList(visited, visCount, c->poleId)) {
        if (outCycleDetected) *outCycleDetected = true;
        continue;
      }
      if (visCount < GW_MAX_MANAGED_POLES) {
        visited[visCount++] = c->poleId;
      }
      if (c->status != POLE_STATUS_ACTIVE) {
        continue;
      }
      descCount++;
      if (qTail < GW_MAX_MANAGED_POLES) {
        queue[qTail++] = c->poleId;
      }
    }
  }
  return descCount;
}

static bool addSinglePoleTarget(const RegisteredPole* pole,
                                uint8_t feederId,
                                uint8_t expectedMask,
                                uint8_t depthFromRoot,
                                bool isSubGwRoot,
                                GwResolvedTargets& out) {
  if (!pole || out.count >= GW_MAX_MANAGED_POLES) return false;
  GwResolvedTargetNode& node = out.nodes[out.count++];
  node.poleId       = pole->poleId;
  node.parentPoleId = pole->primaryParent;
  node.feederId     = feederId;
  node.expectedMask = expectedMask;
  node.depthFromRoot = depthFromRoot;
  node.isSubGwRoot  = isSubGwRoot;
  node.offlineHint  = isPoleOfflineOrUnreachable(pole->poleId);
  return true;
}

static const RegisteredPole* validateActiveTargetPole(uint16_t poleId, GwResolvedTargets& out) {
  if (!mscbIsValidAssignedPoleId(poleId)) {
    snprintf(out.errorReason, sizeof(out.errorReason), "Invalid Pole ID");
    return nullptr;
  }
  RegisteredPole* any = gwRegistry.findPoleById(poleId);
  if (!any) {
    snprintf(out.errorReason, sizeof(out.errorReason), "Target Pole 0x%04X not found", poleId);
    return nullptr;
  }
  if (any->status == POLE_STATUS_PENDING_ACK) {
    out.skippedPendingCount++;
    snprintf(out.errorReason, sizeof(out.errorReason),
             "Pole 0x%04X handshake still pending ACK", poleId);
    return nullptr;
  }
  if (any->status != POLE_STATUS_ACTIVE) {
    snprintf(out.errorReason, sizeof(out.errorReason),
             "Pole 0x%04X is not active", poleId);
    return nullptr;
  }
  return any;
}

bool GwCommandTargetResolver::resolve(const GwCommandRequest& req, GwResolvedTargets& out) {
  memset(&out, 0, sizeof(out));
  out.targetKind = req.targetKind;
  out.action     = (req.targetKind == CMD_TARGET_EMERGENCY_OFF) ? 0 : req.action;
  out.rootPoleId = req.targetPoleId;

  const bool isEmerg = (req.targetKind == CMD_TARGET_EMERGENCY_OFF);
  const bool isActionLifecycle = (req.action == MSCB_FEEDER_ACT_ACTIVATE ||
                                  req.action == MSCB_FEEDER_ACT_DEACTIVATE);

  switch (req.targetKind) {
    case CMD_TARGET_SINGLE_FEEDER: {
      if (req.feederId < 1 || req.feederId > MSCB_FEEDERS_PER_POLE) {
        snprintf(out.errorReason, sizeof(out.errorReason), "Invalid feeder number (1..6)");
        return false;
      }
      const RegisteredPole* p = validateActiveTargetPole(req.targetPoleId, out);
      if (!p) return false;

      if (!isActionLifecycle) {
        FeederLifecycleStatus st = gwRegistry.getFeederStatus(p->poleId, req.feederId);
        if (st == FEEDER_STATUS_DEACTIVATED || st == FEEDER_STATUS_REMOVED) {
          snprintf(out.errorReason, sizeof(out.errorReason),
                   "Feeder F%u on Pole 0x%04X is %s",
                   (unsigned)req.feederId, p->poleId,
                   GwNodeRegistry::feederStatusToString(st));
          return false;
        }
      }
      addSinglePoleTarget(p, req.feederId, mscbFeederMaskForId(req.feederId), 0, false, out);
      out.valid = true;
      return true;
    }

    case CMD_TARGET_SINGLE_POLE:
    case CMD_TARGET_POLE_ALL_FEEDERS:
    case CMD_TARGET_POLE_FEEDER_MASK: {
      const RegisteredPole* p = validateActiveTargetPole(req.targetPoleId, out);
      if (!p) return false;

      uint8_t reqMask = (req.targetKind == CMD_TARGET_POLE_FEEDER_MASK)
                            ? (uint8_t)(req.feederMask & MSCB_FEEDER_MASK_ALL)
                            : ((req.feederMask != 0) ? (uint8_t)(req.feederMask & MSCB_FEEDER_MASK_ALL)
                                                     : (uint8_t)MSCB_FEEDER_MASK_ALL);
      if (req.targetKind == CMD_TARGET_POLE_FEEDER_MASK && reqMask == 0) {
        snprintf(out.errorReason, sizeof(out.errorReason), "Empty feeder mask specified");
        return false;
      }
      uint8_t effMask = computeControllableMask(p->poleId, reqMask, false);
      if (effMask == 0) {
        out.skippedNoFeedersCount++;
        snprintf(out.errorReason, sizeof(out.errorReason),
                 "No active controllable feeders on Pole 0x%04X", p->poleId);
        return false;
      }
      uint8_t wireFdr = (effMask == MSCB_FEEDER_MASK_ALL) ? 0x00 : 0xF0;
      addSinglePoleTarget(p, wireFdr, effMask, 0, false, out);
      out.valid = true;
      return true;
    }

    case CMD_TARGET_SUBGW_LOCAL: {
      const RegisteredPole* p = validateActiveTargetPole(req.targetPoleId, out);
      if (!p) return false;
      if (countDirectActiveChildren(p->poleId) == 0) {
        snprintf(out.errorReason, sizeof(out.errorReason),
                 "Pole 0x%04X is not a Sub-Gateway (no active children)", p->poleId);
        return false;
      }
      uint8_t effMask = computeControllableMask(p->poleId, req.feederMask, false);
      if (effMask == 0) {
        out.skippedNoFeedersCount++;
        snprintf(out.errorReason, sizeof(out.errorReason),
                 "No active local feeders on Sub-Gateway 0x%04X", p->poleId);
        return false;
      }
      uint8_t wireFdr = (effMask == MSCB_FEEDER_MASK_ALL) ? 0x00 : 0xF0;
      addSinglePoleTarget(p, wireFdr, effMask, 0, true, out);
      out.valid = true;
      return true;
    }

    case CMD_TARGET_SUBGW_SUBTREE: {
      const RegisteredPole* root = validateActiveTargetPole(req.targetPoleId, out);
      if (!root) return false;
      if (countDirectActiveChildren(root->poleId) == 0) {
        snprintf(out.errorReason, sizeof(out.errorReason),
                 "Pole 0x%04X is not a Sub-Gateway (no active children)", root->poleId);
        return false;
      }

      uint16_t qIds[GW_MAX_MANAGED_POLES];
      uint8_t  qDepth[GW_MAX_MANAGED_POLES];
      uint16_t visited[GW_MAX_MANAGED_POLES];
      uint8_t qHead = 0, qTail = 0, visCount = 0;

      qIds[qTail]    = root->poleId;
      qDepth[qTail]  = 0;
      qTail++;
      visited[visCount++] = root->poleId;

      uint8_t regTotal = gwRegistry.getActiveCount();
      while (qHead < qTail) {
        uint16_t currId = qIds[qHead];
        uint8_t  depth  = qDepth[qHead];
        qHead++;

        const RegisteredPole* currPole = gwRegistry.findActivePoleById(currId);
        if (currPole) {
          uint8_t effMask = computeControllableMask(currPole->poleId, req.feederMask, false);
          if (effMask == 0) {
            out.skippedNoFeedersCount++;
          } else {
            uint8_t wireFdr = (effMask == MSCB_FEEDER_MASK_ALL) ? 0x00 : 0xF0;
            addSinglePoleTarget(currPole, wireFdr, effMask, depth, (depth == 0), out);
          }
        }

        for (uint8_t i = 0; i < regTotal; i++) {
          const RegisteredPole* c = gwRegistry.getPoleByIndex(i);
          if (!c || c->primaryParent != currId) continue;
          if (c->poleId == currId || isPoleInList(visited, visCount, c->poleId)) {
            out.cycleDetectedCount++;
            continue;
          }
          if (visCount < GW_MAX_MANAGED_POLES) {
            visited[visCount++] = c->poleId;
          }
          if (c->status == POLE_STATUS_PENDING_ACK) {
            out.skippedPendingCount++;
            continue;
          }
          if (c->status != POLE_STATUS_ACTIVE) {
            continue;
          }
          if (qTail < GW_MAX_MANAGED_POLES) {
            qIds[qTail]   = c->poleId;
            qDepth[qTail] = (uint8_t)(depth + 1);
            qTail++;
          }
        }
      }

      if (out.count == 0) {
        snprintf(out.errorReason, sizeof(out.errorReason),
                 "No active controllable feeders in Sub-GW 0x%04X subtree", root->poleId);
        return false;
      }
      out.valid = true;
      return true;
    }

    case CMD_TARGET_LOGICAL_FEEDER_NETWORK: {
      if (req.feederId < 1 || req.feederId > MSCB_FEEDERS_PER_POLE) {
        snprintf(out.errorReason, sizeof(out.errorReason), "Invalid logical feeder number (1..6)");
        return false;
      }
      uint8_t fBit = mscbFeederMaskForId(req.feederId);
      uint8_t total = gwRegistry.getActiveCount();
      for (uint8_t i = 0; i < total; i++) {
        const RegisteredPole* p = gwRegistry.getPoleByIndex(i);
        if (!p) continue;
        if (p->status == POLE_STATUS_PENDING_ACK) {
          out.skippedPendingCount++;
          continue;
        }
        if (p->status != POLE_STATUS_ACTIVE) continue;
        if (!gwRegistry.isFeederControllable(p->poleId, req.feederId)) {
          out.skippedNoFeedersCount++;
          continue;
        }
        addSinglePoleTarget(p, req.feederId, fBit, 0, false, out);
      }
      if (out.count == 0) {
        snprintf(out.errorReason, sizeof(out.errorReason),
                 "No active poles have controllable Feeder F%u", (unsigned)req.feederId);
        return false;
      }
      out.valid = true;
      return true;
    }

    case CMD_TARGET_POLE_GROUP: {
      if (req.explicitPoleCount == 0) {
        snprintf(out.errorReason, sizeof(out.errorReason), "Empty pole group list");
        return false;
      }
      uint16_t seen[GW_MAX_MANAGED_POLES];
      uint8_t seenCount = 0;
      uint8_t lim = (req.explicitPoleCount > GW_MAX_MANAGED_POLES)
                        ? (uint8_t)GW_MAX_MANAGED_POLES
                        : req.explicitPoleCount;
      for (uint8_t i = 0; i < lim; i++) {
        uint16_t pid = req.explicitPoleIds[i];
        if (!mscbIsValidAssignedPoleId(pid) || isPoleInList(seen, seenCount, pid)) continue;
        seen[seenCount++] = pid;

        RegisteredPole* p = gwRegistry.findPoleById(pid);
        if (!p) continue;
        if (p->status == POLE_STATUS_PENDING_ACK) {
          out.skippedPendingCount++;
          continue;
        }
        if (p->status != POLE_STATUS_ACTIVE) continue;

        uint8_t effMask = 0;
        uint8_t wireFdr = 0x00;
        if (req.feederId >= 1 && req.feederId <= MSCB_FEEDERS_PER_POLE) {
          if (gwRegistry.isFeederControllable(p->poleId, req.feederId)) {
            effMask = mscbFeederMaskForId(req.feederId);
            wireFdr = req.feederId;
          }
        } else {
          effMask = computeControllableMask(p->poleId, req.feederMask, false);
          wireFdr = (effMask == MSCB_FEEDER_MASK_ALL) ? 0x00 : 0xF0;
        }
        if (effMask == 0) {
          out.skippedNoFeedersCount++;
          continue;
        }
        addSinglePoleTarget(p, wireFdr, effMask, 0, false, out);
      }
      if (out.count == 0) {
        snprintf(out.errorReason, sizeof(out.errorReason), "No eligible active poles in group");
        return false;
      }
      out.valid = true;
      return true;
    }

    case CMD_TARGET_ALL_ACTIVE_POLES:
    case CMD_TARGET_EMERGENCY_OFF: {
      uint8_t total = gwRegistry.getActiveCount();
      for (uint8_t i = 0; i < total; i++) {
        const RegisteredPole* p = gwRegistry.getPoleByIndex(i);
        if (!p) continue;
        if (p->status == POLE_STATUS_PENDING_ACK) {
          out.skippedPendingCount++;
          continue;
        }
        if (p->status != POLE_STATUS_ACTIVE) continue;

        uint8_t effMask = computeControllableMask(p->poleId, req.feederMask, isEmerg);
        if (effMask == 0) {
          out.skippedNoFeedersCount++;
          continue;
        }
        uint8_t wireFdr = (effMask == MSCB_FEEDER_MASK_ALL) ? 0x00 : 0xF0;
        addSinglePoleTarget(p, wireFdr, effMask, 0, false, out);
      }
      if (out.count == 0) {
        snprintf(out.errorReason, sizeof(out.errorReason),
                 (out.skippedPendingCount > 0)
                     ? "No handshake-confirmed active poles (pending ACK)"
                     : "No active poles registered");
        return false;
      }
      out.valid = true;
      return true;
    }

    default:
      snprintf(out.errorReason, sizeof(out.errorReason), "Unsupported command target kind");
      return false;
  }
}
