/**
 * @file PoleRegistrationClient.cpp
 * @brief MSCB Smart Pole Node - End-to-End Discovery & Registration Client Implementation
 * @version 1.0.0
 */

#include "PoleRegistrationClient.h"
#include "PoleActuators.h"
#include "PoleRadioDriver.h"
#include "PoleHeartbeatSender.h"
#include "PoleTimeManager.h"
#if __has_include("../MSCBShared/CommandSecurity.h")
  #include "../MSCBShared/CommandSecurity.h"
#elif __has_include(<CommandSecurity.h>)
  #include <CommandSecurity.h>
#else
  #include "CommandSecurity.h"
#endif
#include <string.h>
#include <stdio.h>

#if defined(ARDUINO) && defined(ESP32)
  #include <esp_mac.h>
#endif

PoleRegistrationClient poleRegClient;

PoleRegistrationClient::PoleRegistrationClient() :
  state(REG_CLIENT_UNREGISTERED),
  lastError(REG_ERR_NONE),
  sessionToken(0),
  reqNonceCounter(0),
  lastReqNonce(0),
  pendingNonceIdx(0),
  lastAcceptedRespNonce(0),
  lastAcceptedRespStatus(0xFF),
  lastRequestMs(0),
  lastDiscoveryMs(0),
  sessionStartMs(0),
  handshakeStartMs(0),
  hasPendingSession(false),
  retryIntervalMs(12000),
  haltedPermanentError(false),
  firstReappearSent(false),
  activeRestoreSession(0),
  activeRestoreNonce(0),
  activeRestoreRxMs(0),
  activeRestoreTtlMs(300000UL),
  lastJoinTxSuccess(false),
  joinTxAttempts(0),
  lastValidRespOk(false),
  lastSessionMatchOk(false),
  lastNonceMatchOk(false),
  lastHmacMatchOk(false)
{
  memset(myMac, 0, sizeof(myMac));
  memset(pendingNonceRing, 0, sizeof(pendingNonceRing));
  strncpy(lastRespResultStr, "NONE", sizeof(lastRespResultStr) - 1);
  lastRespResultStr[sizeof(lastRespResultStr) - 1] = '\0';
}

void PoleRegistrationClient::clearPendingNonceRing() {
  memset(pendingNonceRing, 0, sizeof(pendingNonceRing));
  pendingNonceIdx = 0;
}

void PoleRegistrationClient::recordPendingNonce(uint32_t nonce) {
  if (nonce == 0) return;
  for (uint8_t i = 0; i < REG_PENDING_NONCE_RING; i++) {
    if (pendingNonceRing[i] == nonce) return;
  }
  pendingNonceRing[pendingNonceIdx % REG_PENDING_NONCE_RING] = nonce;
  pendingNonceIdx = (pendingNonceIdx + 1) % REG_PENDING_NONCE_RING;
}

bool PoleRegistrationClient::isKnownPendingNonce(uint32_t nonce) const {
  if (nonce == 0) return false;
  for (uint8_t i = 0; i < REG_PENDING_NONCE_RING; i++) {
    if (pendingNonceRing[i] == nonce) return true;
  }
  return false;
}

void PoleRegistrationClient::readHardwareMac() {
#if defined(ARDUINO) && defined(ESP32)
  esp_read_mac(myMac, ESP_MAC_WIFI_STA);
#else
  myMac[0] = 0xAA; myMac[1] = 0xBB; myMac[2] = 0xCC;
  myMac[3] = 0xDD; myMac[4] = 0xEE; myMac[5] = 0x02;
#endif
}

uint32_t PoleRegistrationClient::generateSessionToken() {
  static uint32_t s_sessionSeq = 0;
  s_sessionSeq++;
  uint32_t macMix = ((uint32_t)myMac[2] << 24) | ((uint32_t)myMac[3] << 16) |
                    ((uint32_t)myMac[4] << 8) | (uint32_t)myMac[5];
  uint32_t tok = macMix ^ ((uint32_t)millis() * 2654435761UL) ^ (s_sessionSeq * 0x9E3779B1UL) ^ 0xA5A50001UL;
#if defined(ARDUINO) && defined(ESP32)
  tok ^= esp_random();
#endif
  if (tok == 0) tok = 0xA5A50001UL + s_sessionSeq;
  return tok;
}

void PoleRegistrationClient::clearRegistration(bool preserveRecoveryRoute) {
  state = REG_CLIENT_UNREGISTERED;
  lastError = REG_ERR_NONE;
  retryIntervalMs = 12000;
  haltedPermanentError = false;
  firstReappearSent = false;
  activeRestoreSession = 0;
  activeRestoreNonce = 0;
  activeRestoreRxMs = 0;
  lastAcceptedRespNonce = 0;
  lastAcceptedRespStatus = 0xFF;
  lastReqNonce = 0;
  clearPendingNonceRing();
  sessionStartMs = 0;
  handshakeStartMs = 0;
  lastDiscoveryMs = millis();
  hasPendingSession = false;
  lastJoinTxSuccess = false;
  lastValidRespOk = false;
  lastSessionMatchOk = false;
  lastNonceMatchOk = false;
  lastHmacMatchOk = false;
  strncpy(lastRespResultStr, "NONE", sizeof(lastRespResultStr) - 1);
  lastRespResultStr[sizeof(lastRespResultStr) - 1] = '\0';
  poleStorage.clearRegistration(preserveRecoveryRoute);
  sessionToken = generateSessionToken();
  poleMesh.resetToUnassignedIdentity(myMac, preserveRecoveryRoute);
}

