/**
 * @file GwMeshCoordinator.cpp
 * @brief MSCB Smart Pole Gateway - Root Mesh Coordinator & Multi-Hop Router
 * Implementation
 * @version 1.0.0
 */

#include "GwMeshCoordinator.h"
#include "GwHeartbeatMonitor.h"
#include "GwNetworkQueue.h"
#include "GwScheduleManager.h"
#include "GwAuditLog.h"
#include <cmath>
#include <string.h>

// Feeder ACK classification (single source of truth for the gateway).
// Shared ACK classification helpers are provided by MSCBShared/NetworkTypes.h
static inline bool isRejectedFeederAck(uint8_t s) {
  return mscbIsRejectedFeederAck(s);
}

static inline bool isTerminalFeederAck(uint8_t s) {
  return mscbIsTerminalFeederAck(s);
}

GwMeshCoordinator gwMesh;

GwMeshCoordinator::GwMeshCoordinator()
    : seqCounter(1), lastBeaconMs(0), initialBeaconSent(false),
      packetsForwarded(0), duplicatesSuppressed(0), hopExceededCount(0),
      validPacketsCount(0), invalidPacketsCount(0), hmacFailureCount(0),
      regResponseRetryCount(0), handshakeTimeoutCount(0),
      restoreNoticePending(false), restoreNoticeFormerId(0), dupCacheIdx(0),
      feederAckPending(false), pendingAckSeq(0), pendingAckPole(0),
      pendingAckFeeder(0), pendingAckStartMs(0), lastAckState(0),
      lastAckPole(0), faultAlertHead(0), faultAlertTail(0), faultAlertCount(0),
      pongHead(0), pongTail(0), pongCount(0), lastAutoPingSweepMs(0) {
  memset(dupCache, 0, sizeof(dupCache));
  memset(trackedCommands, 0, sizeof(trackedCommands));
  memset(pendingRejections, 0, sizeof(pendingRejections));
  memset(recoveryRoutes, 0, sizeof(recoveryRoutes));
  memset(pendingControls, 0, sizeof(pendingControls));
  memset(restoreNoticeMac, 0, sizeof(restoreNoticeMac));
  memset(faultAlerts, 0, sizeof(faultAlerts));
  memset(pendingPings, 0, sizeof(pendingPings));
  memset(completedPongs, 0, sizeof(completedPongs));
  memset(lastPoleAutoPingId, 0, sizeof(lastPoleAutoPingId));
  memset(lastPoleAutoPingMs, 0, sizeof(lastPoleAutoPingMs));
}

static PersistentNonceRecord gwNvsBank0;
static PersistentNonceRecord gwNvsBank1;
static uint32_t gwLastSavedCeiling = 0;
static uint32_t gwLastSavedEpoch = 0;

static void loadGatewayNonceBanks() {
#if defined(ARDUINO)
  Preferences p;
  if (p.begin("mscb_gw_nonce", true)) {
    if (p.getBytesLength("bank0") == sizeof(PersistentNonceRecord)) {
      p.getBytes("bank0", &gwNvsBank0, sizeof(gwNvsBank0));
    }
    if (p.getBytesLength("bank1") == sizeof(PersistentNonceRecord)) {
      p.getBytes("bank1", &gwNvsBank1, sizeof(gwNvsBank1));
    }
    p.end();
  }
#endif
}

static void syncGatewayNonceBanks() {
#if defined(ARDUINO)
  if (gwNvsBank0.persistentCeiling == gwLastSavedCeiling &&
      gwNvsBank0.keyEpoch == gwLastSavedEpoch &&
      gwNvsBank0.commitState == NONCE_STATE_COMMITTED &&
      gwNvsBank1.commitState == NONCE_STATE_COMMITTED) {
    return;
  }
  Preferences p;
  if (p.begin("mscb_gw_nonce", false)) {
    p.putBytes("bank0", &gwNvsBank0, sizeof(gwNvsBank0));
    p.putBytes("bank1", &gwNvsBank1, sizeof(gwNvsBank1));
    p.end();
    gwLastSavedCeiling = gwNvsBank0.persistentCeiling;
    gwLastSavedEpoch = gwNvsBank0.keyEpoch;
  }
#endif
}

bool GwMeshCoordinator::begin() {
  lastBeaconMs = millis();
  initialBeaconSent = false;
  validPacketsCount = 0;
  invalidPacketsCount = 0;
  hmacFailureCount = 0;
  regResponseRetryCount = 0;
  handshakeTimeoutCount = 0;
  restoreNoticePending = false;
  faultAlertHead = faultAlertTail = faultAlertCount = 0;
  pongHead = pongTail = pongCount = 0;
  lastAutoPingSweepMs = 0;
  memset(pendingControls, 0, sizeof(pendingControls));
  memset(recoveryRoutes, 0, sizeof(recoveryRoutes));
  memset(faultAlerts, 0, sizeof(faultAlerts));
  memset(pendingPings, 0, sizeof(pendingPings));
  memset(completedPongs, 0, sizeof(completedPongs));
  memset(lastPoleAutoPingId, 0, sizeof(lastPoleAutoPingId));
  memset(lastPoleAutoPingMs, 0, sizeof(lastPoleAutoPingMs));
#if defined(ARDUINO) && defined(ESP32)
  seqCounter = (uint16_t)((esp_random() & 0x7FFFU) | 1U);
#endif
  loadGatewayNonceBanks();
  if (!replayProtector.isTransmitterStorageReady()) {
    if (!replayProtector.initTransmitterStorage(&gwNvsBank0, &gwNvsBank1)) {
      replayProtector.reprovisionStorage(
          cmdSecurity.getActiveKeyEpoch() ? cmdSecurity.getActiveKeyEpoch() : 1,
          &gwNvsBank0, &gwNvsBank1);
    }
    syncGatewayNonceBanks();
  }
  return true;
}

static uint32_t gwMacDupHash(const uint8_t mac[6]) {
  if (!mac) return 0;
  uint32_t h = 2166136261UL;
  for (uint8_t i = 0; i < 6; i++) {
    h ^= mac[i];
    h *= 16777619UL;
  }
  return (h == 0) ? 1UL : h;
}

bool GwMeshCoordinator::isDuplicate(uint16_t src, uint16_t seq, uint32_t macHash) {
  uint32_t now = millis();
  for (uint8_t i = 0; i < GW_DUP_CACHE_SIZE; i++) {
    if (dupCache[i].srcAddress == src &&
        dupCache[i].seqNumber == seq &&
        dupCache[i].macHash == macHash) {
      if ((uint32_t)(now - dupCache[i].timestampMs) <= 10000UL) {
        return true;
      }
      dupCache[i].srcAddress = 0;
    }
  }
  return false;
}

void GwMeshCoordinator::addDuplicate(uint16_t src, uint16_t seq, uint32_t macHash) {
  dupCache[dupCacheIdx].srcAddress = src;
  dupCache[dupCacheIdx].seqNumber = seq;
  dupCache[dupCacheIdx].macHash = macHash;
  dupCache[dupCacheIdx].timestampMs = millis();
  dupCacheIdx = (dupCacheIdx + 1) % GW_DUP_CACHE_SIZE;
}

void GwMeshCoordinator::broadcastBeacon() {
  MeshWireFrame frame;
  memset(&frame, 0, sizeof(MeshWireFrame));

  frame.header.magic[0] = MSCB_PROTOCOL_MAGIC_0;
  frame.header.magic[1] = MSCB_PROTOCOL_MAGIC_1;
  frame.header.version = MSCB_PROTOCOL_VERSION;
  frame.header.type = PKT_BEACON_ANNOUNCE;
  frame.header.priority = PRIO_ROUTINE;
  frame.header.hopCount = 0;
  frame.header.maxHops = GW_MESH_MAX_HOPS;
  frame.header.seqNumber = seqCounter++;
  frame.header.srcAddress = MSCB_GATEWAY_NODE_ID;
  frame.header.dstAddress = MSCB_BROADCAST_NODE_ID;
  frame.header.nextHop = MSCB_BROADCAST_NODE_ID;
  frame.header.previousHopAddress = MSCB_GATEWAY_NODE_ID;

  PktBeaconAnnouncePayload beacon;
  beacon.senderId = MSCB_GATEWAY_NODE_ID;
  beacon.rank = 0; // Root is Rank 0
  beacon.primaryParent = 0;
  beacon.capacitySlotsFree = GW_MAX_MANAGED_POLES - gwRegistry.getActiveCount();
  beacon.beaconTimestamp = millis() / 1000;

  frame.header.payloadLen = sizeof(PktBeaconAnnouncePayload);
  memcpy(frame.payload, &beacon, sizeof(PktBeaconAnnouncePayload));
  frame.header.hopAuthToken = cmdSecurity.computeFrameHopAuthToken(frame);

  gwRadio.sendPacket(frame);
}

void GwMeshCoordinator::service() {
  uint32_t now = millis();

  // Keep LoRa radio healthy if hardware experienced transient disconnect/fault
  if (!gwRadio.isDetected()) {
    gwRadio.reinitIfUnavailable(5000UL);
  }

  // 1. Prompt Initial Beacon (~1s after startup) + Periodic Beacon Announce (every 30s)
  if (!initialBeaconSent && (uint32_t)(now - lastBeaconMs) >= 1000UL) {
    initialBeaconSent = true;
    lastBeaconMs = now;
    if (gwRadio.isDetected()) {
      broadcastBeacon();
    }
  } else if ((uint32_t)(now - lastBeaconMs) >= MSCB_BEACON_INTERVAL_MS) {
    lastBeaconMs = now;
    if (gwRadio.isDetected()) {
      broadcastBeacon();
    }
  }

  // 2. Poll Radio for incoming packets (bounded max 4 per tick so bursts never starve loop)
  for (uint8_t rx = 0; rx < 4 && gwRadio.hasPacket(); rx++) {
    MeshWireFrame frame;
    int16_t rssi = 0;
    int8_t snr = 0;
    if (gwRadio.receivePacket(frame, rssi, snr)) {
      processIncomingWireFrame(frame, rssi, snr);
    }
  }

  // 3. Timeout check for tracked feeder commands (Non-blocking)
  for (uint8_t i = 0; i < GW_MAX_TRACKED_COMMANDS; i++) {
    if (trackedCommands[i].inUse && !trackedCommands[i].completed) {
      if (now - trackedCommands[i].sentMs >= trackedCommands[i].timeoutMs) {
        trackedCommands[i].completed = true;
        trackedCommands[i].timedOut = true;
        if ((trackedCommands[i].terminalAckMask &
             trackedCommands[i].expectedMask) !=
            trackedCommands[i].expectedMask) {
          trackedCommands[i].partialFailure = true;
        }
      }
    }
  }

  // Timeout check for legacy single-command pending Feeder ACK
  if (feederAckPending && (now - pendingAckStartMs > 5000)) {
    feederAckPending = false;
  }

  // 4. Bounded retry loop for registration approval responses, rejections, revoke & detach commands
  serviceRegistrationRetries();
  serviceControlRetries();
  serviceDownPoleAutoPing();

  // 5. Service Network-Wide Command Queue
  gwNetworkQueue.service();
}

void GwMeshCoordinator::serviceRegistrationRetries() {
  uint32_t now = millis();
  uint8_t actCount = gwRegistry.getActiveCount();
  for (uint8_t i = 0; i < actCount; i++) {
    const RegisteredPole *cp = gwRegistry.getPoleByIndex(i);
    if (!cp || cp->status != POLE_STATUS_PENDING_ACK)
      continue;
    if (cp->regResponseAttempts >= GW_REG_RESP_MAX_RETRIES) {
      if (cp->regDeliveryState != 4 && cp->regDeliveryState != 5) {
        RegisteredPole *mp = gwRegistry.findPoleById(cp->poleId);
        if (mp) {
          mp->regDeliveryState = 4; // HANDSHAKE_TIMED_OUT
          handshakeTimeoutCount++;
          gwRegistry.saveRegistry();
        }
      }
      continue;
    }
    if (cp->lastRegResponseMs == 0 ||
        ((uint32_t)(now - cp->lastRegResponseMs) >= GW_REG_RESP_RETRY_INTERVAL_MS)) {
      regResponseRetryCount++;
      sendRegisterResponse(cp->mac, cp->poleId, cp->primaryParent,
                           REG_RESP_APPROVED);
    }
  }

  for (uint8_t i = 0; i < GW_MAX_PENDING_REJECTIONS; i++) {
    if (!pendingRejections[i].inUse)
      continue;
    if (pendingRejections[i].attempts >= GW_REG_RESP_MAX_RETRIES) {
      pendingRejections[i].inUse = false;
      continue;
    }
    if (pendingRejections[i].lastAttemptMs == 0 ||
        (now - pendingRejections[i].lastAttemptMs >=
         GW_REG_RESP_RETRY_INTERVAL_MS)) {
      if (pendingRejections[i].sessionToken == 0 ||
          pendingRejections[i].nonce == 0) {
        Serial.println(F("[SECURITY] ❌ Queued rejection discarded: missing "
                         "correlation metadata"));
        pendingRejections[i].inUse = false;
        continue;
      }

      PktRegisterResponsePayload resp;
      memset(&resp, 0, sizeof(resp));
      memcpy(resp.macAddress, pendingRejections[i].mac, 6);
      resp.status = pendingRejections[i].status;
      resp.networkKeyEpoch =
          cmdSecurity.getActiveKeyEpoch() ? cmdSecurity.getActiveKeyEpoch() : 1;
      resp.sessionToken = pendingRejections[i].sessionToken;
      resp.nonce = pendingRejections[i].nonce;
      if (!cmdSecurity.isKeyProvisioned() ||
          !cmdSecurity.computeRegisterResponseAuth(resp, resp.authTag)) {
        pendingRejections[i].inUse = false;
        continue;
      }

      pendingRejections[i].attempts++;
      pendingRejections[i].lastAttemptMs = now;
      if (sendRegisterResponseFrame(resp, pendingRejections[i].firstHop,
                                    MSCB_BROADCAST_NODE_ID)) {
        pendingRejections[i].inUse = false;
      }
    }
  }
}

