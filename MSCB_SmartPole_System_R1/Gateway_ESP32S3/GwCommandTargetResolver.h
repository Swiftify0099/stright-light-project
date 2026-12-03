/**
 * @file GwCommandTargetResolver.h
 * @brief MSCB Smart Pole Gateway - Authoritative Command Target Resolver (R3.4)
 *
 * Resolves all 10 CommandTargetKinds against live GwNodeRegistry & GwHeartbeatMonitor
 * state, including cycle-safe BFS traversal for complete Sub-Gateway subtrees.
 */

#ifndef GW_COMMAND_TARGET_RESOLVER_H
#define GW_COMMAND_TARGET_RESOLVER_H

#include "GwCommandTypes.h"
#include "GwNodeRegistry.h"
#include "GwHeartbeatMonitor.h"

class GwCommandTargetResolver {
public:
  static bool resolve(const GwCommandRequest& req, GwResolvedTargets& out);
  static uint8_t countDirectActiveChildren(uint16_t poleId);
  static uint8_t countSubtreeActiveDescendants(uint16_t rootPoleId, bool* outCycleDetected = nullptr);
  static uint8_t computeControllableMask(uint16_t poleId, uint8_t requestedMask, bool emergencyOff = false);
};

#endif // GW_COMMAND_TARGET_RESOLVER_H