bool PoleRegistrationClient::begin() {
  state = REG_CLIENT_RADIO_INITIALIZING;
  readHardwareMac();
  reqNonceCounter = poleStorage.nextReqNonceBase();
  lastError = REG_ERR_NONE;
  haltedPermanentError = false;
  firstReappearSent = false;
  activeRestoreSession = 0;
  activeRestoreNonce = 0;
  activeRestoreRxMs = 0;
  lastAcceptedRespNonce = 0;
  lastAcceptedRespStatus = 0xFF;
  lastDiscoveryMs = millis();

  if (poleStorage.isRevokedLocked()) {
    state = REG_CLIENT_REVOKED_LOCKED;
    lastError = REG_ERR_REVOKED;
    sessionToken = (poleStorage.getSessionToken() != 0) ? poleStorage.getSessionToken() : generateSessionToken();
    Serial.println(F("[REG_CLIENT] ⛔ Node is in persistent REVOKED_LOCKED state. Relays locked OFF."));
    poleActuators.emergencyShutdownAll("BOOT_REVOCATION_LOCK");
    poleActuators.setRelaysLockedDisabled(true);
    poleMesh.resetToUnassignedIdentity(myMac, true);
  } else if (poleStorage.getRegState() == REG_CLIENT_REJECTED) {
    state = REG_CLIENT_REJECTED;
    lastError = REG_ERR_REJECTED;
    sessionToken = generateSessionToken();
    Serial.println(F("[REG_CLIENT] ⚠️ Node is in persistent REJECTED state. Waiting for admin."));
    poleMesh.resetToUnassignedIdentity(myMac, false);
  } else if (poleStorage.isRegistered() && mscbIsValidAssignedPoleId(poleStorage.getAssignedPoleId())) {
    state = REG_CLIENT_REGISTERED;
    sessionToken = (poleStorage.getSessionToken() != 0) ? poleStorage.getSessionToken() : generateSessionToken();
    hasPendingSession = false;
  } else if (poleStorage.getRegState() == REG_CLIENT_WAITING_FOR_HANDSHAKE &&
             mscbIsValidAssignedPoleId(poleStorage.getAssignedPoleId())) {
    state = REG_CLIENT_WAITING_FOR_HANDSHAKE;
    sessionToken = (poleStorage.getSessionToken() != 0) ? poleStorage.getSessionToken() : generateSessionToken();
    lastReqNonce = poleStorage.getLastReqNonce();
    clearPendingNonceRing();
    if (lastReqNonce != 0) {
      recordPendingNonce(lastReqNonce);
    }
    handshakeStartMs = millis();
    hasPendingSession = true;
    uint16_t resumePar = poleStorage.getPrimaryParent();
    uint8_t resumeRank = poleStorage.getNetworkRank();
    if (resumePar != 0 && (resumeRank == 0 || resumeRank > MESH_MAX_HOPS)) {
      resumeRank = (resumePar == MSCB_GATEWAY_NODE_ID) ? 1 : 2;
      poleStorage.saveRouting(resumePar, poleStorage.getBackupParent(), resumeRank);
    }
    poleMesh.setNodeIdentity(poleStorage.getAssignedPoleId(), resumePar, resumeRank);
    Serial.println(F("[REG_CLIENT] 🔄 Resuming WAITING_FOR_HANDSHAKE after reboot."));
  } else if (poleStorage.getRegState() == REG_CLIENT_PENDING_APPROVAL) {
    state = REG_CLIENT_PENDING_APPROVAL;
    sessionToken = (poleStorage.getSessionToken() != 0) ? poleStorage.getSessionToken() : generateSessionToken();
    lastReqNonce = poleStorage.getLastReqNonce();
    clearPendingNonceRing();
    if (lastReqNonce != 0) {
      recordPendingNonce(lastReqNonce);
    }
    retryIntervalMs = 60000;
    hasPendingSession = true;
    lastRequestMs = millis();
    poleMesh.resetToUnassignedIdentity(myMac, false);
    Serial.println(F("[REG_CLIENT] ⏳ Resuming PENDING_APPROVAL with persisted session/nonce."));
  } else if (!poleRadio.isDetected()) {
    state = REG_CLIENT_RADIO_UNAVAILABLE;
    lastError = REG_ERR_RADIO_UNAVAILABLE;
    lastRequestMs = millis();
    sessionToken = generateSessionToken();
    hasPendingSession = false;
    poleMesh.resetToUnassignedIdentity(myMac, false);
    Serial.println(F("[REG_CLIENT] ⚠️ LoRa radio unavailable at boot. Entering RADIO_UNAVAILABLE recovery wait."));
  } else if (!mscbIsValidMac(myMac, true)) {
    state = REG_CLIENT_REGISTRATION_ERROR;
    lastError = REG_ERR_INVALID_MAC;
    lastRequestMs = millis();
    haltedPermanentError = true;
    sessionToken = generateSessionToken();
    poleMesh.resetToUnassignedIdentity(myMac, false);
  } else if (!cmdSecurity.isKeyProvisioned()) {
    state = REG_CLIENT_REGISTRATION_ERROR;
    lastError = REG_ERR_AUTH_KEY_UNAVAILABLE;
    lastRequestMs = millis();
    haltedPermanentError = true;
    sessionToken = generateSessionToken();
    poleMesh.resetToUnassignedIdentity(myMac, false);
    Serial.println(F("[REG_CLIENT] ❌ No provisioned AES/HMAC key. Holding fail-closed in REGISTRATION_ERROR."));
  } else {
    state = REG_CLIENT_UNREGISTERED;
    sessionToken = generateSessionToken();
    hasPendingSession = false;
    poleMesh.resetToUnassignedIdentity(myMac, false);
  }
  return true;
}