bool GwMeshCoordinator::queueRejectionResponse(const uint8_t mac[6],
                                               uint8_t status,
                                               uint32_t sessionToken,
                                               uint32_t nonce,
                                               uint16_t firstHop) {
  if (!mac)
    return false;
  PendingRegistration *p = gwRegistry.getPendingByMac(mac);
  uint32_t effSess =
      (sessionToken != 0) ? sessionToken : (p ? p->sessionToken : 0);
  uint32_t effNonce = (nonce != 0) ? nonce : (p ? p->lastReqNonce : 0);
  uint16_t effHop = (firstHop != 0)
                        ? firstHop
                        : (p ? p->firstHopAddress : MSCB_BROADCAST_NODE_ID);
  if (effSess == 0 || effNonce == 0) {
    Serial.println(
        F("[SECURITY] ❌ Rejection response refused: no active session/nonce"));
    return false;
  }

  for (uint8_t i = 0; i < GW_MAX_PENDING_REJECTIONS; i++) {
    if (!pendingRejections[i].inUse) {
      pendingRejections[i].inUse = true;
      memcpy(pendingRejections[i].mac, mac, 6);
      pendingRejections[i].status = status;
      pendingRejections[i].sessionToken = effSess;
      pendingRejections[i].nonce = effNonce;
      pendingRejections[i].firstHop = effHop;
      pendingRejections[i].attempts = 0;
      pendingRejections[i].lastAttemptMs = 0;
      break;
    }
  }
  PktRegisterResponsePayload resp;
  memset(&resp, 0, sizeof(resp));
  memcpy(resp.macAddress, mac, 6);
  resp.status = status;
  resp.assignedPoleId = 0;
  resp.assignedParent = MSCB_GATEWAY_NODE_ID;
  resp.heartbeatIntervalSec = 30;
  resp.networkKeyEpoch =
      cmdSecurity.getActiveKeyEpoch() ? cmdSecurity.getActiveKeyEpoch() : 1;
  resp.sessionToken = effSess;
  resp.nonce = effNonce;
  if (!cmdSecurity.computeRegisterResponseAuth(resp, resp.authTag)) {
    return false;
  }
  return sendRegisterResponseFrame(resp, effHop, MSCB_BROADCAST_NODE_ID);
}

bool GwMeshCoordinator::processIncomingWireFrame(const MeshWireFrame &frame,
                                                 int16_t rssi, int8_t snr) {
  // Validate protocol magic, version & payload bounds
  if (frame.header.magic[0] != MSCB_PROTOCOL_MAGIC_0 ||
      frame.header.magic[1] != MSCB_PROTOCOL_MAGIC_1 ||
      frame.header.version != MSCB_PROTOCOL_VERSION ||
      frame.header.payloadLen > MSCB_MAX_PAYLOAD_SIZE) {
    invalidPacketsCount++;
    return false;
  }

  // Validate addresses and immediate previous hop identity
  if (frame.header.srcAddress == 0 ||
      frame.header.srcAddress == MSCB_BROADCAST_NODE_ID ||
      frame.header.srcAddress == MSCB_GATEWAY_NODE_ID ||
      frame.header.dstAddress == 0 || frame.header.nextHop == 0) {
    invalidPacketsCount++;
    return false;
  }
  if (frame.header.previousHopAddress == 0 ||
      frame.header.previousHopAddress == MSCB_BROADCAST_NODE_ID ||
      frame.header.previousHopAddress == MSCB_GATEWAY_NODE_ID) {
    invalidPacketsCount++;
    return false;
  }

  // Strict Maximum Hop Validation (1 <= maxHops <= GW_MESH_MAX_HOPS, hopCount
  // <= maxHops)
  if (frame.header.maxHops == 0 || frame.header.maxHops > GW_MESH_MAX_HOPS ||
      frame.header.hopCount > frame.header.maxHops ||
      frame.header.hopCount > GW_MESH_MAX_HOPS) {
    hopExceededCount++;
    invalidPacketsCount++;
    return false;
  }

  // Fail-closed immediate-hop and full-frame HMAC token verification
  if (!cmdSecurity.verifyFrameHopAuthToken(frame)) {
    hmacFailureCount++;
    invalidPacketsCount++;
    return false;
  }

  // Check Duplicate Suppression (disambiguate unassigned ephemeral 0xFE.. sources by MAC hash)
  uint32_t dupMacHash = 0;
  if (frame.header.srcAddress >= MSCB_EPHEMERAL_JOIN_MIN) {
    if (frame.header.type == PKT_REGISTER_REQUEST &&
        frame.header.payloadLen >= sizeof(PktRegisterRequestPayload)) {
      const PktRegisterRequestPayload *reqPtr =
          (const PktRegisterRequestPayload *)frame.payload;
      dupMacHash = gwMacDupHash(reqPtr->macAddress);
    } else if (frame.header.type == PKT_ALERT_REVOKED_REAPPEAR &&
               frame.header.payloadLen >= sizeof(PktRevokedReappearPayload)) {
      const PktRevokedReappearPayload *revPtr =
          (const PktRevokedReappearPayload *)frame.payload;
      dupMacHash = gwMacDupHash(revPtr->macAddress);
    }
  }
  if (isDuplicate(frame.header.srcAddress, frame.header.seqNumber, dupMacHash)) {
    duplicatesSuppressed++;
    return false;
  }
  addDuplicate(frame.header.srcAddress, frame.header.seqNumber, dupMacHash);
  validPacketsCount++;

  // If packet is addressed to Gateway (0x0001) or Broadcast
  if (frame.header.dstAddress == MSCB_GATEWAY_NODE_ID ||
      frame.header.dstAddress == MSCB_BROADCAST_NODE_ID) {
    switch (frame.header.type) {
    case PKT_REGISTER_REQUEST: {
      if (frame.header.payloadLen >= sizeof(PktRegisterRequestPayload)) {
        if (!cmdSecurity.isKeyProvisioned()) {
          Serial.println(F("[SECURITY] ❌ Registration request dropped: "
                           "Gateway key unprovisioned (fail-closed)"));
          return false;
        }

        PktRegisterRequestPayload req;
        memcpy(&req, frame.payload, sizeof(PktRegisterRequestPayload));

        if (!mscbIsValidMac(req.macAddress, false)) {
          Serial.println(F("[SECURITY] ❌ Registration request dropped: "
                           "Invalid MAC address"));
          return false;
        }

        // Enforce: only confirmed POLE_STATUS_ACTIVE Sub-Gateways may relay child JOIN_REQ
        bool isRelayedHop =
            (frame.header.hopCount > 0) ||
            (frame.header.previousHopAddress < MSCB_EPHEMERAL_JOIN_MIN &&
             frame.header.previousHopAddress != frame.header.srcAddress &&
             frame.header.previousHopAddress != MSCB_GATEWAY_NODE_ID);
        if (isRelayedHop &&
            gwRegistry.findActivePoleById(frame.header.previousHopAddress) == nullptr) {
          invalidPacketsCount++;
          Serial.printf("[SECURITY] ❌ Blocked PKT_REGISTER_REQUEST relayed by non-active/unregistered hop 0x%04X\n",
                        frame.header.previousHopAddress);
          return false;
        }

        uint16_t returnHop =
            (frame.header.previousHopAddress != 0 &&
             frame.header.previousHopAddress != MSCB_GATEWAY_NODE_ID)
                ? frame.header.previousHopAddress
                : frame.header.srcAddress;
        if (returnHop == 0)
          returnHop = MSCB_BROADCAST_NODE_ID;

        PktRegisterResponsePayload resp;
        uint8_t status = gwRegistry.handleJoinRequest(req, rssi, snr, resp);
        if (status == REG_RESP_REJECTED_UNAUTHORIZED) {
          hmacFailureCount++;
        }
        if (status == REG_RESP_PENDING_APPROVAL ||
            status == REG_RESP_APPROVED) {
          gwRegistry.setPendingSourceRoute(req.macAddress, req.nonce, returnHop,
                                           frame.header.srcAddress);
        }

        if (status == REG_RESP_REJECTED_UNAUTHORIZED &&
            (req.sessionToken == 0 || req.nonce == 0)) {
          // Do not waste airtime or reflect unauthenticated malformed probes
          // without valid session/nonce
          break;
        }

        // R3.2.2 P0 Fix: Send response for ALL outcomes including
        // REG_RESP_PENDING_APPROVAL! Use the same authenticated frame
        // construction as approval/retry responses.
        if (resp.sessionToken == 0 || resp.nonce == 0) {
          Serial.println(F("[SECURITY] ❌ Registration response suppressed: "
                           "missing correlation metadata"));
          break;
        }
        sendRegisterResponseFrame(resp, returnHop,
                                  resp.assignedPoleId
                                      ? resp.assignedPoleId
                                      : (frame.header.srcAddress
                                             ? frame.header.srcAddress
                                             : MSCB_BROADCAST_NODE_ID));
      }
      break;
    }

    case PKT_HEARTBEAT_PING: {
      if (frame.header.payloadLen >= sizeof(PktHeartbeatPingPayload)) {
        if (!cmdSecurity.isKeyProvisioned()) {
          Serial.println(
              F("[SECURITY] ❌ Heartbeat rejected: Gateway key unprovisioned"));
          break;
        }

        PktHeartbeatPingPayload hb;
        memcpy(&hb, frame.payload, sizeof(PktHeartbeatPingPayload));

        // Verify frame source identity agrees with heartbeat payload pole ID &
        // valid ID range
        if (!mscbIsValidAssignedPoleId(hb.poleId) ||
            frame.header.srcAddress != hb.poleId) {
          Serial.printf("[SECURITY] ❌ Spoofed heartbeat dropped (hdr "
                        "src=0x%04X vs hb.poleId=0x%04X)\n",
                        frame.header.srcAddress, hb.poleId);
          break;
        }

        // Verify cryptographic HMAC authentication on heartbeat payload
        if (!cmdSecurity.verifyHeartbeatAuth(hb)) {
          Serial.printf(
              "[SECURITY] ❌ Unauthenticated heartbeat from 0x%04X rejected!\n",
              hb.poleId);
          break;
        }

        uint16_t returnHop =
            (frame.header.previousHopAddress != 0 &&
             frame.header.previousHopAddress != MSCB_GATEWAY_NODE_ID)
                ? frame.header.previousHopAddress
                : frame.header.srcAddress;
        if (returnHop == 0)
          returnHop = hb.poleId;

        // Check if pole is actively registered and not revoked
        RegisteredPole *p = gwRegistry.findPoleById(hb.poleId);
        const PermanentRevocationRecord *revByMac =
            mscbIsValidMac(hb.macAddress, false)
                ? gwRegistry.findRevokedByMac(hb.macAddress)
                : nullptr;
        const PermanentRevocationRecord *revById =
            gwRegistry.findRevokedByPoleId(hb.poleId);
        const PermanentRevocationRecord *rev = revByMac ? revByMac : revById;
        bool isRevoked = (rev != nullptr) ||
                         (p != nullptr && gwRegistry.isMacRevoked(p->mac)) ||
                         (mscbIsValidMac(hb.macAddress, false) &&
                          gwRegistry.isMacRevoked(hb.macAddress));

        if (p == nullptr || isRevoked) {
          if (isRevoked) {
            uint8_t revMac[6] = {0};
            if (mscbIsValidMac(hb.macAddress, false)) {
              memcpy(revMac, hb.macAddress, 6);
            } else if (p != nullptr) {
              memcpy(revMac, p->mac, 6);
            } else if (rev != nullptr && strlen(rev->hwId) >= 12) {
              for (int i = 0; i < 6; i++) {
                char byteStr[3] = {rev->hwId[i * 2], rev->hwId[i * 2 + 1],
                                   '\0'};
                revMac[i] = (uint8_t)strtoul(byteStr, NULL, 16);
              }
            }
            gwRegistry.setReappearedRevokedAlert(
                revMac, rev ? rev->logicalId : (p ? p->stringId : "REVOKED"),
                hb.poleId);
            Serial.printf(
                "[SECURITY] 🚨 Heartbeat from REVOKED pole 0x%04X rejected!\n",
                hb.poleId);
          } else {
            Serial.printf(
                "[MESH] Heartbeat from unregistered pole 0x%04X rejected.\n",
                hb.poleId);
          }

          // Send Heartbeat ACK instructing pole to lock or re-register
          MeshWireFrame ackFrame;
          memset(&ackFrame, 0, sizeof(MeshWireFrame));
          ackFrame.header.magic[0] = MSCB_PROTOCOL_MAGIC_0;
          ackFrame.header.magic[1] = MSCB_PROTOCOL_MAGIC_1;
          ackFrame.header.version = MSCB_PROTOCOL_VERSION;
          ackFrame.header.type = PKT_HEARTBEAT_ACK;
          ackFrame.header.priority = PRIO_CRITICAL;
          ackFrame.header.hopCount = 0;
          ackFrame.header.maxHops = GW_MESH_MAX_HOPS;
          ackFrame.header.seqNumber = seqCounter++;
          ackFrame.header.srcAddress = MSCB_GATEWAY_NODE_ID;
          ackFrame.header.dstAddress = hb.poleId;
          ackFrame.header.nextHop = returnHop;
          ackFrame.header.previousHopAddress = MSCB_GATEWAY_NODE_ID;

          PktHeartbeatAckPayload ack;
          ack.poleId = hb.poleId;
          ack.gatewayTimeEpoch = gwSchedule.getEpoch();
          ack.configVersion = 0;
          ack.ackStatus =
              isRevoked ? HB_ACK_REVOKED_LOCKED : HB_ACK_RE_REGISTER_REQUIRED;

          ackFrame.header.payloadLen = sizeof(PktHeartbeatAckPayload);
          memcpy(ackFrame.payload, &ack, sizeof(PktHeartbeatAckPayload));
          ackFrame.header.hopAuthToken =
              cmdSecurity.computeFrameHopAuthToken(ackFrame);
          gwRadio.sendPacket(ackFrame);
          break;
        }

        // Verify bound hardware MAC & registration session token match
        // registered pole record!
        if (!mscbIsValidMac(hb.macAddress, false) ||
            memcmp(p->mac, hb.macAddress, 6) != 0) {
          Serial.printf("[SECURITY] ❌ Heartbeat MAC mismatch for pole 0x%04X "
                        "rejected!\n",
                        hb.poleId);
          break;
        }
        if (p->sessionToken != 0 && hb.sessionToken != p->sessionToken) {
          Serial.printf("[SECURITY] ❌ Heartbeat sessionToken mismatch for "
                        "pole 0x%04X rejected!\n",
                        hb.poleId);
          break;
        }

        // Replay protection for heartbeat sequence nonce
        if (p->lastHeartbeatSeq != 0 && hb.seqNonce == p->lastHeartbeatSeq) {
          duplicatesSuppressed++;
          break;
        }
        if (p->lastHeartbeatSeq != 0 && hb.seqNonce < p->lastHeartbeatSeq &&
            hb.uptimeSec >= p->lastUptimeSec) {
          duplicatesSuppressed++;
          break;
        }
        p->lastHeartbeatSeq = hb.seqNonce;
        p->lastUptimeSec = hb.uptimeSec;
        if (returnHop != 0 && returnHop != MSCB_GATEWAY_NODE_ID) {
          p->firstHopAddress = (returnHop == p->poleId && hb.primaryParent == MSCB_GATEWAY_NODE_ID)
                                   ? MSCB_GATEWAY_NODE_ID
                                   : returnHop;
        }

        // Active registered pole: Confirm handshake & update node telemetry +
        // monitor
        bool firstConfirm = (p->status == POLE_STATUS_PENDING_ACK);
        if (firstConfirm) {
          gwRegistry.confirmPoleHandshake(hb.poleId);
        }
        PoleHealthStateMonitor prevHealth = gwHeartbeat.getPoleState(hb.poleId);
        bool wasDown = (prevHealth == POLE_STATE_OFFLINE ||
                        prevHealth == POLE_STATE_UNREACHABLE_VIA_PARENT);
        uint32_t gwEpoch = gwSchedule.isTimeSynced()
                               ? gwSchedule.getEpoch()
                               : (uint32_t)(millis() / 1000UL);
        gwHeartbeat.onHeartbeatReceived(hb.poleId, gwEpoch);
        if (firstConfirm || wasDown) {
          gwSchedule.requestMeshTimeSyncSoon(800UL);
        }
        uint16_t authPar = gwRegistry.getAuthorizedParentTarget(hb.poleId);
        if (authPar != 0 && authPar != MSCB_GATEWAY_NODE_ID &&
            authPar != hb.primaryParent &&
            gwHeartbeat.isPoleConfirmedOffline(authPar)) {
          gwRegistry.clearStaleParentLockIfNeeded(hb.poleId);
        }
        gwRegistry.updateNodeTelemetry(
            hb.poleId, hb.primaryParent, hb.backupParent, hb.rank,
            hb.feederStateMask, hb.auxFeedbackMask, hb.mcbStatusMask,
            hb.busVoltageV, hb.totalCurrentA, rssi, snr, hb.auxFeedbackValid,
            hb.mcbStatusValid);

        // Send Heartbeat ACK
        MeshWireFrame ackFrame;
        memset(&ackFrame, 0, sizeof(MeshWireFrame));
        ackFrame.header.magic[0] = MSCB_PROTOCOL_MAGIC_0;
        ackFrame.header.magic[1] = MSCB_PROTOCOL_MAGIC_1;
        ackFrame.header.version = MSCB_PROTOCOL_VERSION;
        ackFrame.header.type = PKT_HEARTBEAT_ACK;
        ackFrame.header.priority = PRIO_ROUTINE;
        ackFrame.header.hopCount = 0;
        ackFrame.header.maxHops = GW_MESH_MAX_HOPS;
        ackFrame.header.seqNumber = seqCounter++;
        ackFrame.header.srcAddress = MSCB_GATEWAY_NODE_ID;
        ackFrame.header.dstAddress = hb.poleId;
        ackFrame.header.nextHop = returnHop;
        ackFrame.header.previousHopAddress = MSCB_GATEWAY_NODE_ID;

        PktHeartbeatAckPayload ack;
        ack.poleId = hb.poleId;
        ack.gatewayTimeEpoch = gwSchedule.getEpoch();
        ack.configVersion = 1;
        ack.ackStatus = HB_ACK_OK;

        ackFrame.header.payloadLen = sizeof(PktHeartbeatAckPayload);
        memcpy(ackFrame.payload, &ack, sizeof(PktHeartbeatAckPayload));
        ackFrame.header.hopAuthToken =
            cmdSecurity.computeFrameHopAuthToken(ackFrame);
        gwRadio.sendPacket(ackFrame);
      }
      break;
    }

    case PKT_ALERT_REVOKED_REAPPEAR: {
      if (frame.header.payloadLen >= sizeof(PktRevokedReappearPayload)) {
        if (!cmdSecurity.isKeyProvisioned()) {
          hmacFailureCount++;
          break;
        }
        PktRevokedReappearPayload alert;
        memcpy(&alert, frame.payload, sizeof(PktRevokedReappearPayload));
        if (!mscbIsValidMac(alert.macAddress, false))
          break;
        if (!cmdSecurity.verifyRevokedReappearAuth(alert)) {
          hmacFailureCount++;
          Serial.println(F("[SECURITY] ❌ PKT_ALERT_REVOKED_REAPPEAR rejected: HMAC/epoch/nonce invalid"));
          break;
        }

        uint16_t returnHop =
            (frame.header.previousHopAddress != 0 &&
             frame.header.previousHopAddress != MSCB_GATEWAY_NODE_ID)
                ? frame.header.previousHopAddress
                : (frame.header.srcAddress ? frame.header.srcAddress
                                           : MSCB_BROADCAST_NODE_ID);
        uint16_t srcNode = frame.header.srcAddress ? frame.header.srcAddress : MSCB_BROADCAST_NODE_ID;
        recordRecoveryRoute(alert.macAddress, srcNode, returnHop);

        const PermanentRevocationRecord *rev =
            gwRegistry.findRevokedByMac(alert.macAddress);

        // If Administrator already initiated authenticated restore, dispatch signed RESTORE_CHALLENGE!
        if (rev && rev->deliveryStatus == REVOKE_RESTORE_PENDING &&
            rev->restoreSessionToken != 0 && rev->restoreChallengeNonce != 0) {
          uint32_t nowEp = gwSchedule.getEpoch();
          if (nowEp == 0) nowEp = (uint32_t)(millis() / 1000UL);
          if (rev->restoreExpiryEpoch == 0 || nowEp <= rev->restoreExpiryEpoch) {
            if (sendRestoreChallengeToMac(alert.macAddress, srcNode, returnHop)) {
              Serial.printf("[RESTORE] 🔐 Sent signed RESTORE_CHALLENGE to MAC %02X:%02X:%02X:%02X:%02X:%02X via hop 0x%04X\n",
                            alert.macAddress[0], alert.macAddress[1], alert.macAddress[2],
                            alert.macAddress[3], alert.macAddress[4], alert.macAddress[5],
                            returnHop);
              break;
            }
          }
        }

        const char *prevId = rev ? rev->logicalId : "UNKNOWN";
        gwRegistry.setReappearedRevokedAlert(alert.macAddress, prevId,
                                             alert.previousPoleId);

        Serial.printf("[SECURITY] 🚨 PKT_ALERT_REVOKED_REAPPEAR from MAC "
                      "%02X:%02X:%02X:%02X:%02X:%02X\n",
                      alert.macAddress[0], alert.macAddress[1],
                      alert.macAddress[2], alert.macAddress[3],
                      alert.macAddress[4], alert.macAddress[5]);

        // Reply with signed PKT_REGISTER_RESPONSE telling it is REJECTED_REVOKED
        PktRegisterResponsePayload resp;
        memset(&resp, 0, sizeof(resp));
        memcpy(resp.macAddress, alert.macAddress, 6);
        resp.status = REG_RESP_REJECTED_REVOKED;
        resp.assignedPoleId = 0;
        resp.assignedParent = 0;
        resp.heartbeatIntervalSec = 0;
        resp.networkKeyEpoch = cmdSecurity.getActiveKeyEpoch()
                                   ? cmdSecurity.getActiveKeyEpoch()
                                   : 1;
        resp.sessionToken = alert.sessionToken ? alert.sessionToken : 1;
        resp.nonce = alert.seqNonce ? alert.seqNonce : 1;
        if (cmdSecurity.computeRegisterResponseAuth(resp, resp.authTag)) {
          sendRegisterResponseFrame(resp, returnHop, srcNode);
        }
      }
      break;
    }

    case PKT_CMD_RESTORE_ACK: {
      if (frame.header.payloadLen >= sizeof(PktRestoreAckPayload)) {
        if (!cmdSecurity.isKeyProvisioned()) {
          hmacFailureCount++;
          break;
        }
        PktRestoreAckPayload ack;
        memcpy(&ack, frame.payload, sizeof(PktRestoreAckPayload));
        if (!mscbIsValidMac(ack.macAddress, false) ||
            !cmdSecurity.verifyRestoreAckAuth(ack)) {
          hmacFailureCount++;
          Serial.println(F("[RESTORE] ❌ PKT_CMD_RESTORE_ACK rejected: invalid HMAC/epoch/nonce"));
          break;
        }

        uint32_t nowEp = gwSchedule.getEpoch();
        if (nowEp == 0) nowEp = (uint32_t)(millis() / 1000UL);

        GwRestoreIdentityPolicy policy = RESTORE_POLICY_ALLOCATE_NEW_ID;
        uint16_t formerId = ack.previousPoleId;
        if (!gwRegistry.completePoleRestore(ack.macAddress, ack.sessionToken,
                                            ack.challengeNonce, nowEp, policy, formerId)) {
          Serial.println(F("[RESTORE] ❌ Restore completion rejected (nonce/session/expiry mismatch)"));
          break;
        }

        uint16_t returnHop =
            (frame.header.previousHopAddress != 0 &&
             frame.header.previousHopAddress != MSCB_GATEWAY_NODE_ID)
                ? frame.header.previousHopAddress
                : (frame.header.srcAddress ? frame.header.srcAddress : MSCB_BROADCAST_NODE_ID);
        uint16_t dstNode = frame.header.srcAddress ? frame.header.srcAddress : MSCB_BROADCAST_NODE_ID;

        PktRestoreCompletePayload comp;
        if (cmdSecurity.createRestoreComplete(formerId, ack.macAddress, ack.sessionToken,
                                              ack.challengeNonce, 0, nowEp, comp)) {
          MeshWireFrame compFrame;
          memset(&compFrame, 0, sizeof(MeshWireFrame));
          compFrame.header.magic[0] = MSCB_PROTOCOL_MAGIC_0;
          compFrame.header.magic[1] = MSCB_PROTOCOL_MAGIC_1;
          compFrame.header.version = MSCB_PROTOCOL_VERSION;
          compFrame.header.type = PKT_CMD_RESTORE_COMPLETE;
          compFrame.header.priority = PRIO_CRITICAL;
          compFrame.header.hopCount = 0;
          compFrame.header.maxHops = GW_MESH_MAX_HOPS;
          compFrame.header.seqNumber = seqCounter++;
          compFrame.header.srcAddress = MSCB_GATEWAY_NODE_ID;
          compFrame.header.dstAddress = dstNode;
          compFrame.header.nextHop = returnHop;
          compFrame.header.previousHopAddress = MSCB_GATEWAY_NODE_ID;
          compFrame.header.payloadLen = sizeof(PktRestoreCompletePayload);
          memcpy(compFrame.payload, &comp, sizeof(PktRestoreCompletePayload));
          compFrame.header.hopAuthToken = cmdSecurity.computeFrameHopAuthToken(compFrame);
          gwRadio.sendPacket(compFrame);

          restoreNoticePending = true;
          memcpy(restoreNoticeMac, ack.macAddress, 6);
          restoreNoticeFormerId = formerId;
          Serial.printf("[RESTORE] 🔓 Sent signed RESTORE_COMPLETE to MAC %02X:%02X:%02X:%02X:%02X:%02X via hop 0x%04X\n",
                        ack.macAddress[0], ack.macAddress[1], ack.macAddress[2],
                        ack.macAddress[3], ack.macAddress[4], ack.macAddress[5],
                        returnHop);
        }
      }
      break;
    }

    case PKT_ALERT_CHILD_OFFLINE: {
      if (frame.header.payloadLen >= sizeof(PktChildStatusEventPayload)) {
        PktChildStatusEventPayload ev;
        memcpy(&ev, frame.payload, sizeof(PktChildStatusEventPayload));
        if (!mscbIsValidAssignedPoleId(ev.parentPoleId) ||
            !mscbIsValidAssignedPoleId(ev.childPoleId) ||
            ev.parentPoleId == ev.childPoleId ||
            ev.parentPoleId != frame.header.srcAddress || ev.eventType != 0) {
          break;
        }
        uint32_t ts =
            (ev.eventTimestamp != 0)
                ? ev.eventTimestamp
                : (gwSchedule.getEpoch() ? gwSchedule.getEpoch()
                                         : (uint32_t)(millis() / 1000));
        char reasonBuf[32];
        snprintf(reasonBuf, sizeof(reasonBuf), "CHILD_OFFLINE(r=%u,seq=%u)",
                 (unsigned)ev.reason, (unsigned)ev.eventSeqNumber);
        Serial.printf("[MESH] 🚨 Child Offline Alert: Parent 0x%04X reports "
                      "downstream Child 0x%04X OFFLINE\n",
                      ev.parentPoleId, ev.childPoleId);
        gwHeartbeat.recordChildOfflineFromParent(
            ev.childPoleId, ev.parentPoleId, ts, reasonBuf);
      }
      break;
    }

    case PKT_ALERT_CHILD_RECOVERED: {
      if (frame.header.payloadLen >= sizeof(PktChildStatusEventPayload)) {
        PktChildStatusEventPayload ev;
        memcpy(&ev, frame.payload, sizeof(PktChildStatusEventPayload));
        if (!mscbIsValidAssignedPoleId(ev.parentPoleId) ||
            !mscbIsValidAssignedPoleId(ev.childPoleId) ||
            ev.parentPoleId == ev.childPoleId ||
            ev.parentPoleId != frame.header.srcAddress || ev.eventType != 1) {
          break;
        }
        uint32_t ts =
            (ev.eventTimestamp != 0)
                ? ev.eventTimestamp
                : (gwSchedule.getEpoch() ? gwSchedule.getEpoch()
                                         : (uint32_t)(millis() / 1000));
        Serial.printf("[MESH] ✅ Child Recovered Alert: Parent 0x%04X reports "
                      "downstream Child 0x%04X RECOVERED\n",
                      ev.parentPoleId, ev.childPoleId);
        gwHeartbeat.recordChildRecoveredFromParent(ev.childPoleId,
                                                   ev.parentPoleId, ts);
      }
      break;
    }

    case PKT_CMD_REVOKE_ACK: {
      if (frame.header.payloadLen >= sizeof(PktRevokeAckPayload)) {
        PktRevokeAckPayload ack;
        memcpy(&ack, frame.payload, sizeof(PktRevokeAckPayload));
        if (!cmdSecurity.isKeyProvisioned() || !cmdSecurity.verifyRevokeAckAuth(ack)) {
          hmacFailureCount++;
          Serial.printf("[SECURITY] ❌ Unauthenticated PKT_CMD_REVOKE_ACK from 0x%04X rejected!\n",
                        ack.poleId);
          break;
        }
        Serial.printf(
            "[MESH] ✅ Pole 0x%04X confirmed authenticated revocation ACK (status=%u)\n",
            ack.poleId, ack.status);
        gwRegistry.confirmRevokeDelivery(ack.macAddress, ack.poleId);
        for (uint8_t c = 0; c < GW_MAX_PENDING_CTRL; c++) {
          if (pendingControls[c].inUse && pendingControls[c].type == PKT_CMD_REVOKE_POLE &&
              (pendingControls[c].poleId == ack.poleId || memcmp(pendingControls[c].mac, ack.macAddress, 6) == 0)) {
            pendingControls[c].inUse = false;
          }
        }
      }
      break;
    }

    case PKT_CMD_DETACH_ACK: {
      if (frame.header.payloadLen >= sizeof(PktDetachAckPayload)) {
        PktDetachAckPayload ack;
        memcpy(&ack, frame.payload, sizeof(PktDetachAckPayload));
        if (!cmdSecurity.isKeyProvisioned() || !cmdSecurity.verifyDetachAckAuth(ack)) {
          hmacFailureCount++;
          Serial.printf("[SECURITY] ❌ Unauthenticated PKT_CMD_DETACH_ACK from 0x%04X rejected!\n",
                        ack.poleId);
          break;
        }
        Serial.printf("[MESH] ✅ Pole 0x%04X confirmed temporary detach ACK\n", ack.poleId);
        gwRegistry.confirmDetachDelivery(ack.macAddress, ack.poleId);
        for (uint8_t c = 0; c < GW_MAX_PENDING_CTRL; c++) {
          if (pendingControls[c].inUse && pendingControls[c].type == PKT_CMD_DETACH_POLE &&
              (pendingControls[c].poleId == ack.poleId || memcmp(pendingControls[c].mac, ack.macAddress, 6) == 0)) {
            pendingControls[c].inUse = false;
          }
        }
      }
      break;
    }

    case PKT_CMD_SET_PARENT_ACK: {
      if (frame.header.payloadLen >= sizeof(PktSetParentAckPayload)) {
        PktSetParentAckPayload ack;
        memcpy(&ack, frame.payload, sizeof(PktSetParentAckPayload));
        if (!cmdSecurity.isKeyProvisioned() ||
            !mscbIsValidAssignedPoleId(ack.poleId) ||
            ack.poleId != frame.header.srcAddress ||
            !cmdSecurity.verifySetParentAckAuth(ack)) {
          hmacFailureCount++;
          Serial.printf("[SECURITY] ❌ Unauthenticated PKT_CMD_SET_PARENT_ACK from 0x%04X rejected!\n",
                        (unsigned)frame.header.srcAddress);
          break;
        }
        for (uint8_t c = 0; c < GW_MAX_PENDING_CTRL; c++) {
          if (pendingControls[c].inUse &&
              pendingControls[c].type == PKT_CMD_SET_PARENT &&
              pendingControls[c].poleId == ack.poleId) {
            pendingControls[c].inUse = false;
          }
        }
        if (ack.status == SET_PARENT_ACK_ACCEPTED) {
          if (gwRegistry.confirmParentReassignAck(ack.poleId, ack.appliedParentId,
                                                  ack.appliedRank, ack.backupParentId)) {
            Serial.printf("[MESH] 🌲 Pole 0x%04X confirmed SET_PARENT ACK -> parent 0x%04X (rank %u)\n",
                          (unsigned)ack.poleId, (unsigned)ack.appliedParentId, (unsigned)ack.appliedRank);
          }
        } else {
          Serial.printf("[MESH] ⚠️ Pole 0x%04X rejected SET_PARENT (status=%u)\n",
                        (unsigned)ack.poleId, (unsigned)ack.status);
        }
      }
      break;
    }

    case PKT_CMD_FEEDER_ACK: {
      if (frame.header.payloadLen >= sizeof(PktFeederAckPayload)) {
        PktFeederAckPayload ack;
        memcpy(&ack, frame.payload, sizeof(PktFeederAckPayload));

        if (mscbIsValidAssignedPoleId(ack.poleId) &&
            ack.poleId == frame.header.srcAddress &&
            ack.ackState >= FEEDER_ACK_OUTPUT_CHANGED) {
          gwRegistry.updateFeederHardwareStatus(
              ack.poleId, ack.currentRelayMask, ack.currentAuxMask,
              ack.currentMcbMask, ack.auxFeedbackValid, ack.mcbStatusValid);
        }

        if (feederAckPending && ack.sequenceNumber == pendingAckSeq &&
            ack.poleId == pendingAckPole) {
          lastAckState = ack.ackState;
          lastAckPole = ack.poleId;
          if (ack.ackState == FEEDER_ACK_COMPLETED ||
              ack.ackState == FEEDER_ACK_CONTACTOR_CLOSED ||
              ack.ackState == FEEDER_ACK_AUXILIARY_FEEDBACK_VERIFIED ||
              isRejectedFeederAck(ack.ackState) ||
              ack.ackState == FEEDER_ACK_FEEDBACK_NOT_CONNECTED) {
            feederAckPending = false;
          }
        }

        // Update non-blocking tracked command record
        for (uint8_t i = 0; i < GW_MAX_TRACKED_COMMANDS; i++) {
          if (trackedCommands[i].inUse &&
              trackedCommands[i].seqNumber == ack.sequenceNumber &&
              trackedCommands[i].poleId == ack.poleId) {

            uint8_t fBit = 0;
            if (ack.feederId >= 1 && ack.feederId <= 6) {
              fBit = (1 << (ack.feederId - 1));
            } else if (ack.feederId == 0) {
              fBit = trackedCommands[i].expectedMask;
            }

            trackedCommands[i].receivedAckMask |= fBit;
            trackedCommands[i].lastAckState = ack.ackState;
            trackedCommands[i].currentRelayMask = ack.currentRelayMask;
            trackedCommands[i].currentAuxMask = ack.currentAuxMask;
            trackedCommands[i].currentMcbMask = ack.currentMcbMask;

            // Classify response
            if (ack.ackState == FEEDER_ACK_COMPLETED ||
                ack.ackState == FEEDER_ACK_CONTACTOR_CLOSED ||
                ack.ackState == FEEDER_ACK_OUTPUT_CHANGED ||
                ack.ackState == FEEDER_ACK_RELAY_OUTPUT_ENERGIZED ||
                ack.ackState == FEEDER_ACK_AUXILIARY_FEEDBACK_VERIFIED ||
                ack.ackState == FEEDER_ACK_FEEDBACK_NOT_CONNECTED) {
              trackedCommands[i].outputConfirmedMask |= fBit;
              if (ack.ackState == FEEDER_ACK_AUXILIARY_FEEDBACK_VERIFIED ||
                  ack.ackState == FEEDER_ACK_CONTACTOR_CLOSED ||
                  ack.ackState == FEEDER_ACK_COMPLETED) {
                trackedCommands[i].auxConfirmedMask |= fBit;
              } else if (ack.ackState == FEEDER_ACK_FEEDBACK_NOT_CONNECTED) {
                trackedCommands[i].feedbackNotConnectedMask |= fBit;
              }
            }
            if (ack.ackState == FEEDER_ACK_FEEDBACK_UNAVAILABLE) {
              trackedCommands[i].feedbackUnavailableMask |= fBit;
            }
            if (ack.ackState == FEEDER_ACK_REJECTED_TIME_UNSYNCED) {
              trackedCommands[i].timeUnsyncedMask |= fBit;
            }

            if ((ack.currentMcbMask & fBit) != 0 ||
                ack.ackState == FEEDER_ACK_MCB_TRIPPED) {
              trackedCommands[i].mcbFaultMask |= fBit;
            }
            if (isRejectedFeederAck(ack.ackState)) {
              trackedCommands[i].rejectedMask |= fBit;
            }

            // Terminal state check for this feeder
            if (isTerminalFeederAck(ack.ackState)) {
              trackedCommands[i].terminalAckMask |= fBit;
              if ((trackedCommands[i].action == MSCB_FEEDER_ACT_DEACTIVATE ||
                   trackedCommands[i].action == MSCB_FEEDER_ACT_REMOVE ||
                   trackedCommands[i].action == MSCB_FEEDER_ACT_ACTIVATE) &&
                  ack.feederId >= 1 && ack.feederId <= MSCB_FEEDERS_PER_POLE) {
                gwRegistry.confirmFeederStatusAck(
                    ack.poleId, ack.feederId,
                    !isRejectedFeederAck(ack.ackState));
              }
            }

            // Mark completed ONLY when ALL expected feeders have a terminal ACK
            if ((trackedCommands[i].terminalAckMask &
                 trackedCommands[i].expectedMask) ==
                trackedCommands[i].expectedMask) {
              trackedCommands[i].completed = true;
              // ON/TOGGLE needs physical contactor/aux proof; OFF/DEACTIVATE/REMOVE/ACTIVATE stay de-energized.
              bool expectsAux = (trackedCommands[i].action == MSCB_FEEDER_ACT_ON ||
                                 trackedCommands[i].action == MSCB_FEEDER_ACT_TOGGLE);
              if (trackedCommands[i].rejectedMask != 0 ||
                  (trackedCommands[i].outputConfirmedMask &
                   trackedCommands[i].expectedMask) !=
                      trackedCommands[i].expectedMask ||
                  (expectsAux &&
                   (trackedCommands[i].auxConfirmedMask &
                    trackedCommands[i].expectedMask) !=
                       trackedCommands[i].expectedMask)) {
                trackedCommands[i].partialFailure = true;
              }
            }
            break;
          }
        }

        // Forward to network queue if active batch
        gwNetworkQueue.onFeederAck(ack);

        // Also update registry relay mask & freshest uplink first hop
        RegisteredPole *p = gwRegistry.findPoleById(ack.poleId);
        if (p) {
          p->feederStateMask = ack.currentRelayMask;
          p->auxFeedbackMask = ack.currentAuxMask;
          p->mcbStatusMask = ack.currentMcbMask;
          p->auxFeedbackValid = ack.auxFeedbackValid;
          p->mcbStatusValid = ack.mcbStatusValid;
          if (frame.header.previousHopAddress != 0 &&
              frame.header.previousHopAddress != MSCB_GATEWAY_NODE_ID) {
            if (frame.header.previousHopAddress == p->poleId &&
                p->primaryParent == MSCB_GATEWAY_NODE_ID) {
              p->firstHopAddress = MSCB_GATEWAY_NODE_ID;
            } else if (frame.header.previousHopAddress == p->poleId ||
                       gwRegistry.findActivePoleById(frame.header.previousHopAddress) != nullptr) {
              p->firstHopAddress = frame.header.previousHopAddress;
            }
          }
        }
      }
      break;
    }

    case PKT_TELEMETRY_POLE_SUMMARY:
    case PKT_TELEMETRY_FEEDER_DETAIL: {
      RegisteredPole *p = gwRegistry.findPoleById(frame.header.srcAddress);
      if (p) {
        p->lastSeenTimestamp = millis() / 1000;
        p->lastRssi = rssi;
        p->lastSnr = snr;
        if (frame.header.type == PKT_TELEMETRY_POLE_SUMMARY &&
            frame.header.payloadLen >= sizeof(PktPoleTelemetrySummaryPayload)) {
          PktPoleTelemetrySummaryPayload tel;
          memcpy(&tel, frame.payload, sizeof(PktPoleTelemetrySummaryPayload));
          if (mscbIsValidAssignedPoleId(tel.poleId) &&
              tel.poleId == frame.header.srcAddress) {
            float repV = NAN;
            if ((tel.voltageValidMask & 0x01) != 0 && !std::isnan(tel.busVoltageR) && tel.busVoltageR >= 0.0f) {
              repV = tel.busVoltageR;
            } else if ((tel.voltageValidMask & 0x02) != 0 && !std::isnan(tel.busVoltageY) && tel.busVoltageY >= 0.0f) {
              repV = tel.busVoltageY;
            } else if ((tel.voltageValidMask & 0x04) != 0 && !std::isnan(tel.busVoltageB) && tel.busVoltageB >= 0.0f) {
              repV = tel.busVoltageB;
            }
            gwRegistry.updateNodeTelemetry(
                p->poleId, 0, 0, p->rank,
                tel.feederStateMask, tel.auxFeedbackMask, tel.mcbStatusMask,
                repV, tel.totalCurrentA, rssi, snr,
                tel.auxFeedbackValid, tel.mcbStatusValid);
            gwRegistry.updateExtendedMetrology(
                p->poleId, tel.busVoltageR, tel.busVoltageY, tel.busVoltageB,
                tel.frequencyHz, tel.feederCurrentA,
                tel.voltageValidMask, tel.feederCurrentValidMask);
          }
        }
      }
      break;
    }

    case PKT_ALERT_OVERCURRENT:
    case PKT_ALERT_VOLTAGE_FAULT: {
      RegisteredPole *p = gwRegistry.findPoleById(frame.header.srcAddress);
      if (p) {
        p->lastSeenTimestamp = millis() / 1000;
        p->lastRssi = rssi;
        p->lastSnr = snr;
      }
      GwElectricalFaultAlert ev;
      memset(&ev, 0, sizeof(ev));
      ev.inUse = true;
      ev.poleId = frame.header.srcAddress;
      ev.packetType = frame.header.type;
      ev.rssi = rssi;
      ev.snr = snr;
      bool validPayload = false;
      if (frame.header.payloadLen >= sizeof(PktElectricalAlertPayload)) {
        PktElectricalAlertPayload ap;
        memcpy(&ap, frame.payload, sizeof(PktElectricalAlertPayload));
        if (mscbIsValidAssignedPoleId(ap.poleId) && ap.poleId == frame.header.srcAddress) {
          ev.alertCode = ap.alertCode;
          ev.feederMask = ap.feederMask;
          ev.busVoltageV = ap.busVoltageV;
          ev.totalCurrentA = ap.peakCurrentA;
          ev.timestamp = ap.timestampSec;
          validPayload = true;
        }
      }
      if (!validPayload) {
        bool hasCachedV = (p && p->voltageValid == MEAS_VALID &&
                           !std::isnan(p->lastBusVoltage) && p->lastBusVoltage >= 0.0f);
        bool hasCachedI = (p && p->currentValid == MEAS_VALID &&
                           !std::isnan(p->lastCurrent) && p->lastCurrent >= 0.0f);
        ev.feederMask = p ? p->mcbStatusMask : 0;
        ev.busVoltageV = hasCachedV ? p->lastBusVoltage : NAN;
        ev.totalCurrentA = hasCachedI ? p->lastCurrent : NAN;
        if (frame.header.type == PKT_ALERT_OVERCURRENT) {
          ev.alertCode = ELEC_ALERT_OVERCURRENT;
        } else if (hasCachedV) {
          if (p->lastBusVoltage < 20.0f) {
            ev.alertCode = ELEC_ALERT_BUS_VOLTAGE_LOSS;
          } else if (p->lastBusVoltage < 80.0f) {
            ev.alertCode = ELEC_ALERT_UNDERVOLTAGE;
          } else if (p->lastBusVoltage > 290.0f) {
            ev.alertCode = ELEC_ALERT_OVERVOLTAGE;
          } else {
            ev.alertCode = 0; // Unspecified voltage fault (never fabricate overvoltage)
          }
        } else {
          ev.alertCode = 0; // Unspecified voltage fault (no valid voltage cached)
        }
      }
      if (p) {
        if (validPayload) {
          gwRegistry.recordElectricalFault(p->poleId, ev.alertCode, ev.feederMask,
                                           ev.busVoltageV, ev.totalCurrentA, ev.timestamp);
        }
        pushElectricalFaultAlert(ev);
        gwAuditLog.recordf(GW_AUD_ERROR, GW_CAT_FAULT, p->poleId, "ELEC_FLT",
                           "code=%u m=0x%02X V=%.1f I=%.2f",
                           (unsigned)ev.alertCode, (unsigned)ev.feederMask,
                           ev.busVoltageV, ev.totalCurrentA);
      }
      Serial.printf("[ALERT] Electrical fault pkt=0x%02X code=%u pole=0x%04X V=%.1f I=%.2f (len=%u)\n",
                    frame.header.type, (unsigned)ev.alertCode, frame.header.srcAddress,
                    ev.busVoltageV, ev.totalCurrentA, (unsigned)frame.header.payloadLen);
      break;
    }

    case PKT_DIAG_PING: {
      uint8_t pongPayload[3];
      pongPayload[0] = (uint8_t)(rssi & 0xFF);
      pongPayload[1] = (uint8_t)((rssi >> 8) & 0xFF);
      pongPayload[2] = (uint8_t)snr;
      sendDownlinkPacket(frame.header.srcAddress, PKT_DIAG_PONG,
                         pongPayload, sizeof(pongPayload), PRIO_COMMAND);
      break;
    }

    case PKT_DIAG_PONG: {
      int16_t poleRxRssi = 0;
      int8_t poleRxSnr = 0;
      if (frame.header.payloadLen >= 2) {
        poleRxRssi = (int16_t)((uint16_t)frame.payload[0] | ((uint16_t)frame.payload[1] << 8));
      }
      if (frame.header.payloadLen >= 3) {
        poleRxSnr = (int8_t)frame.payload[2];
      }
      RegisteredPole *p = gwRegistry.findPoleById(frame.header.srcAddress);
      if (p) {
        p->lastSeenTimestamp = millis() / 1000;
        p->lastRssi = rssi;
        p->lastSnr = snr;
        uint32_t gwEpoch = gwSchedule.isTimeSynced()
                               ? gwSchedule.getEpoch()
                               : (uint32_t)(millis() / 1000UL);
        PoleHealthStateMonitor prevHealth = gwHeartbeat.getPoleState(p->poleId);
        gwHeartbeat.onHeartbeatReceived(p->poleId, gwEpoch);
        if (prevHealth == POLE_STATE_OFFLINE ||
            prevHealth == POLE_STATE_UNREACHABLE_VIA_PARENT) {
          gwSchedule.requestMeshTimeSyncSoon(800UL);
        }
      }
      uint32_t nowMs = millis();
      int matchedIdx = -1;
      for (uint8_t pi = 0; pi < GW_MAX_PENDING_PINGS; pi++) {
        if (pendingPings[pi].inUse && pendingPings[pi].poleId == frame.header.srcAddress) {
          matchedIdx = (int)pi;
          break;
        }
      }
      GwDiagPongNotice notice;
      memset(&notice, 0, sizeof(notice));
      notice.inUse = true;
      notice.poleId = frame.header.srcAddress;
      notice.poleRxRssi = poleRxRssi;
      notice.poleRxSnr = poleRxSnr;
      notice.gwRxRssi = rssi;
      notice.gwRxSnr = snr;
      if (matchedIdx >= 0) {
        notice.adminChatId = pendingPings[matchedIdx].adminChatId;
        notice.rttMs = (uint32_t)(nowMs - pendingPings[matchedIdx].sentMs);
        notice.isAuto = pendingPings[matchedIdx].isAuto;
        pendingPings[matchedIdx].inUse = false;
      } else {
        notice.isAuto = true;
      }
      if (!notice.isAuto) {
        pushCompletedPong(notice);
      }
      Serial.printf("[DIAG] PONG from Pole 0x%04X (GW RX RSSI=%d SNR=%d, Pole RX RSSI=%d SNR=%d)\n",
                    frame.header.srcAddress, (int)rssi, (int)snr,
                    (int)poleRxRssi, (int)poleRxSnr);
      break;
    }

    case PKT_CMD_TIME_SYNC_ACK: {
      if (frame.header.payloadLen >= sizeof(PktTimeSyncAckPayload)) {
        if (!cmdSecurity.isKeyProvisioned()) {
          hmacFailureCount++;
          return false;
        }
        PktTimeSyncAckPayload tsAck;
        memcpy(&tsAck, frame.payload, sizeof(PktTimeSyncAckPayload));
        if (!mscbIsValidAssignedPoleId(tsAck.poleId) ||
            tsAck.poleId != frame.header.srcAddress) {
          invalidPacketsCount++;
          return false;
        }
        if (!cmdSecurity.verifyTimeSyncAckAuth(tsAck)) {
          hmacFailureCount++;
          Serial.printf("[SECURITY] ❌ TIME_SYNC_ACK HMAC failed from Pole 0x%04X\n",
                        tsAck.poleId);
          return false;
        }
        RegisteredPole *p = gwRegistry.findPoleById(tsAck.poleId);
        if (p) {
          p->lastSeenTimestamp = millis() / 1000;
          p->lastRssi = rssi;
          p->lastSnr = snr;
        }
        gwSchedule.onTimeSyncAck(tsAck);
        Serial.printf("[TIME] ✅ TIME_SYNC_ACK from Pole 0x%04X seq=%lu ep=%lu status=%u\n",
                      tsAck.poleId, (unsigned long)tsAck.sequenceNumber,
                      (unsigned long)tsAck.syncedEpochSec, (unsigned)tsAck.status);
      }
      break;
    }

    default:
      break;
    }
    return true;
  }

  // Downlink packet meant for another node (multi-hop mesh forwarding)
  if ((uint8_t)(frame.header.hopCount + 1U) <= frame.header.maxHops &&
      (uint8_t)(frame.header.hopCount + 1U) <= GW_MESH_MAX_HOPS) {
    MeshWireFrame forwardFrame = frame;
    forwardFrame.header.hopCount++;

    // Look up true first hop towards destination across 1..N hops
    RegisteredPole *destPole =
        (frame.header.type == PKT_CMD_REVOKE_POLE ||
         frame.header.type == PKT_CMD_DETACH_POLE)
            ? gwRegistry.findPoleByIdIncludingRevoked(frame.header.dstAddress)
            : gwRegistry.findPoleById(frame.header.dstAddress);
    if (destPole) {
      forwardFrame.header.nextHop =
          resolveDownlinkFirstHop(frame.header.dstAddress, destPole);
    } else {
      return false;
    }
    forwardFrame.header.previousHopAddress = MSCB_GATEWAY_NODE_ID;
    forwardFrame.header.hopAuthToken =
        cmdSecurity.computeFrameHopAuthToken(forwardFrame);

    gwRadio.sendPacket(forwardFrame);
    packetsForwarded++;
    return true;
  }

  return false;
}