bool PoleRegistrationClient::beginDiscovery() {
  if (state == REG_CLIENT_REGISTERED || state == REG_CLIENT_REVOKED_LOCKED ||
      state == REG_CLIENT_REJECTED || state == REG_CLIENT_REAUTHORIZE_PENDING ||
      state == REG_CLIENT_REAUTHENTICATING) {
    return false;
  }
  if (!mscbIsValidMac(myMac, true)) {
    lastError = REG_ERR_INVALID_MAC;
    state = REG_CLIENT_REGISTRATION_ERROR;
    haltedPermanentError = true;
    lastRequestMs = millis();
    return false;
  }
  if (!poleRadio.isDetected()) {
    lastError = REG_ERR_RADIO_UNAVAILABLE;
    state = REG_CLIENT_RADIO_UNAVAILABLE;
    lastRequestMs = millis();
    return false;
  }
  if (!cmdSecurity.isKeyProvisioned()) {
    lastError = REG_ERR_AUTH_KEY_UNAVAILABLE;
    state = REG_CLIENT_REGISTRATION_ERROR;
    haltedPermanentError = true;
    lastRequestMs = millis();
    return false;
  }
  state = REG_CLIENT_DISCOVERING_PARENT;
  lastDiscoveryMs = millis();
  if (poleMesh.getNeighborCount() > 0 && poleMesh.selectBestParents()) {
    state = REG_CLIENT_READY_TO_REQUEST;
    return true;
  }
  return false;
}

bool PoleRegistrationClient::triggerRegistrationRequest() {
  if (state == REG_CLIENT_REGISTERED || state == REG_CLIENT_REVOKED_LOCKED ||
      state == REG_CLIENT_WAITING_FOR_HANDSHAKE || state == REG_CLIENT_APPROVAL_RECEIVED ||
      state == REG_CLIENT_REAUTHORIZE_PENDING || state == REG_CLIENT_REAUTHENTICATING) {
    lastRequestMs = millis();
    return false;
  }
  bool wasPendingApproval = (state == REG_CLIENT_PENDING_APPROVAL);

  // 1. MAC Validation (non-zero, non-FF, unicast)
  if (!mscbIsValidMac(myMac, true)) {
    lastError = REG_ERR_INVALID_MAC;
    state = REG_CLIENT_REGISTRATION_ERROR;
    haltedPermanentError = true;
    lastRequestMs = millis();
    retryIntervalMs = 60000;
    lastJoinTxSuccess = false;
    Serial.println(F("[REG_CLIENT] ❌ Registration failed: Invalid device MAC address!"));
    return false;
  }

  // 2. LoRa Radio Readiness Check
  if (!poleRadio.isDetected()) {
    lastError = REG_ERR_RADIO_UNAVAILABLE;
    if (!wasPendingApproval) {
      state = REG_CLIENT_REGISTRATION_ERROR;
    }
    lastRequestMs = millis();
    lastJoinTxSuccess = false;
    if (retryIntervalMs < 60000) {
      uint32_t nextInt = ((uint32_t)retryIntervalMs * 3UL) / 2UL;
      retryIntervalMs = (nextInt > 60000UL) ? 60000 : (uint16_t)nextInt;
    }
    Serial.println(F("[REG_CLIENT] ❌ Registration failed: LoRa radio not ready/detected!"));
    return false;
  }

  // 3. Payload length check
  if (sizeof(PktRegisterRequestPayload) > MSCB_MAX_PAYLOAD_SIZE) {
    lastError = REG_ERR_PAYLOAD_INVALID;
    state = REG_CLIENT_REGISTRATION_ERROR;
    haltedPermanentError = true;
    lastRequestMs = millis();
    lastJoinTxSuccess = false;
    return false;
  }

  // 4. Cryptographic Key Provisioning Check (Fail-Closed)
  if (!cmdSecurity.isKeyProvisioned()) {
    lastError = REG_ERR_AUTH_KEY_UNAVAILABLE;
    state = REG_CLIENT_REGISTRATION_ERROR;
    haltedPermanentError = true;
    lastRequestMs = millis();
    retryIntervalMs = 60000;
    lastJoinTxSuccess = false;
    Serial.println(F("[REG_CLIENT] ❌ Registration failed closed: Authentication key unavailable!"));
    return false;
  }

  haltedPermanentError = false;

  // Refresh an unconfirmed session before 30-min expiry so a Pole left waiting never self-locks
  if (!wasPendingApproval && sessionStartMs != 0 &&
      (millis() - sessionStartMs > 1500000UL)) {
    sessionToken = generateSessionToken();
    sessionStartMs = 0;
    lastAcceptedRespNonce = 0;
    clearPendingNonceRing();
  }

  // Preserve active registration session while pending; never rotate session unnecessarily mid-flow
  if (sessionToken == 0) {
    sessionToken = generateSessionToken();
  }

  if (!wasPendingApproval) {
    state = REG_CLIENT_READY_TO_REQUEST;
  }

  PktRegisterRequestPayload req;
  memset(&req, 0, sizeof(req));
  memcpy(req.macAddress, myMac, 6);
  req.nodeType = 1; // 1 = FIELD_POLE
  req.firmwareVersion = (MSCB_FW_VERSION_MAJOR * 10) + MSCB_FW_VERSION_MINOR;
  req.sessionToken = sessionToken;
  req.candidateParent1 = poleMesh.getPrimaryParent();
  req.candidateParent2 = poleMesh.getBackupParent();

  // Derive link metrics from neighbor table / radio driver rather than hardcoded constants
  int16_t parentRssi = poleRadio.getLastRssi();
  int8_t  parentSnr  = poleRadio.getLastSnr();
  for (uint8_t i = 0; i < poleMesh.getNeighborCount(); i++) {
    const MeshNeighbor* nb = poleMesh.getNeighbor(i);
    if (nb && nb->nodeAddress == req.candidateParent1) {
      parentRssi = nb->lastRssi;
      parentSnr  = nb->lastSnr;
      break;
    }
  }
  if (parentRssi == 0) parentRssi = -120;
  req.rssiToParent1 = parentRssi;
  req.snrToParent1 = parentSnr;

  reqNonceCounter++;
  if (reqNonceCounter == 0) reqNonceCounter = 1;
  req.nonce = reqNonceCounter;
  lastReqNonce = req.nonce;
  recordPendingNonce(req.nonce);
  if (wasPendingApproval) {
    poleStorage.setLastReqNonce(req.nonce);
  }

  // Compute cryptographic HMAC-SHA256 authentication tag (never all-zero)
  if (!cmdSecurity.computeRegisterRequestAuth(req, req.authTag)) {
    lastError = REG_ERR_AUTH_KEY_UNAVAILABLE;
    state = REG_CLIENT_REGISTRATION_ERROR;
    haltedPermanentError = true;
    lastRequestMs = millis();
    lastJoinTxSuccess = false;
    return false;
  }

  // 5. Send uplink and verify real radio transmission return value
  joinTxAttempts++;
  bool txSuccess = poleMesh.sendUplinkPacket(PKT_REGISTER_REQUEST, (const uint8_t*)&req, sizeof(PktRegisterRequestPayload), PRIO_COMMAND);
  lastRequestMs = millis();
  lastJoinTxSuccess = txSuccess;

  if (!txSuccess) {
    lastError = REG_ERR_TX_FAILED;
    if (!wasPendingApproval) {
      state = REG_CLIENT_REGISTRATION_ERROR;
    }
    // Controlled exponential backoff on transmission failure
    if (retryIntervalMs < 60000) {
      uint32_t nextInt = ((uint32_t)retryIntervalMs * 3UL) / 2UL;
      retryIntervalMs = (nextInt > 60000UL) ? 60000 : (uint16_t)nextInt;
    }
    Serial.println(F("[REG_CLIENT] ⚠️ LoRa uplink send failed. State not marked transmitted; backing off."));
    return false;
  }

  hasPendingSession = true;
  if (sessionStartMs == 0) {
    sessionStartMs = lastRequestMs;
  }
  state = wasPendingApproval ? REG_CLIENT_PENDING_APPROVAL : REG_CLIENT_REQUEST_TRANSMITTED;
  lastError = REG_ERR_NONE;
  Serial.println(F("[REG_CLIENT] 📡 Registration request transmitted successfully. Awaiting Gateway."));
  return true;
}