uint16_t GwMeshCoordinator::resolveDownlinkFirstHop(
    uint16_t targetPoleId, const RegisteredPole *targetPole) const {
  if (!targetPole) {
    return targetPoleId;
  }
  const RegisteredPole *curr = targetPole;
  uint16_t visited[GW_MESH_MAX_HOPS + 4];
  uint8_t vCnt = 0;
  for (uint8_t depth = 0; depth < GW_MESH_MAX_HOPS + 2; depth++) {
    uint16_t par = curr->primaryParent;
    if (par == 0 || par == MSCB_GATEWAY_NODE_ID) {
      return curr->poleId;
    }
    if (par != MSCB_GATEWAY_NODE_ID &&
        gwHeartbeat.isPoleConfirmedOffline(par) &&
        curr->backupParent != 0 &&
        curr->backupParent != curr->poleId &&
        curr->backupParent != par &&
        !gwHeartbeat.isPoleConfirmedOffline(curr->backupParent)) {
      par = curr->backupParent;
      if (par == MSCB_GATEWAY_NODE_ID) {
        return curr->poleId;
      }
    }
    bool cycle = false;
    for (uint8_t v = 0; v < vCnt; v++) {
      if (visited[v] == curr->poleId) {
        cycle = true;
        break;
      }
    }
    if (cycle) break;
    if (vCnt < sizeof(visited) / sizeof(visited[0])) {
      visited[vCnt++] = curr->poleId;
    }
    const RegisteredPole *parPole =
        const_cast<GwNodeRegistry &>(gwRegistry).findPoleByIdIncludingRevoked(par);
    if (!parPole || parPole->poleId == curr->poleId) {
      break;
    }
    curr = parPole;
  }
  if (targetPole->firstHopAddress != 0 &&
      targetPole->firstHopAddress != MSCB_GATEWAY_NODE_ID &&
      targetPole->firstHopAddress < MSCB_EPHEMERAL_JOIN_MIN) {
    return targetPole->firstHopAddress;
  }
  if (targetPole->primaryParent != 0 &&
      targetPole->primaryParent != MSCB_GATEWAY_NODE_ID) {
    return targetPole->primaryParent;
  }
  return targetPoleId;
}

void GwMeshCoordinator::recordRecoveryRoute(const uint8_t mac[6], uint16_t srcNodeId, uint16_t returnHop) {
  if (!mac) return;
  uint32_t now = millis();
  int slot = -1;
  for (uint8_t i = 0; i < GW_MAX_RECOVERY_ROUTES; i++) {
    if (recoveryRoutes[i].inUse && memcmp(recoveryRoutes[i].mac, mac, 6) == 0) {
      slot = (int)i;
      break;
    }
  }
  if (slot < 0) {
    for (uint8_t i = 0; i < GW_MAX_RECOVERY_ROUTES; i++) {
      if (!recoveryRoutes[i].inUse) {
        slot = (int)i;
        break;
      }
    }
  }
  if (slot < 0) {
    slot = 0;
    for (uint8_t i = 1; i < GW_MAX_RECOVERY_ROUTES; i++) {
      if (recoveryRoutes[i].lastSeenMs < recoveryRoutes[slot].lastSeenMs) slot = (int)i;
    }
  }
  recoveryRoutes[slot].inUse = true;
  memcpy(recoveryRoutes[slot].mac, mac, 6);
  recoveryRoutes[slot].srcNodeId = srcNodeId;
  recoveryRoutes[slot].returnHop = returnHop;
  recoveryRoutes[slot].lastSeenMs = now;
}