bool PoleRegistrationClient::confirmHandshakeComplete() {
  if (state == REG_CLIENT_REVOKED_LOCKED || state == REG_CLIENT_REJECTED) {
    return false;
  }
  if (state != REG_CLIENT_WAITING_FOR_HANDSHAKE &&
      state != REG_CLIENT_APPROVAL_RECEIVED &&
      poleStorage.getRegState() != REG_CLIENT_WAITING_FOR_HANDSHAKE) {
    return false;
  }
  if (!poleStorage.confirmHandshakeRegistered()) {
    return false;
  }
  state = REG_CLIENT_REGISTERED;
  lastError = REG_ERR_NONE;
  hasPendingSession = false;
  clearPendingNonceRing();
  poleMesh.requestImmediateBeacon();
  return true;
}

bool PoleRegistrationClient::handleRegisterResponse(const PktRegisterResponsePayload &resp) {
  lastValidRespOk = false;
  lastSessionMatchOk = false;
  lastNonceMatchOk = false;
  lastHmacMatchOk = false;

  // Never unlock a permanently revoked device via normal registration response
  if (state == REG_CLIENT_REVOKED_LOCKED || state == REG_CLIENT_REAUTHORIZE_PENDING ||
      state == REG_CLIENT_REAUTHENTICATING || poleStorage.isRevokedLocked()) {
    lastError = REG_ERR_REVOKED;
    strncpy(lastRespResultStr, "REJECTED_REVOKED_LOCKED", sizeof(lastRespResultStr) - 1);
    return false;
  }

  // Validate MAC matches this device and is valid
  if (!mscbIsValidMac(resp.macAddress, true) || memcmp(resp.macAddress, myMac, 6) != 0) {
    lastError = REG_ERR_MAC_MISMATCH;
    strncpy(lastRespResultStr, "MAC_MISMATCH", sizeof(lastRespResultStr) - 1);
    return false;
  }

  // Fail-Closed Cryptographic Key & Auth Validation
  if (!cmdSecurity.isKeyProvisioned()) {
    lastError = REG_ERR_AUTH_KEY_UNAVAILABLE;
    strncpy(lastRespResultStr, "NO_PROVISIONED_KEY", sizeof(lastRespResultStr) - 1);
    Serial.println(F("[REG_CLIENT] ❌ Registration response failed closed: Auth key unavailable!"));
    return false;
  }

  // Validate session token correlation (reject zero or mismatched session tokens)
  if (resp.sessionToken == 0 || sessionToken == 0 || resp.sessionToken != sessionToken) {
    Serial.println(F("[REG_CLIENT] ❌ Registration response rejected: Session token mismatch!"));
    lastError = REG_ERR_SESSION_MISMATCH;
    strncpy(lastRespResultStr, "SESSION_MISMATCH", sizeof(lastRespResultStr) - 1);
    return false;
  }
  lastSessionMatchOk = true;

  // Validate response nonce against latest request or current-session transmitted nonces
  bool awaitingSessionResp = (state == REG_CLIENT_PENDING_APPROVAL ||
                              state == REG_CLIENT_WAITING_FOR_GATEWAY ||
                              state == REG_CLIENT_REQUEST_TRANSMITTED ||
                              hasPendingSession);
  bool nonceOk = (resp.nonce != 0) &&
                 ((lastReqNonce != 0 && resp.nonce == lastReqNonce) ||
                  (awaitingSessionResp && isKnownPendingNonce(resp.nonce)));
  if (!nonceOk) {
    Serial.println(F("[REG_CLIENT] ❌ Registration response rejected: Stale or unrelated nonce!"));
    lastError = REG_ERR_NONCE_MISMATCH;
    strncpy(lastRespResultStr, "NONCE_MISMATCH", sizeof(lastRespResultStr) - 1);
    return false;
  }
  lastNonceMatchOk = true;

  // Verify HMAC-SHA256 authentication tag (rejects zero tags too)
  if (!cmdSecurity.verifyRegisterResponseAuth(resp)) {
    Serial.println(F("[REG_CLIENT] ❌ Registration response rejected: Invalid cryptographic authTag!"));
    lastError = REG_ERR_AUTH_FAILED;
    strncpy(lastRespResultStr, "HMAC_FAILED", sizeof(lastRespResultStr) - 1);
    return false;
  }
  lastHmacMatchOk = true;

  // Validate key epoch matches provisioned key epoch
  if (cmdSecurity.getActiveKeyEpoch() != 0 && resp.networkKeyEpoch != cmdSecurity.getActiveKeyEpoch()) {
    Serial.println(F("[REG_CLIENT] ❌ Registration response rejected: Key epoch mismatch!"));
    lastError = REG_ERR_KEY_EPOCH_MISMATCH;
    strncpy(lastRespResultStr, "KEY_EPOCH_MISMATCH", sizeof(lastRespResultStr) - 1);
    return false;
  }

  // Anti-replay & expiry check
  if (state == REG_CLIENT_REGISTERED ||
      (lastAcceptedRespNonce != 0 && resp.nonce == lastAcceptedRespNonce && resp.status == lastAcceptedRespStatus)) {
    lastError = REG_ERR_REPLAY_EXPIRED;
    strncpy(lastRespResultStr, "REPLAY_REJECTED", sizeof(lastRespResultStr) - 1);
    return false;
  }
  if (sessionStartMs != 0 && state != REG_CLIENT_PENDING_APPROVAL &&
      (millis() - sessionStartMs > 1800000UL)) {
    lastError = REG_ERR_REPLAY_EXPIRED;
    strncpy(lastRespResultStr, "SESSION_EXPIRED", sizeof(lastRespResultStr) - 1);
    return false;
  }

  if (resp.status == REG_RESP_APPROVED) {
    // Validate assigned Pole ID and parent are non-zero and valid
    if (!mscbIsValidAssignedPoleId(resp.assignedPoleId) ||
        resp.assignedParent == 0 ||
        resp.assignedParent == resp.assignedPoleId ||
        resp.assignedParent >= MSCB_EPHEMERAL_JOIN_MIN) {
      Serial.println(F("[REG_CLIENT] ❌ Registration response rejected: Invalid assigned Pole ID or parent!"));
      lastError = REG_ERR_INVALID_ASSIGNMENT;
      strncpy(lastRespResultStr, "INVALID_ASSIGNMENT", sizeof(lastRespResultStr) - 1);
      return false;
    }

    lastAcceptedRespNonce = resp.nonce;
    lastAcceptedRespStatus = resp.status;
    lastValidRespOk = true;
    clearPendingNonceRing();
    strncpy(lastRespResultStr, "APPROVED", sizeof(lastRespResultStr) - 1);
    state = REG_CLIENT_APPROVAL_RECEIVED;

    // Derive rank before saving so WAITING_FOR_HANDSHAKE survives reboot intact
    uint8_t rank = (resp.assignedParent == MSCB_GATEWAY_NODE_ID) ? 1 : 2;
    for (uint8_t i = 0; i < poleMesh.getNeighborCount(); i++) {
      const MeshNeighbor* nb = poleMesh.getNeighbor(i);
      if (nb && nb->nodeAddress == resp.assignedParent && nb->rank < 254) {
        rank = (uint8_t)(nb->rank + 1);
        break;
      }
    }

    char name[16];
    snprintf(name, sizeof(name), "POLE_%02u", (unsigned)resp.assignedPoleId);
    poleStorage.setLastReqNonce(resp.nonce);
    poleStorage.saveRegistration(resp.assignedPoleId, name, resp.assignedParent, sessionToken, true, rank);
    if (resp.heartbeatIntervalSec > 0) {
      poleStorage.setHeartbeatIntervalSec(resp.heartbeatIntervalSec);
    }

    // Runtime mesh router identity update without requiring manual reboot!
    poleMesh.setNodeIdentity(resp.assignedPoleId, resp.assignedParent, rank);

    // Move to WAITING_FOR_HANDSHAKE until Gateway confirms first valid heartbeat (HB_ACK_OK)
    state = REG_CLIENT_WAITING_FOR_HANDSHAKE;
    handshakeStartMs = millis();
    lastError = REG_ERR_NONE;

    // Send immediate first authenticated heartbeat to confirm handshake with Gateway!
    poleHeartbeat.sendHeartbeat();
    Serial.printf("[REG_CLIENT] ✅ APPROVED (ID 0x%04X, Par 0x%04X, Rank %u). Awaiting first HB_ACK handshake...\n",
                  resp.assignedPoleId, resp.assignedParent, rank);
    return true;
  } else if (resp.status == REG_RESP_PENDING_APPROVAL) {
    lastAcceptedRespNonce = resp.nonce;
    lastAcceptedRespStatus = resp.status;
    lastValidRespOk = true;
    strncpy(lastRespResultStr, "PENDING_APPROVAL", sizeof(lastRespResultStr) - 1);
    state = REG_CLIENT_PENDING_APPROVAL;
    poleStorage.setSessionToken(sessionToken);
    poleStorage.setLastReqNonce(lastReqNonce);
    poleStorage.setRegistrationState(REG_CLIENT_PENDING_APPROVAL);
    lastError = REG_ERR_NONE;
    retryIntervalMs = 60000; // Stop rapid 12s requests! Back off to 60s
    Serial.println(F("[REG_CLIENT] ⏳ Gateway confirmed: PENDING_APPROVAL. Join retries halted."));
    return true;
  } else if (resp.status == REG_RESP_REJECTED_REVOKED) {
    lastAcceptedRespNonce = resp.nonce;
    lastAcceptedRespStatus = resp.status;
    lastValidRespOk = true;
    strncpy(lastRespResultStr, "REJECTED_REVOKED", sizeof(lastRespResultStr) - 1);
    state = REG_CLIENT_REVOKED_LOCKED;
    lastError = REG_ERR_REVOKED;
    firstReappearSent = false;
    poleStorage.setRevokedLocked("GATEWAY_REVOCATION_RESPONSE");
    poleActuators.emergencyShutdownAll("GATEWAY_REVOCATION_RESPONSE");
    poleActuators.setRelaysLockedDisabled(true);
    poleMesh.resetToUnassignedIdentity(myMac, true);
    Serial.println(F("[REG_CLIENT] ⛔ Gateway response: PERMANENTLY REVOKED. Relays locked OFF."));
    return false;
  } else {
    // REJECTED! Node cannot become active.
    lastAcceptedRespNonce = resp.nonce;
    lastAcceptedRespStatus = resp.status;
    lastValidRespOk = true;
    strncpy(lastRespResultStr, "REJECTED", sizeof(lastRespResultStr) - 1);
    state = REG_CLIENT_REJECTED;
    lastError = (resp.status == REG_RESP_REJECTED_CAPACITY) ? REG_ERR_CAPACITY_FULL : REG_ERR_REJECTED;
    poleStorage.setRegistrationState(REG_CLIENT_REJECTED);
    Serial.println(F("[REG_CLIENT] ⛔ Gateway response: REJECTED. Node cannot become active."));
    return false;
  }
}

bool PoleRegistrationClient::handleDetachCommand(const PktDetachCmdPayload &cmd) {
  if (state == REG_CLIENT_REVOKED_LOCKED || poleStorage.isRevokedLocked()) {
    return false;
  }
  uint32_t nowEpoch = poleTimeMgr.getCurrentEpoch();
  CommandAuthResult authRes = cmdSecurity.verifyDetachCommand(cmd, poleStorage.getAssignedPoleId(), myMac, nowEpoch);
  if (authRes != AUTH_SUCCESS) {
    Serial.printf("[SECURITY] 🚨 PKT_CMD_DETACH_POLE rejected: %s\n", commandAuthResultToString(authRes));
    return false;
  }

  uint16_t prevId = poleStorage.getAssignedPoleId();
  Serial.printf("[DETACH] 🔄 Received authenticated DETACH from Gateway (Reason: %s). Locking relays OFF.\n", cmd.reason);
  poleActuators.emergencyShutdownAll("GATEWAY_DETACHED");
  poleActuators.setRelaysLockedDisabled(true);

  // Send authenticated DETACH_ACK while routing context is intact
  PktDetachAckPayload ack;
  memset(&ack, 0, sizeof(ack));
  memcpy(ack.macAddress, myMac, 6);
  ack.poleId = prevId;
  ack.status = 0; // DETACHED_OK
  ack.timestamp = (nowEpoch >= 1700000000UL) ? nowEpoch : (millis() / 1000UL);
  if (cmdSecurity.computeDetachAckAuth(ack, ack.authTag)) {
    poleMesh.sendUplinkPacket(PKT_CMD_DETACH_ACK, (const uint8_t*)&ack, sizeof(ack), PRIO_COMMAND);
  }

  clearRegistration(false);
  return true;
}