bool GwMeshCoordinator::lookupRecoveryRoute(const uint8_t mac[6], uint16_t &outDstNode, uint16_t &outReturnHop) const {
  if (!mac) return false;
  uint32_t now = millis();
  for (uint8_t i = 0; i < GW_MAX_RECOVERY_ROUTES; i++) {
    if (recoveryRoutes[i].inUse && memcmp(recoveryRoutes[i].mac, mac, 6) == 0 &&
        (uint32_t)(now - recoveryRoutes[i].lastSeenMs) <= 1800000UL) {
      outDstNode = recoveryRoutes[i].srcNodeId;
      outReturnHop = recoveryRoutes[i].returnHop;
      return true;
    }
  }
  return false;
}

bool GwMeshCoordinator::pollRestoreCompletedNotice(uint8_t outMac[6], uint16_t &outFormerPoleId) {
  if (!restoreNoticePending) return false;
  if (outMac) memcpy(outMac, restoreNoticeMac, 6);
  outFormerPoleId = restoreNoticeFormerId;
  restoreNoticePending = false;
  return true;
}

uint16_t GwMeshCoordinator::resolveCurrentDownlinkHop(uint16_t poleId) const {
  RegisteredPole *p = const_cast<GwNodeRegistry &>(gwRegistry).findPoleById(poleId);
  return resolveDownlinkFirstHop(poleId, p);
}

bool GwMeshCoordinator::sendSetParentCommand(uint16_t poleId, uint16_t newParentId,
                                             uint16_t initialNextHopOverride,
                                             uint8_t lockHoldSec) {
  if (!cmdSecurity.isKeyProvisioned() || !mscbIsValidAssignedPoleId(poleId) ||
      newParentId == 0 || newParentId == poleId) {
    return false;
  }
  RegisteredPole *targetPole = gwRegistry.findPoleById(poleId);
  if (!targetPole) return false;

  uint8_t expectedRank = 1;
  if (newParentId != MSCB_GATEWAY_NODE_ID) {
    const RegisteredPole *par = gwRegistry.findActivePoleById(newParentId);
    if (!par || par->rank == 0 || par->rank >= GW_MESH_MAX_HOPS) {
      return false;
    }
    expectedRank = (uint8_t)(par->rank + 1U);
  }
  if (expectedRank == 0 || expectedRank > GW_MESH_MAX_HOPS) return false;

  uint16_t bkpParent = targetPole->backupParent;
  if (bkpParent == newParentId || bkpParent == poleId || bkpParent >= MSCB_EPHEMERAL_JOIN_MIN) {
    bkpParent = 0;
  }

  uint32_t currentUtc = gwSchedule.getEpoch();
  uint32_t expiryUtc = (currentUtc >= 1700000000UL) ? (currentUtc + 60) : 0;

  PktSetParentCmdPayload cmd;
  if (!cmdSecurity.createSetParentCommand(poleId, newParentId, bkpParent,
                                          expectedRank, lockHoldSec, expiryUtc, cmd)) {
    return false;
  }

  // Queue bounded retry tracker until pole confirms PKT_CMD_SET_PARENT_ACK
  int slot = -1;
  for (uint8_t i = 0; i < GW_MAX_PENDING_CTRL; i++) {
    if (pendingControls[i].inUse &&
        pendingControls[i].type == PKT_CMD_SET_PARENT &&
        pendingControls[i].poleId == poleId) {
      slot = (int)i;
      break;
    }
    if (!pendingControls[i].inUse && slot < 0) slot = (int)i;
  }
  if (slot >= 0) {
    pendingControls[slot].inUse = true;
    pendingControls[slot].type = PKT_CMD_SET_PARENT;
    pendingControls[slot].poleId = poleId;
    memcpy(pendingControls[slot].mac, targetPole->mac, 6);
    pendingControls[slot].nextHop = newParentId;
    pendingControls[slot].txId = ((uint32_t)expectedRank << 8) | (uint32_t)lockHoldSec;
    memset(pendingControls[slot].reason, 0, sizeof(pendingControls[slot].reason));
    pendingControls[slot].attempts = 1;
    pendingControls[slot].lastAttemptMs = millis();
  }

  MeshWireFrame frame;
  memset(&frame, 0, sizeof(MeshWireFrame));
  frame.header.magic[0] = MSCB_PROTOCOL_MAGIC_0;
  frame.header.magic[1] = MSCB_PROTOCOL_MAGIC_1;
  frame.header.version = MSCB_PROTOCOL_VERSION;
  frame.header.type = PKT_CMD_SET_PARENT;
  frame.header.priority = PRIO_CRITICAL;
  frame.header.hopCount = 0;
  frame.header.maxHops = GW_MESH_MAX_HOPS;
  frame.header.seqNumber = seqCounter++;
  frame.header.srcAddress = MSCB_GATEWAY_NODE_ID;
  frame.header.dstAddress = poleId;
  uint16_t resolvedHop =
      (initialNextHopOverride != 0 && initialNextHopOverride != MSCB_GATEWAY_NODE_ID &&
       initialNextHopOverride < MSCB_EPHEMERAL_JOIN_MIN)
          ? initialNextHopOverride
          : resolveDownlinkFirstHop(poleId, targetPole);
  frame.header.nextHop = resolvedHop ? resolvedHop : poleId;
  frame.header.previousHopAddress = MSCB_GATEWAY_NODE_ID;
  frame.header.payloadLen = sizeof(PktSetParentCmdPayload);
  memcpy(frame.payload, &cmd, sizeof(PktSetParentCmdPayload));
  frame.header.hopAuthToken = cmdSecurity.computeFrameHopAuthToken(frame);
  return gwRadio.sendPacket(frame);
}

bool GwMeshCoordinator::sendDownlinkPacket(uint16_t targetPoleId,
                                           uint8_t packetType,
                                           const uint8_t *payload,
                                           uint16_t payloadLen,
                                           uint8_t priority) {
  if (payloadLen > MSCB_MAX_PAYLOAD_SIZE)
    return false;

  MeshWireFrame frame;
  memset(&frame, 0, sizeof(MeshWireFrame));

  frame.header.magic[0] = MSCB_PROTOCOL_MAGIC_0;
  frame.header.magic[1] = MSCB_PROTOCOL_MAGIC_1;
  frame.header.version = MSCB_PROTOCOL_VERSION;
  frame.header.type = packetType;
  frame.header.priority = priority;
  frame.header.hopCount = 0;
  frame.header.maxHops = GW_MESH_MAX_HOPS;
  frame.header.seqNumber = seqCounter++;
  frame.header.srcAddress = MSCB_GATEWAY_NODE_ID;
  frame.header.dstAddress = targetPoleId;

  // Determine true first RF hop towards targetPoleId (supports 1..6 hops)
  RegisteredPole *targetPole =
      (packetType == PKT_CMD_REVOKE_POLE || packetType == PKT_CMD_DETACH_POLE)
          ? gwRegistry.findPoleByIdIncludingRevoked(targetPoleId)
          : gwRegistry.findPoleById(targetPoleId);
  frame.header.nextHop = resolveDownlinkFirstHop(targetPoleId, targetPole);

  frame.header.previousHopAddress = MSCB_GATEWAY_NODE_ID;
  frame.header.payloadLen = payloadLen;
  if (payload && payloadLen > 0) {
    memcpy(frame.payload, payload, payloadLen);
  }
  frame.header.hopAuthToken = cmdSecurity.computeFrameHopAuthToken(frame);

  return gwRadio.sendPacket(frame);
}