bool PoleRegistrationClient::handleRestoreChallenge(const PktRestoreChallengePayload &pkt) {
  if (!poleStorage.isRevokedLocked() && state != REG_CLIENT_REVOKED_LOCKED &&
      state != REG_CLIENT_REAUTHORIZE_PENDING && state != REG_CLIENT_REAUTHENTICATING) {
    return false;
  }
  if (!poleRadio.isDetected()) {
    lastError = REG_ERR_RADIO_UNAVAILABLE;
    return false;
  }

#if defined(MSCB_ENFORCE_PHYSICAL_REAUTH_PIN)
  poleActuators.servicePhysicalAuthorization();
  if (!poleActuators.isLocalPhysicalAuthorized()) {
    Serial.println(F("[RESTORE] ⛔ GPIO39 physical authorization window not active; ignoring challenge."));
    return false;
  }
#endif

  uint32_t nowEpoch = poleTimeMgr.getCurrentEpoch();
  CommandAuthResult authRes = cmdSecurity.verifyRestoreChallenge(pkt, myMac, nowEpoch);
  if (authRes != AUTH_SUCCESS) {
    Serial.printf("[RESTORE] ❌ Restore challenge rejected: %s\n", commandAuthResultToString(authRes));
    lastError = (authRes == AUTH_ERR_KEY_EPOCH_MISMATCH) ? REG_ERR_KEY_EPOCH_MISMATCH :
                (authRes == AUTH_ERR_COMMAND_EXPIRED) ? REG_ERR_REPLAY_EXPIRED : REG_ERR_AUTH_FAILED;
    return false;
  }

  // Prevent replay of any previously consumed recovery token/nonce across reboots
  if (poleStorage.isRestoreChallengeConsumed(pkt.sessionToken, pkt.challengeNonce)) {
    Serial.println(F("[RESTORE] ❌ Restore challenge rejected: token/nonce already consumed (replay)."));
    lastError = REG_ERR_REPLAY_EXPIRED;
    return false;
  }

  // Validate relative challenge window when UTC epoch is synced
  if (pkt.expiryEpoch > 0 && pkt.issuedEpoch > 0 && pkt.expiryEpoch <= pkt.issuedEpoch) {
    lastError = REG_ERR_REPLAY_EXPIRED;
    return false;
  }

  activeRestoreSession = pkt.sessionToken;
  activeRestoreNonce = pkt.challengeNonce;
  activeRestoreRxMs = millis();
  activeRestoreTtlMs = (pkt.expiryEpoch > pkt.issuedEpoch && (pkt.expiryEpoch - pkt.issuedEpoch) <= 3600UL)
                           ? ((pkt.expiryEpoch - pkt.issuedEpoch) * 1000UL)
                           : 300000UL;

  state = REG_CLIENT_REAUTHORIZE_PENDING;
  lastError = REG_ERR_NONE;

  // Build and transmit signed PKT_CMD_RESTORE_ACK back along discovered/recovery path
  PktRestoreAckPayload ack;
  memset(&ack, 0, sizeof(ack));
  memcpy(ack.macAddress, myMac, 6);
  ack.previousPoleId = (pkt.previousPoleId != 0) ? pkt.previousPoleId : poleStorage.getLastRevokedPoleId();
  ack.sessionToken = pkt.sessionToken;
  ack.challengeNonce = pkt.challengeNonce;
  ack.keyEpoch = cmdSecurity.getActiveKeyEpoch();
  ack.timestamp = (nowEpoch >= 1700000000UL) ? nowEpoch : (millis() / 1000UL);
  if (!cmdSecurity.computeRestoreAckAuth(ack, ack.authTag)) {
    state = REG_CLIENT_REVOKED_LOCKED;
    lastError = REG_ERR_AUTH_KEY_UNAVAILABLE;
    return false;
  }

  if (poleMesh.sendUplinkPacket(PKT_CMD_RESTORE_ACK, (const uint8_t*)&ack, sizeof(ack), PRIO_COMMAND)) {
    state = REG_CLIENT_REAUTHENTICATING;
    Serial.printf("[RESTORE] 🔐 Challenge accepted (Nonce %lu). Sent RESTORE_ACK -> REAUTHENTICATING.\n",
                  (unsigned long)pkt.challengeNonce);
    return true;
  }

  // TX failed; stay in REAUTHORIZE_PENDING/REVOKED_LOCKED safely without clearing revoked lock
  state = REG_CLIENT_REVOKED_LOCKED;
  lastError = REG_ERR_TX_FAILED;
  return false;
}