bool GwMeshCoordinator::sendFeederCommand(uint16_t poleId, uint8_t feederId,
                                          uint8_t action, uint8_t groupMask,
                                          uint32_t &outSeqNumber,
                                          int64_t adminChatId) {
  uint32_t currentUtc = gwSchedule.getEpoch();
  // If we have real NTP time, set a 60-second absolute expiry.
  // If unsynced (currentUtc == 0 or small millis-based value), send 0 = "no expiry" so the pole's
  // CommandSecurity skips the wall-clock expiry check and relies on HMAC + replay window instead.
  uint32_t expiryEpoch = (currentUtc >= 1700000000UL)
                             ? (currentUtc + 60)   // NTP synced: strict 60s expiry
                             : 0;                  // Unsynced: no wall-clock expiry (HMAC enforces auth)

  AuthenticatedCommandEnvelope env;
  bool ok = cmdSecurity.createCommand(MSCB_GATEWAY_NODE_ID, poleId, feederId,
                                      PKT_CMD_FEEDER_SWITCH, action,
                                      expiryEpoch, env);
  if (!ok) {
    return false;
  }

  PktFeederCmdPayload cmd;
  cmd.targetPoleId = poleId;
  cmd.feederId = feederId;
  cmd.commandAction = action;
  cmd.groupMask = groupMask;
  cmd.sequenceNumber = env.sequenceNumber;
  cmd.expiryEpochSec = expiryEpoch;
  memcpy(cmd.hmacTag, env.hmacTag, sizeof(cmd.hmacTag));

  outSeqNumber = env.sequenceNumber;
  feederAckPending = true;
  pendingAckSeq = env.sequenceNumber;
  pendingAckPole = poleId;
  pendingAckFeeder = feederId;
  pendingAckStartMs = millis();
  lastAckState = FEEDER_ACK_SENT;

  uint8_t expMask = 0;
  if (feederId >= 1 && feederId <= 6) {
    expMask = (1 << (feederId - 1));
  } else if (feederId == 0x00) {
    expMask = 0x3F;
  } else {
    expMask = groupMask & 0x3F;
  }
  if (expMask == 0)
    expMask = 0x3F;

  // Enqueue in non-blocking tracked commands
  int8_t slotIdx = -1;
  for (uint8_t i = 0; i < GW_MAX_TRACKED_COMMANDS; i++) {
    if (!trackedCommands[i].inUse) {
      slotIdx = i;
      trackedCommands[i].inUse = true;
      trackedCommands[i].seqNumber = env.sequenceNumber;
      trackedCommands[i].poleId = poleId;
      trackedCommands[i].feederId = feederId;
      trackedCommands[i].action = action;
      trackedCommands[i].groupMask = groupMask;
      trackedCommands[i].expectedMask = expMask;
      trackedCommands[i].receivedAckMask = 0;
      trackedCommands[i].terminalAckMask = 0;
      trackedCommands[i].outputConfirmedMask = 0;
      trackedCommands[i].auxConfirmedMask = 0;
      trackedCommands[i].mcbFaultMask = 0;
      trackedCommands[i].rejectedMask = 0;
      trackedCommands[i].feedbackNotConnectedMask = 0;
      trackedCommands[i].feedbackUnavailableMask = 0;
      trackedCommands[i].timeUnsyncedMask = 0;
      trackedCommands[i].adminChatId = adminChatId;
      trackedCommands[i].sentMs = millis();
      uint8_t expCount = 0;
      for (uint8_t b = 0; b < 6; b++) {
        if (expMask & (1U << b)) expCount++;
      }
      if (expCount == 0) expCount = 1;
      const RegisteredPole *tp = gwRegistry.findPoleById(poleId);
      uint32_t hopFactor = (tp && tp->rank > 1 && tp->rank <= GW_MESH_MAX_HOPS)
                               ? (uint32_t)tp->rank
                               : 1UL;
      uint32_t baseTimeoutMs =
          (expCount > 1 || feederId == 0x00 || feederId == 0xF0)
              ? (6000UL + (uint32_t)expCount * 2500UL)
              : 5000UL;
      uint32_t scaledTimeoutMs = baseTimeoutMs * hopFactor;
      if (scaledTimeoutMs > 45000UL) scaledTimeoutMs = 45000UL;
      trackedCommands[i].timeoutMs = scaledTimeoutMs;
      trackedCommands[i].lastAckState = FEEDER_ACK_SENT;
      trackedCommands[i].currentRelayMask = 0;
      trackedCommands[i].currentAuxMask = 0;
      trackedCommands[i].currentMcbMask = 0;
      trackedCommands[i].completed = false;
      trackedCommands[i].partialFailure = false;
      trackedCommands[i].timedOut = false;
      trackedCommands[i].notified = false;
      break;
    }
  }

  if (slotIdx < 0) {
    // Never transmit a command that cannot be tracked: that would make the
    // caller report a success that no ACK can ever confirm.
    Serial.println(F("[MESH] ⛔ Feeder command refused: ACK tracker full (16 bounded slots)."));
    feederAckPending = false;
    return false;
  }

  bool sendOk =
      sendDownlinkPacket(poleId, PKT_CMD_FEEDER_SWITCH, (const uint8_t *)&cmd,
                         sizeof(PktFeederCmdPayload), PRIO_COMMAND);
  if (!sendOk) {
    if (slotIdx >= 0) {
      trackedCommands[slotIdx].inUse = false;
    }
    feederAckPending = false;
    return false;
  }
  return true;
}

bool GwMeshCoordinator::sendRegisterResponseFrame(
    const PktRegisterResponsePayload &resp, uint16_t nextHop,
    uint16_t dstAddress) {
  MeshWireFrame respFrame;
  memset(&respFrame, 0, sizeof(MeshWireFrame));
  respFrame.header.magic[0] = MSCB_PROTOCOL_MAGIC_0;
  respFrame.header.magic[1] = MSCB_PROTOCOL_MAGIC_1;
  respFrame.header.version = MSCB_PROTOCOL_VERSION;
  respFrame.header.type = PKT_REGISTER_RESPONSE;
  respFrame.header.priority = PRIO_COMMAND;
  respFrame.header.hopCount = 0;
  respFrame.header.maxHops = GW_MESH_MAX_HOPS;
  respFrame.header.seqNumber = seqCounter++;
  respFrame.header.srcAddress = MSCB_GATEWAY_NODE_ID;
  respFrame.header.dstAddress = dstAddress;
  respFrame.header.nextHop = nextHop ? nextHop : MSCB_BROADCAST_NODE_ID;
  respFrame.header.previousHopAddress = MSCB_GATEWAY_NODE_ID;
  respFrame.header.payloadLen = sizeof(PktRegisterResponsePayload);
  memcpy(respFrame.payload, &resp, sizeof(PktRegisterResponsePayload));
  respFrame.header.hopAuthToken =
      cmdSecurity.computeFrameHopAuthToken(respFrame);
  return gwRadio.sendPacket(respFrame);
}

bool GwMeshCoordinator::sendRegisterResponse(const uint8_t mac[6],
                                             uint16_t assignedPoleId,
                                             uint16_t assignedParent,
                                             uint8_t status) {
  if (!mac || !mscbIsValidMac(mac, false))
    return false;
  if (!cmdSecurity.isKeyProvisioned())
    return false;

  // Snapshot ALL registration/session metadata BEFORE building response frame
  uint32_t sessTok = 0;
  uint32_t reqNonce = 0;
  uint16_t firstHop = 0;
  uint16_t fallbackParent = MSCB_GATEWAY_NODE_ID;

  PendingRegistration *p = gwRegistry.getPendingByMac(mac);
  if (p) {
    sessTok = p->sessionToken;
    reqNonce = p->lastReqNonce;
    firstHop = p->firstHopAddress;
    if (p->requestedParent != 0 &&
        p->requestedParent < MSCB_EPHEMERAL_JOIN_MIN) {
      fallbackParent = p->requestedParent;
    }
  } else {
    RegisteredPole *regP = gwRegistry.findPoleByMac(mac);
    if (regP) {
      sessTok = regP->sessionToken;
      reqNonce = regP->lastReqNonce;
      firstHop = regP->firstHopAddress;
      if (regP->primaryParent != 0 &&
          regP->primaryParent < MSCB_EPHEMERAL_JOIN_MIN) {
        fallbackParent = regP->primaryParent;
      }
    }
  }

  if (sessTok == 0 || reqNonce == 0) {
    Serial.println(F("[SECURITY] ❌ Registration response refused: no active "
                     "session/nonce"));
    return false;
  }

  PktRegisterResponsePayload resp;
  memset(&resp, 0, sizeof(resp));
  memcpy(resp.macAddress, mac, 6);
  resp.status = status;
  resp.assignedPoleId = assignedPoleId;
  resp.assignedParent =
      (assignedParent != 0 && assignedParent < MSCB_EPHEMERAL_JOIN_MIN &&
       assignedParent != assignedPoleId)
          ? assignedParent
          : fallbackParent;
  resp.heartbeatIntervalSec = 30;
  resp.networkKeyEpoch =
      cmdSecurity.getActiveKeyEpoch() ? cmdSecurity.getActiveKeyEpoch() : 1;
  resp.sessionToken = sessTok;
  resp.nonce = reqNonce;

  if (!cmdSecurity.computeRegisterResponseAuth(resp, resp.authTag)) {
    return false;
  }

  uint16_t resolvedNextHop = MSCB_BROADCAST_NODE_ID;
  if (firstHop != 0 && firstHop != MSCB_GATEWAY_NODE_ID) {
    resolvedNextHop = firstHop;
  } else if (resp.assignedParent != 0 &&
             resp.assignedParent != MSCB_GATEWAY_NODE_ID &&
             resp.assignedParent != assignedPoleId) {
    resolvedNextHop = resp.assignedParent;
  } else if (assignedPoleId != 0) {
    resolvedNextHop = assignedPoleId;
  }

  bool txOk = sendRegisterResponseFrame(
      resp, resolvedNextHop,
      assignedPoleId ? assignedPoleId : MSCB_BROADCAST_NODE_ID);
  gwRegistry.recordRegResponseAttempt(mac, txOk);
  return txOk;
}

bool GwMeshCoordinator::pollCompletedCommand(GwTrackedCommand &outCmd) {
  for (uint8_t i = 0; i < GW_MAX_TRACKED_COMMANDS; i++) {
    if (trackedCommands[i].inUse && trackedCommands[i].completed &&
        !trackedCommands[i].notified) {
      outCmd = trackedCommands[i];
      trackedCommands[i].notified = true;
      trackedCommands[i].inUse = false; // Mark free
      return true;
    }
  }
  return false;
}

void GwMeshCoordinator::releaseTrackedCommandSeq(uint32_t seqNumber) {
  if (seqNumber == 0)
    return;
  for (uint8_t i = 0; i < GW_MAX_TRACKED_COMMANDS; i++) {
    if (trackedCommands[i].inUse && trackedCommands[i].seqNumber == seqNumber) {
      trackedCommands[i].inUse = false;
      trackedCommands[i].completed = true;
      trackedCommands[i].notified = true;
    }
  }
}

bool GwMeshCoordinator::hasActiveTrackedCommandForPole(uint16_t poleId) const {
  for (uint8_t i = 0; i < GW_MAX_TRACKED_COMMANDS; i++) {
    if (trackedCommands[i].inUse && !trackedCommands[i].completed &&
        trackedCommands[i].poleId == poleId) {
      return true;
    }
  }
  return false;
}

uint8_t GwMeshCoordinator::getFreeTrackedCommandSlots() const {
  uint8_t freeCnt = 0;
  for (uint8_t i = 0; i < GW_MAX_TRACKED_COMMANDS; i++) {
    if (!trackedCommands[i].inUse) {
      freeCnt++;
    }
  }
  return freeCnt;
}

void GwMeshCoordinator::pushElectricalFaultAlert(const GwElectricalFaultAlert &ev) {
  for (uint8_t off = 0; off < faultAlertCount; off++) {
    uint8_t pos = (faultAlertHead + off) % GW_MAX_FAULT_ALERTS;
    if (faultAlerts[pos].poleId == ev.poleId &&
        faultAlerts[pos].alertCode == ev.alertCode) {
      faultAlerts[pos] = ev;
      return;
    }
  }
  if (faultAlertCount >= GW_MAX_FAULT_ALERTS) {
    faultAlertHead = (faultAlertHead + 1) % GW_MAX_FAULT_ALERTS;
    faultAlertCount--;
  }
  faultAlerts[faultAlertTail] = ev;
  faultAlertTail = (faultAlertTail + 1) % GW_MAX_FAULT_ALERTS;
  faultAlertCount++;
}

bool GwMeshCoordinator::pollElectricalFaultAlert(GwElectricalFaultAlert &outAlert) {
  if (faultAlertCount == 0) return false;
  outAlert = faultAlerts[faultAlertHead];
  faultAlertHead = (faultAlertHead + 1) % GW_MAX_FAULT_ALERTS;
  faultAlertCount--;
  return true;
}

void GwMeshCoordinator::pushCompletedPong(const GwDiagPongNotice &pong) {
  if (pongCount >= GW_MAX_COMPLETED_PONGS) {
    pongHead = (pongHead + 1) % GW_MAX_COMPLETED_PONGS;
    pongCount--;
  }
  completedPongs[pongTail] = pong;
  pongTail = (pongTail + 1) % GW_MAX_COMPLETED_PONGS;
  pongCount++;
}

bool GwMeshCoordinator::pollCompletedPong(GwDiagPongNotice &outPong) {
  if (pongCount == 0) return false;
  outPong = completedPongs[pongHead];
  pongHead = (pongHead + 1) % GW_MAX_COMPLETED_PONGS;
  pongCount--;
  return true;
}

bool GwMeshCoordinator::sendPingToPole(uint16_t poleId, int64_t adminChatId, bool isAuto) {
  RegisteredPole *p = gwRegistry.findPoleById(poleId);
  if (!p) return false;

  uint32_t now = millis();
  if (!isAuto) {
    int slot = -1;
    for (uint8_t i = 0; i < GW_MAX_PENDING_PINGS; i++) {
      if (pendingPings[i].inUse && pendingPings[i].poleId == poleId) {
        slot = (int)i;
        break;
      }
      if (!pendingPings[i].inUse && slot < 0) {
        slot = (int)i;
      }
    }
    if (slot < 0) slot = 0;
    pendingPings[slot].inUse = true;
    pendingPings[slot].poleId = poleId;
    pendingPings[slot].adminChatId = adminChatId;
    pendingPings[slot].sentMs = now;
    pendingPings[slot].isAuto = false;
  }

  // Expire stale pending pings > 15s
  for (uint8_t i = 0; i < GW_MAX_PENDING_PINGS; i++) {
    if (pendingPings[i].inUse && (uint32_t)(now - pendingPings[i].sentMs) > 15000UL) {
      pendingPings[i].inUse = false;
    }
  }

  return sendDownlinkPacket(poleId, PKT_DIAG_PING, nullptr, 0, PRIO_COMMAND);
}