bool PoleRegistrationClient::handleRestoreComplete(const PktRestoreCompletePayload &pkt) {
  if (state != REG_CLIENT_REAUTHENTICATING && state != REG_CLIENT_REAUTHORIZE_PENDING) {
    Serial.println(F("[RESTORE] ❌ Ignoring RESTORE_COMPLETE: no active re-authorization challenge."));
    return false;
  }
  if (activeRestoreSession == 0 || activeRestoreNonce == 0 ||
      pkt.sessionToken != activeRestoreSession || pkt.challengeNonce != activeRestoreNonce) {
    Serial.println(F("[RESTORE] ❌ RESTORE_COMPLETE rejected: session/nonce mismatch."));
    lastError = REG_ERR_NONCE_MISMATCH;
    return false;
  }
  if (poleStorage.isRestoreChallengeConsumed(pkt.sessionToken, pkt.challengeNonce)) {
    Serial.println(F("[RESTORE] ❌ RESTORE_COMPLETE rejected: replay of consumed challenge."));
    lastError = REG_ERR_REPLAY_EXPIRED;
    return false;
  }
  if ((uint32_t)(millis() - activeRestoreRxMs) > activeRestoreTtlMs) {
    Serial.println(F("[RESTORE] ❌ RESTORE_COMPLETE rejected: local recovery challenge expired."));
    activeRestoreSession = 0;
    activeRestoreNonce = 0;
    state = REG_CLIENT_REVOKED_LOCKED;
    lastError = REG_ERR_REPLAY_EXPIRED;
    return false;
  }

  CommandAuthResult authRes = cmdSecurity.verifyRestoreComplete(pkt, myMac);
  if (authRes != AUTH_SUCCESS || pkt.status != 0) {
    Serial.printf("[RESTORE] ❌ RESTORE_COMPLETE rejected: %s (status=%u)\n",
                  commandAuthResultToString(authRes), (unsigned)pkt.status);
    lastError = (authRes == AUTH_ERR_KEY_EPOCH_MISMATCH) ? REG_ERR_KEY_EPOCH_MISMATCH : REG_ERR_AUTH_FAILED;
    return false;
  }

  // Persist one-time challenge consumption FIRST so replay across reboot is impossible
  poleStorage.markRestoreChallengeConsumed(pkt.sessionToken, pkt.challengeNonce);

  // Enforce relays safely OFF & keep production interlock enabled
  poleActuators.emergencyShutdownAll("RESTORE_UNLOCK_RESET");
  poleActuators.setRelaysLockedDisabled(true);

  // Clear local revocation lock and restart clean fresh discovery & registration flow
  poleStorage.clearRevokedLock();
  activeRestoreSession = 0;
  activeRestoreNonce = 0;
  activeRestoreRxMs = 0;
  haltedPermanentError = false;
  firstReappearSent = false;
  lastError = REG_ERR_NONE;
  retryIntervalMs = 12000;
  lastAcceptedRespNonce = 0;
  lastAcceptedRespStatus = 0xFF;
  lastReqNonce = 0;
  clearPendingNonceRing();
  sessionStartMs = 0;
  handshakeStartMs = 0;
  hasPendingSession = false;
  sessionToken = generateSessionToken();
  poleMesh.resetToUnassignedIdentity(myMac, false);
  state = REG_CLIENT_UNREGISTERED;
  lastDiscoveryMs = millis();
  lastRequestMs = millis();

  Serial.println(F("[RESTORE] 🔓 Authenticated RESTORE_COMPLETE verified! Revoked lock cleared (relays LOCKED OFF). Restarting fresh registration."));
  return true;
}

void PoleRegistrationClient::service() {
  uint32_t now = millis();

  // Keep local radio health synchronized without busy-looping
  if (!poleRadio.isDetected()) {
    if (state != REG_CLIENT_REGISTERED && state != REG_CLIENT_REJECTED &&
        state != REG_CLIENT_REVOKED_LOCKED) {
      lastError = REG_ERR_RADIO_UNAVAILABLE;
      state = REG_CLIENT_RADIO_UNAVAILABLE;
    }
    poleRadio.reinitIfUnavailable(5000UL);
    return;
  } else if (state == REG_CLIENT_RADIO_UNAVAILABLE || state == REG_CLIENT_RADIO_INITIALIZING) {
    Serial.println(F("[REG_CLIENT] ✅ LoRa radio recovered. Resuming parent discovery."));
    state = REG_CLIENT_UNREGISTERED;
    lastError = REG_ERR_NONE;
    lastDiscoveryMs = now;
  }

  if (state == REG_CLIENT_REGISTERED || state == REG_CLIENT_REJECTED) {
    return;
  }

  // Handle permanent fail-closed errors without spinning every loop
  if (haltedPermanentError) {
    if (cmdSecurity.isKeyProvisioned() && mscbIsValidMac(myMac, true)) {
      haltedPermanentError = false;
      state = REG_CLIENT_UNREGISTERED;
      lastError = REG_ERR_NONE;
    } else {
      return;
    }
  }

  if (state == REG_CLIENT_REAUTHORIZE_PENDING || state == REG_CLIENT_REAUTHENTICATING) {
    if (activeRestoreRxMs != 0 && (uint32_t)(now - activeRestoreRxMs) > activeRestoreTtlMs) {
      Serial.println(F("[RESTORE] ⏳ Recovery challenge window timed out. Returning to REVOKED_LOCKED."));
      activeRestoreSession = 0;
      activeRestoreNonce = 0;
      state = REG_CLIENT_REVOKED_LOCKED;
      lastError = REG_ERR_TIMEOUT;
    }
    return;
  }

  if (state == REG_CLIENT_REVOKED_LOCKED) {
    // Allow recovery parent discovery so multi-hop revoked poles can locate a healthy neighbor relay
    if (poleMesh.getNeighborCount() > 0 && poleMesh.getPrimaryParent() == 0) {
      poleMesh.selectBestParents();
    }
    uint32_t reappearInterval = firstReappearSent ? 60000UL : 3000UL;
    uint32_t refMs = firstReappearSent ? lastRequestMs : lastDiscoveryMs;
    if ((uint32_t)(now - refMs) >= reappearInterval) {
      lastRequestMs = now;
      firstReappearSent = true;
      if (!cmdSecurity.isKeyProvisioned()) return;

      PktRevokedReappearPayload alert;
      memset(&alert, 0, sizeof(alert));
      memcpy(alert.macAddress, myMac, 6);
      uint16_t prevId = poleStorage.getLastRevokedPoleId();
      if (prevId == 0) prevId = poleStorage.getAssignedPoleId();
      alert.previousPoleId = prevId;
      alert.uptimeSec = now / 1000UL;
      uint32_t ep = poleTimeMgr.getCurrentEpoch();
      alert.timestamp = (ep >= 1700000000UL) ? ep : (now / 1000UL);
      alert.candidateParent = poleMesh.getPrimaryParent();
      if (sessionToken == 0) sessionToken = generateSessionToken();
      alert.sessionToken = sessionToken;
      reqNonceCounter++;
      if (reqNonceCounter == 0) reqNonceCounter = 1;
      alert.seqNonce = reqNonceCounter;
      alert.keyEpoch = cmdSecurity.getActiveKeyEpoch();
      if (cmdSecurity.computeRevokedReappearAuth(alert, alert.authTag)) {
        poleMesh.sendUplinkPacket(PKT_ALERT_REVOKED_REAPPEAR, (const uint8_t*)&alert, sizeof(PktRevokedReappearPayload), PRIO_COMMAND);
        Serial.println(F("[REG_CLIENT] 📢 Sent authenticated Revoked Pole Reappearance Alert to Gateway."));
      }
    }
    return;
  }

  if (state == REG_CLIENT_WAITING_FOR_HANDSHAKE || state == REG_CLIENT_APPROVAL_RECEIVED) {
    // Heartbeat sender handles 5s handshake retries; do not re-send JOIN while handshake in progress
    return;
  }

  if (state == REG_CLIENT_UNREGISTERED) {
    beginDiscovery();
    if (state == REG_CLIENT_DISCOVERING_PARENT || state == REG_CLIENT_RADIO_UNAVAILABLE ||
        state == REG_CLIENT_REGISTRATION_ERROR) {
      return;
    }
  }

  if (state == REG_CLIENT_DISCOVERING_PARENT) {
    if (poleMesh.getNeighborCount() > 0 || (uint32_t)(now - lastDiscoveryMs) >= 3000UL) {
      poleMesh.selectBestParents();
      state = REG_CLIENT_READY_TO_REQUEST;
      triggerRegistrationRequest();
    }
    return;
  }

  if (state == REG_CLIENT_REQUEST_TRANSMITTED) {
    state = REG_CLIENT_WAITING_FOR_GATEWAY;
    return;
  }

  // If in PENDING_APPROVAL, do not spam! Check with 60s backoff interval
  uint32_t effectiveInterval = (state == REG_CLIENT_PENDING_APPROVAL) ? 60000UL : retryIntervalMs;
  if ((uint32_t)(now - lastRequestMs) >= effectiveInterval) {
    if (state == REG_CLIENT_WAITING_FOR_GATEWAY) {
      lastError = REG_ERR_TIMEOUT;
      if (retryIntervalMs < 60000) {
        uint32_t nextInt = ((uint32_t)retryIntervalMs * 3UL) / 2UL;
        retryIntervalMs = (nextInt > 60000UL) ? 60000 : (uint16_t)nextInt;
      }
    }
    triggerRegistrationRequest();
  }
}