void GwMeshCoordinator::serviceDownPoleAutoPing() {
  uint32_t now = millis();
  if ((uint32_t)(now - lastAutoPingSweepMs) < 5000UL) return;
  lastAutoPingSweepMs = now;
  if (!gwRadio.isDetected()) return;

  uint8_t cnt = gwRegistry.getActiveCount();
  for (uint8_t i = 0; i < cnt && i < GW_MAX_MANAGED_POLES; i++) {
    const RegisteredPole *p = gwRegistry.getPoleByIndex(i);
    if (!p || p->status != POLE_STATUS_ACTIVE) continue;
    PoleHealthStateMonitor st = gwHeartbeat.getPoleState(p->poleId);
    if (st != POLE_STATE_OFFLINE && st != POLE_STATE_UNREACHABLE_VIA_PARENT &&
        !gwHeartbeat.isReassessmentNeeded(p->poleId)) {
      continue;
    }
    int slot = -1;
    for (uint8_t s = 0; s < GW_MAX_MANAGED_POLES; s++) {
      if (lastPoleAutoPingId[s] == p->poleId) {
        slot = (int)s;
        break;
      }
      if (lastPoleAutoPingId[s] == 0 && slot < 0) slot = (int)s;
    }
    if (slot < 0) continue;
    if (lastPoleAutoPingId[slot] == p->poleId &&
        (uint32_t)(now - lastPoleAutoPingMs[slot]) < 60000UL) {
      continue;
    }
    lastPoleAutoPingId[slot] = p->poleId;
    lastPoleAutoPingMs[slot] = now;
    sendPingToPole(p->poleId, 0, true);
    break; // At most 1 auto-ping per 5s sweep to avoid TX collisions
  }
}

void GwMeshCoordinator::resetFeederAckTracking() {
  feederAckPending = false;
  pendingAckSeq = 0;
  lastAckState = 0;
}

bool GwMeshCoordinator::sendRevokeCommand(uint16_t poleId, const uint8_t mac[6],
                                          uint32_t transactionId,
                                          const char *reason) {
  PktRevokeCmdPayload cmd;
  char txIdBuf[16];
  snprintf(txIdBuf, sizeof(txIdBuf), "TX_%08X", transactionId);

  uint32_t currentUtc = gwSchedule.getEpoch();
  if (currentUtc == 0)
    currentUtc = (uint32_t)(millis() / 1000);
  uint32_t expiryUtc = currentUtc + 60; // 60s validity

  bool created = cmdSecurity.createRevokeCommand(poleId, mac, txIdBuf, reason,
                                                 currentUtc, expiryUtc, cmd);
  if (!created) {
    Serial.println(
        F("[MESH] ❌ Failed to create authenticated Revoke Command envelope!"));
    return false;
  }

  // Queue bounded retry tracker in case target Pole is offline/multi-hop & needs retransmission
  if (mac) {
    int slot = -1;
    for (uint8_t i = 0; i < GW_MAX_PENDING_CTRL; i++) {
      if (pendingControls[i].inUse && pendingControls[i].type == PKT_CMD_REVOKE_POLE &&
          pendingControls[i].poleId == poleId) {
        slot = (int)i;
        break;
      }
      if (!pendingControls[i].inUse && slot < 0) slot = (int)i;
    }
    if (slot >= 0) {
      pendingControls[slot].inUse = true;
      pendingControls[slot].type = PKT_CMD_REVOKE_POLE;
      pendingControls[slot].poleId = poleId;
      memcpy(pendingControls[slot].mac, mac, 6);
      pendingControls[slot].nextHop = 0;
      pendingControls[slot].txId = transactionId;
      strncpy(pendingControls[slot].reason, reason ? reason : "ADMIN_REVOKED",
              sizeof(pendingControls[slot].reason) - 1);
      pendingControls[slot].attempts = 1;
      pendingControls[slot].lastAttemptMs = millis();
    }
  }

  bool txOk = sendDownlinkPacket(poleId, PKT_CMD_REVOKE_POLE, (const uint8_t *)&cmd,
                                 sizeof(PktRevokeCmdPayload), PRIO_CRITICAL);
  if (txOk) {
    gwRegistry.markRevokeSent(mac, poleId);
  }
  return txOk;
}

bool GwMeshCoordinator::sendDetachCommand(uint16_t poleId, const uint8_t mac[6],
                                          const char *reason, uint16_t nextHopOverride) {
  if (!cmdSecurity.isKeyProvisioned()) return false;
  PktDetachCmdPayload cmd;
  uint32_t currentUtc = gwSchedule.getEpoch();
  if (currentUtc == 0) currentUtc = (uint32_t)(millis() / 1000);
  uint32_t expiryUtc = currentUtc + 60;
  if (!cmdSecurity.createDetachCommand(poleId, mac, reason ? reason : "TEMP_REMOVE",
                                       currentUtc, expiryUtc, cmd)) {
    return false;
  }

  MeshWireFrame frame;
  memset(&frame, 0, sizeof(MeshWireFrame));
  frame.header.magic[0] = MSCB_PROTOCOL_MAGIC_0;
  frame.header.magic[1] = MSCB_PROTOCOL_MAGIC_1;
  frame.header.version = MSCB_PROTOCOL_VERSION;
  frame.header.type = PKT_CMD_DETACH_POLE;
  frame.header.priority = PRIO_CRITICAL;
  frame.header.hopCount = 0;
  frame.header.maxHops = GW_MESH_MAX_HOPS;
  frame.header.seqNumber = seqCounter++;
  frame.header.srcAddress = MSCB_GATEWAY_NODE_ID;
  frame.header.dstAddress = poleId;

  RegisteredPole *targetPole = gwRegistry.findPoleByIdIncludingRevoked(poleId);
  uint16_t resolvedHop = nextHopOverride
                             ? nextHopOverride
                             : (targetPole ? resolveDownlinkFirstHop(poleId, targetPole) : poleId);
  frame.header.nextHop = resolvedHop ? resolvedHop : MSCB_BROADCAST_NODE_ID;
  frame.header.previousHopAddress = MSCB_GATEWAY_NODE_ID;
  frame.header.payloadLen = sizeof(PktDetachCmdPayload);
  memcpy(frame.payload, &cmd, sizeof(PktDetachCmdPayload));
  frame.header.hopAuthToken = cmdSecurity.computeFrameHopAuthToken(frame);
  return gwRadio.sendPacket(frame);
}

bool GwMeshCoordinator::sendRestoreChallengeToMac(const uint8_t mac[6],
                                                  uint16_t dstAddr,
                                                  uint16_t nextHop) {
  if (!mac || !cmdSecurity.isKeyProvisioned()) return false;
  const PermanentRevocationRecord *rev = gwRegistry.findRevokedByMac(mac);
  if (!rev || rev->deliveryStatus != REVOKE_RESTORE_PENDING ||
      rev->restoreSessionToken == 0 || rev->restoreChallengeNonce == 0) {
    return false;
  }

  uint32_t nowEp = gwSchedule.getEpoch();
  if (nowEp == 0) nowEp = (uint32_t)(millis() / 1000UL);
  if (rev->restoreExpiryEpoch > 0 && nowEp > rev->restoreExpiryEpoch) {
    return false;
  }

  PktRestoreChallengePayload chall;
  if (!cmdSecurity.createRestoreChallenge(rev->formerPoleId, mac,
                                          rev->restoreSessionToken,
                                          rev->restoreChallengeNonce,
                                          nowEp, rev->restoreExpiryEpoch, chall)) {
    return false;
  }

  uint16_t resolvedDst = dstAddr;
  uint16_t resolvedHop = nextHop;
  if (resolvedHop == 0 || resolvedDst == MSCB_BROADCAST_NODE_ID) {
    uint16_t cachedDst = 0, cachedHop = 0;
    if (lookupRecoveryRoute(mac, cachedDst, cachedHop)) {
      if (resolvedDst == MSCB_BROADCAST_NODE_ID) resolvedDst = cachedDst;
      if (resolvedHop == 0) resolvedHop = cachedHop;
    }
  }
  if (resolvedHop == 0) {
    resolvedHop = MSCB_BROADCAST_NODE_ID;
  }

  MeshWireFrame frame;
  memset(&frame, 0, sizeof(MeshWireFrame));
  frame.header.magic[0] = MSCB_PROTOCOL_MAGIC_0;
  frame.header.magic[1] = MSCB_PROTOCOL_MAGIC_1;
  frame.header.version = MSCB_PROTOCOL_VERSION;
  frame.header.type = PKT_CMD_RESTORE_CHALLENGE;
  frame.header.priority = PRIO_CRITICAL;
  frame.header.hopCount = 0;
  frame.header.maxHops = GW_MESH_MAX_HOPS;
  frame.header.seqNumber = seqCounter++;
  frame.header.srcAddress = MSCB_GATEWAY_NODE_ID;
  frame.header.dstAddress = resolvedDst;
  frame.header.nextHop = resolvedHop;
  frame.header.previousHopAddress = MSCB_GATEWAY_NODE_ID;
  frame.header.payloadLen = sizeof(PktRestoreChallengePayload);
  memcpy(frame.payload, &chall, sizeof(PktRestoreChallengePayload));
  frame.header.hopAuthToken = cmdSecurity.computeFrameHopAuthToken(frame);

  if (gwRadio.sendPacket(frame)) {
    gwRegistry.markRestoreChallengeSent(mac, nowEp);
    return true;
  }
  return false;
}

void GwMeshCoordinator::serviceControlRetries() {
  uint32_t now = millis();
  for (uint8_t i = 0; i < GW_MAX_PENDING_CTRL; i++) {
    if (!pendingControls[i].inUse) continue;
    const PermanentRevocationRecord *rev = gwRegistry.findRevokedByMac(pendingControls[i].mac);
    if (pendingControls[i].type == PKT_CMD_REVOKE_POLE &&
        (!rev || rev->deliveryStatus == REVOKE_DELIVERY_CONFIRMED ||
         rev->deliveryStatus == REVOKE_STATUS_UNREVOKED)) {
      pendingControls[i].inUse = false;
      continue;
    }
    if ((uint32_t)(now - pendingControls[i].lastAttemptMs) < 5000UL) {
      continue;
    }
    if (pendingControls[i].attempts >= 3) {
      if (pendingControls[i].type == PKT_CMD_REVOKE_POLE) {
        gwRegistry.markRevokeUnreachable(pendingControls[i].mac, pendingControls[i].poleId);
      }
      pendingControls[i].inUse = false;
      continue;
    }
    pendingControls[i].attempts++;
    pendingControls[i].lastAttemptMs = now;
    if (pendingControls[i].type == PKT_CMD_REVOKE_POLE) {
      PktRevokeCmdPayload cmd;
      char txIdBuf[16];
      snprintf(txIdBuf, sizeof(txIdBuf), "TX_%08X", pendingControls[i].txId);
      uint32_t nowEp = gwSchedule.getEpoch();
      if (nowEp == 0) nowEp = (uint32_t)(now / 1000UL);
      if (cmdSecurity.createRevokeCommand(pendingControls[i].poleId, pendingControls[i].mac,
                                          txIdBuf, pendingControls[i].reason,
                                          nowEp, nowEp + 60, cmd)) {
        if (sendDownlinkPacket(pendingControls[i].poleId, PKT_CMD_REVOKE_POLE,
                               (const uint8_t *)&cmd, sizeof(cmd), PRIO_CRITICAL)) {
          gwRegistry.markRevokeSent(pendingControls[i].mac, pendingControls[i].poleId);
        }
      }
    } else if (pendingControls[i].type == PKT_CMD_SET_PARENT) {
      RegisteredPole *tp = gwRegistry.findPoleById(pendingControls[i].poleId);
      uint16_t newPar = pendingControls[i].nextHop;
      uint8_t expRank = (uint8_t)((pendingControls[i].txId >> 8) & 0xFFU);
      uint8_t holdSec = (uint8_t)(pendingControls[i].txId & 0xFFU);
      uint16_t bkp = (tp && tp->backupParent != newPar && tp->backupParent != pendingControls[i].poleId)
                         ? tp->backupParent
                         : 0;
      uint32_t currentUtc = gwSchedule.getEpoch();
      uint32_t expiryUtc = (currentUtc >= 1700000000UL) ? (currentUtc + 60) : 0;
      PktSetParentCmdPayload cmd;
      if (cmdSecurity.createSetParentCommand(pendingControls[i].poleId, newPar, bkp,
                                             expRank, holdSec, expiryUtc, cmd)) {
        sendDownlinkPacket(pendingControls[i].poleId, PKT_CMD_SET_PARENT,
                           (const uint8_t *)&cmd, sizeof(cmd), PRIO_CRITICAL);
      }
    }
  }
}
