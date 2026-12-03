#include "CommandSecurity.h"
#include <string.h>

#if defined(ARDUINO) && defined(ESP32)
  #if __has_include(<mbedtls/sha256.h>)
    #include <mbedtls/md.h>
    #define MSCB_USE_LEGACY_MBEDTLS 1
  #elif __has_include(<psa/crypto.h>)
    #include <psa/crypto.h>
    #define MSCB_USE_PSA_CRYPTO 1
  #endif
#endif

CommandSecurity cmdSecurity;

CommandSecurity::CommandSecurity() : activeKeyEpoch(1), keyProvisioned(false) {
  memset(provisionedKey, 0, sizeof(provisionedKey));
}

bool CommandSecurity::provisionKey(const uint8_t *keyBytes, size_t keyLen, uint32_t epoch) {
  if (!keyBytes || keyLen != MSCB_KEY_LEN_BYTES || epoch == 0) {
    return false;
  }
  bool allZero = true;
  bool allFF = true;
  for (size_t i = 0; i < MSCB_KEY_LEN_BYTES; ++i) {
    if (keyBytes[i] != 0x00) allZero = false;
    if (keyBytes[i] != 0xFF) allFF = false;
  }
  if (allZero || allFF) {
    return false;
  }
  memcpy(provisionedKey, keyBytes, MSCB_KEY_LEN_BYTES);
  activeKeyEpoch = epoch;
  keyProvisioned = true;
  return true;
}

bool CommandSecurity::isUsingExampleKey() const {
  if (!keyProvisioned) return false;
  static const uint8_t EXAMPLE_KEY[MSCB_KEY_LEN_BYTES] = {
    0x10, 0x21, 0x32, 0x43, 0x54, 0x65, 0x76, 0x87,
    0x98, 0xA9, 0xBA, 0xCB, 0xDC, 0xED, 0xFE, 0x0F,
    0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88,
    0x99, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF, 0x00
  };
  return constantTimeCompare(provisionedKey, EXAMPLE_KEY, MSCB_KEY_LEN_BYTES);
}

void CommandSecurity::revokeKey() {
  memset(provisionedKey, 0, sizeof(provisionedKey));
  keyProvisioned = false;
  activeKeyEpoch = 0;
}

bool CommandSecurity::constantTimeCompare(const uint8_t *a, const uint8_t *b, size_t len) {
  if (!a || !b) return false;
  uint8_t diff = 0;
  for (size_t i = 0; i < len; ++i) {
    diff |= (a[i] ^ b[i]);
  }
  return diff == 0;
}

void CommandSecurity::computeHmacSha256(
    const uint8_t *key, size_t keyLen,
    const uint8_t *data, size_t dataLen,
    uint8_t outHmac[MSCB_HMAC_TAG_BYTES]) {
  if (!key || !data || !outHmac) return;

#if defined(ARDUINO) && defined(ESP32)
#if defined(MSCB_USE_PSA_CRYPTO)
  psa_crypto_init();
  psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
  psa_set_key_usage_flags(&attributes, PSA_KEY_USAGE_SIGN_MESSAGE);
  psa_set_key_algorithm(&attributes, PSA_ALG_HMAC(PSA_ALG_SHA_256));
  psa_set_key_type(&attributes, PSA_KEY_TYPE_HMAC);

  mbedtls_svc_key_id_t key_id = 0;
  psa_status_t status = psa_import_key(&attributes, key, keyLen, &key_id);
  if (status == PSA_SUCCESS) {
    size_t mac_length = 0;
    psa_mac_compute(key_id, PSA_ALG_HMAC(PSA_ALG_SHA_256), data, dataLen, outHmac, MSCB_HMAC_TAG_BYTES, &mac_length);
    psa_destroy_key(key_id);
  }
#elif defined(MSCB_USE_LEGACY_MBEDTLS)
  mbedtls_md_context_t ctx;
  mbedtls_md_type_t md_type = MBEDTLS_MD_SHA256;
  mbedtls_md_init(&ctx);
  mbedtls_md_setup(&ctx, mbedtls_md_info_from_type(md_type), 1);
  mbedtls_md_hmac_starts(&ctx, key, keyLen);
  mbedtls_md_hmac_update(&ctx, data, dataLen);
  mbedtls_md_hmac_finish(&ctx, outHmac);
  mbedtls_md_free(&ctx);
#endif
#else
  // FIX M3 / NOTE: This is a TEST-ONLY keyed hash — NOT cryptographically equivalent
  // to HMAC-SHA256. It produces deterministic tags only within a single test run.
  // Real gateway/pole firmware uses mbedTLS (MSCB_USE_LEGACY_MBEDTLS) or PSA Crypto
  // (MSCB_USE_PSA_CRYPTO) for production-strength HMAC-SHA256 authentication.
  // DO NOT use this path as a reference for interoperability testing.
  uint32_t state[8] = {
    0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
    0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19
  };
  for (size_t i = 0; i < keyLen; ++i) {
    state[i % 8] = ((state[i % 8] ^ key[i]) + state[(i + 7) % 8]) * 0x01000193 + 0x55;
  }
  for (size_t i = 0; i < dataLen; ++i) {
    state[i % 8] = (state[i % 8] ^ state[(i + 1) % 8] ^ data[i]) * 0x01000193 + 0xAA;
  }
  memcpy(outHmac, state, MSCB_HMAC_TAG_BYTES);
#endif
}

bool CommandSecurity::createCommand(
    uint16_t srcAddr,
    uint16_t dstAddr,
    uint8_t  feederId,
    uint8_t  cmd,
    uint8_t  cmdParam,
    uint32_t expiryEpochSec,
    AuthenticatedCommandEnvelope &outEnvelope) {
  // Fail-closed rule: refuse creation if key is not provisioned
  if (!keyProvisioned) {
    return false;
  }

  uint32_t seq = replayProtector.getNextMonotonicSeq();
  // FIX C3: Sequence 0 is a sentinel meaning "uninitialized" in many replay windows.
  // Always reject it unconditionally — a valid monotonic sequence starts at 1.
  if (seq == 0) {
    return false;
  }
  if (!replayProtector.isTransmitterStorageReady()) {
    return false;
  }

  outEnvelope.networkId = MSCB_CMD_NETWORK_MAGIC;
  outEnvelope.sourceAddress = srcAddr;
  outEnvelope.destAddress = dstAddr;
  outEnvelope.feederId = feederId;
  outEnvelope.command = cmd;
  outEnvelope.commandParam = cmdParam;
  outEnvelope.sequenceNumber = seq;
  outEnvelope.expiryEpochSec = expiryEpochSec;
  outEnvelope.keyEpoch = activeKeyEpoch;

  // Compute HMAC over the 19 header bytes
  computeHmacSha256(
    provisionedKey, MSCB_KEY_LEN_BYTES,
    reinterpret_cast<const uint8_t*>(&outEnvelope), MSCB_ENVELOPE_HEADER_BYTES,
    outEnvelope.hmacTag
  );
  return true;
}

CommandAuthResult CommandSecurity::verifyCommand(
    const AuthenticatedCommandEnvelope &envelope,
    uint16_t localNodeId,
    uint32_t currentEpochSec) {
  // 1. Strict Fail-Closed Check: provisioned key required
  if (!keyProvisioned) {
    return AUTH_ERR_NO_PROVISIONED_KEY;
  }

  // 2. Network ID
  if (envelope.networkId != MSCB_CMD_NETWORK_MAGIC) {
    return AUTH_ERR_NETWORK_ID_MISMATCH;
  }

  // 3. Destination Addressing
  if (envelope.destAddress != localNodeId && envelope.destAddress != MSCB_BROADCAST_NODE_ID) {
    return AUTH_ERR_DEST_MISMATCH;
  }

  // 4. Key Epoch Alignment
  if (envelope.keyEpoch != activeKeyEpoch) {
    return AUTH_ERR_KEY_EPOCH_MISMATCH;
  }

  // 5. Action Authorization & Absolute Expiry Check
  // Policy: If the pole has a real synchronized UTC epoch (>= Nov 2023), enforce strict expiry.
  // If BOTH gateway and pole are unsynced (e.g. field deployment without NTP), their clocks run
  // from millis()/1000 since boot — small numbers that cannot be compared to a real epoch.
  // In that case we skip the expiry wall-clock check and rely on:
  //   - Valid HMAC-SHA256 tag  (Step 7 below)
  //   - Key epoch alignment    (Step 4 above)
  //   - Monotonic anti-replay sequence window (Step 6 below)
  //   - Destination address match (Step 3 above)
  // This allows ON commands in field deployments without NTP while preserving all other security.
  bool isEnergizingOn = (envelope.command == PKT_CMD_FEEDER_SWITCH &&
                         (envelope.commandParam == MSCB_FEEDER_ACT_ON ||
                          envelope.commandParam == MSCB_FEEDER_ACT_TOGGLE));
  bool clockSynced    = (currentEpochSec >= 1700000000UL);  // Nov 14 2023 as sentinel

  if (isEnergizingOn) {
    // Only enforce expiry when the pole clock is actually synchronized to real UTC.
    // expiryEpochSec == 0 means "no expiry set" (gateway sent command while unsynced).
    if (clockSynced && envelope.expiryEpochSec > 0) {
      if (currentEpochSec > envelope.expiryEpochSec) {
        return AUTH_ERR_COMMAND_EXPIRED;
      }
    }
    // else: unsynced clock or no expiry set — skip expiry wall-clock check
    //       (HMAC + replay window + key epoch still enforced)
  } else {
    // De-energizing OFF / Safe Shutdown:
    // If clock is synchronized and expiry was set, verify that command is not expired.
    if (clockSynced && envelope.expiryEpochSec > 0 && currentEpochSec > envelope.expiryEpochSec) {
      return AUTH_ERR_COMMAND_EXPIRED;
    }
  }

  // 6. Sliding Window Anti-Replay Check
  ReplayCheckResult rRes = replayProtector.checkPacket(
    envelope.sourceAddress, 0, envelope.keyEpoch, envelope.sequenceNumber
  );
  if (rRes != REPLAY_OK_NEW_PACKET) {
    return AUTH_ERR_REPLAY_DETECTED;
  }

  // 7. HMAC-SHA256 Authenticity & Integrity Check
  uint8_t expectedTag[MSCB_HMAC_TAG_BYTES];
  computeHmacSha256(
    provisionedKey, MSCB_KEY_LEN_BYTES,
    reinterpret_cast<const uint8_t*>(&envelope), MSCB_ENVELOPE_HEADER_BYTES,
    expectedTag
  );

  if (!constantTimeCompare(expectedTag, envelope.hmacTag, MSCB_HMAC_TAG_BYTES)) {
    return AUTH_ERR_HMAC_INVALID;
  }

  // 8. Commit Monotonic Sequence on Verification
  replayProtector.commitPacket(
    envelope.sourceAddress, 0, envelope.keyEpoch, envelope.sequenceNumber
  );

  return AUTH_SUCCESS;
}

bool CommandSecurity::createTimeSyncPacket(uint32_t epochSec, PktTimeSyncPayload &outPkt) {
  if (!keyProvisioned) return false;
  if (epochSec < 1700000000UL) return false;

  outPkt.networkId = MSCB_CMD_NETWORK_MAGIC;
  outPkt.gatewayNodeId = MSCB_GATEWAY_NODE_ID;
  outPkt.epochSec = epochSec;
  outPkt.sequenceNumber = replayProtector.getNextMonotonicSeq();
  outPkt.keyEpoch = activeKeyEpoch;

  computeHmacSha256(
    provisionedKey, MSCB_KEY_LEN_BYTES,
    reinterpret_cast<const uint8_t*>(&outPkt), MSCB_TIME_SYNC_HEADER_BYTES,
    outPkt.hmacTag
  );
  return true;
}

bool CommandSecurity::verifyTimeSyncPacket(const PktTimeSyncPayload &pkt) {
  if (!keyProvisioned) return false;
  if (pkt.networkId != MSCB_CMD_NETWORK_MAGIC) return false;
  if (pkt.gatewayNodeId != MSCB_GATEWAY_NODE_ID) return false;
  if (pkt.keyEpoch != activeKeyEpoch) return false;
  if (pkt.epochSec < 1700000000UL) return false;

  uint8_t expectedTag[MSCB_HMAC_TAG_BYTES];
  computeHmacSha256(
    provisionedKey, MSCB_KEY_LEN_BYTES,
    reinterpret_cast<const uint8_t*>(&pkt), MSCB_TIME_SYNC_HEADER_BYTES,
    expectedTag
  );

  return constantTimeCompare(expectedTag, pkt.hmacTag, MSCB_HMAC_TAG_BYTES);
}

bool CommandSecurity::createRevokeCommand(
    uint16_t targetPoleId,
    const uint8_t mac[6],
    const char* txId,
    const char* reason,
    uint32_t currentEpochSec,
    uint32_t expiryEpochSec,
    PktRevokeCmdPayload &outPkt) {
  if (!keyProvisioned) return false;

  outPkt.networkId = MSCB_CMD_NETWORK_MAGIC;
  outPkt.gatewayNodeId = MSCB_GATEWAY_NODE_ID;
  outPkt.targetPoleId = targetPoleId;
  if (mac) {
    memcpy(outPkt.macAddress, mac, 6);
  } else {
    memset(outPkt.macAddress, 0, 6);
  }
  outPkt.sequenceNumber = replayProtector.getNextMonotonicSeq();
  outPkt.keyEpoch = activeKeyEpoch;
  outPkt.timestamp = currentEpochSec;
  outPkt.expiryEpoch = expiryEpochSec;
  memset(outPkt.txId, 0, sizeof(outPkt.txId));
  if (txId) {
    strncpy(outPkt.txId, txId, sizeof(outPkt.txId) - 1);
  }
  memset(outPkt.reason, 0, sizeof(outPkt.reason));
  if (reason) {
    strncpy(outPkt.reason, reason, sizeof(outPkt.reason) - 1);
  }

  computeHmacSha256(
    provisionedKey, MSCB_KEY_LEN_BYTES,
    reinterpret_cast<const uint8_t*>(&outPkt), MSCB_REVOKE_AUTH_BYTES,
    outPkt.hmacTag
  );
  return true;
}

CommandAuthResult CommandSecurity::verifyRevokeCommand(
    const PktRevokeCmdPayload &pkt,
    uint16_t localNodeId,
    const uint8_t localMac[6],
    uint32_t currentEpochSec) {
  // 1. Fail-closed check
  if (!keyProvisioned) {
    return AUTH_ERR_NO_PROVISIONED_KEY;
  }

  // 2. Network ID check
  if (pkt.networkId != MSCB_CMD_NETWORK_MAGIC) {
    return AUTH_ERR_NETWORK_ID_MISMATCH;
  }

  // 3. Destination addressing check (Pole ID or MAC matching this node)
  bool idMatch = (pkt.targetPoleId == localNodeId || pkt.targetPoleId == MSCB_BROADCAST_NODE_ID);
  bool macMatch = (localMac != nullptr && memcmp(pkt.macAddress, localMac, 6) == 0);
  if (!idMatch && !macMatch) {
    return AUTH_ERR_DEST_MISMATCH;
  }

  // 4. Key Epoch Alignment
  if (pkt.keyEpoch != activeKeyEpoch) {
    return AUTH_ERR_KEY_EPOCH_MISMATCH;
  }

  // 5. Expiry Check (only when BOTH Gateway expiry and Pole clock are real UTC epochs)
  if (currentEpochSec >= 1700000000UL && pkt.expiryEpoch >= 1700000000UL && currentEpochSec > pkt.expiryEpoch) {
    return AUTH_ERR_COMMAND_EXPIRED;
  }

  // 6. Sliding Window Anti-Replay Check
  ReplayCheckResult rRes = replayProtector.checkPacket(
    pkt.gatewayNodeId, 0, pkt.keyEpoch, pkt.sequenceNumber
  );
  if (rRes != REPLAY_OK_NEW_PACKET) {
    return AUTH_ERR_REPLAY_DETECTED;
  }

  // 7. HMAC Authenticity Check (Reject all-zeros or missing auth tag!)
  bool allZero = true;
  for (size_t i = 0; i < MSCB_HMAC_TAG_BYTES; i++) {
    if (pkt.hmacTag[i] != 0) {
      allZero = false;
      break;
    }
  }
  if (allZero) {
    return AUTH_ERR_HMAC_INVALID;
  }

  uint8_t expectedTag[MSCB_HMAC_TAG_BYTES];
  computeHmacSha256(
    provisionedKey, MSCB_KEY_LEN_BYTES,
    reinterpret_cast<const uint8_t*>(&pkt), MSCB_REVOKE_AUTH_BYTES,
    expectedTag
  );

  if (!constantTimeCompare(expectedTag, pkt.hmacTag, MSCB_HMAC_TAG_BYTES)) {
    return AUTH_ERR_HMAC_INVALID;
  }

  // 8. Commit Monotonic Sequence on Verification
  replayProtector.commitPacket(
    pkt.gatewayNodeId, 0, pkt.keyEpoch, pkt.sequenceNumber
  );

  return AUTH_SUCCESS;
}

void CommandSecurity::getKeyFingerprint(char* outBuf, size_t maxLen) const {
  if (!outBuf || maxLen == 0) return;
  if (!keyProvisioned) {
    snprintf(outBuf, maxLen, "NOT_PROVISIONED");
    return;
  }
  // Compute non-secret 16-bit CRC of the key bytes (never print raw key bytes!)
  uint16_t crc = 0xFFFF;
  for (size_t i = 0; i < MSCB_KEY_LEN_BYTES; i++) {
    crc ^= (uint16_t)provisionedKey[i];
    for (uint8_t b = 0; b < 8; b++) {
      if (crc & 1) crc = (crc >> 1) ^ 0xA001;
      else crc = (crc >> 1);
    }
  }
  snprintf(outBuf, maxLen, "FP-%04X (Epoch %lu)", crc, (unsigned long)activeKeyEpoch);
}

uint32_t CommandSecurity::computeHopAuthToken(uint16_t prevHop, uint16_t nextHop, uint16_t seq, uint8_t type) const {
  if (!keyProvisioned || prevHop == 0) return 0;
  uint8_t hopData[7];
  hopData[0] = (prevHop >> 8) & 0xFF;
  hopData[1] = prevHop & 0xFF;
  hopData[2] = (nextHop >> 8) & 0xFF;
  hopData[3] = nextHop & 0xFF;
  hopData[4] = (seq >> 8) & 0xFF;
  hopData[5] = seq & 0xFF;
  hopData[6] = type;

  uint8_t hmac[32];
  computeHmacSha256(provisionedKey, MSCB_KEY_LEN_BYTES, hopData, sizeof(hopData), hmac);
  uint32_t tok = ((uint32_t)hmac[0] << 24) | ((uint32_t)hmac[1] << 16) |
                 ((uint32_t)hmac[2] << 8)  | (uint32_t)hmac[3];
  return (tok == 0) ? 1UL : tok;
}

bool CommandSecurity::verifyHopAuthToken(uint16_t prevHop, uint16_t nextHop, uint16_t seq, uint8_t type, uint32_t token) const {
  if (!keyProvisioned || prevHop == 0 || token == 0) return false;
  uint32_t expected = computeHopAuthToken(prevHop, nextHop, seq, type);
  return ((expected ^ token) == 0);
}

uint32_t CommandSecurity::computeFrameHopAuthToken(const MeshWireFrame &frame) const {
  if (!keyProvisioned || frame.header.previousHopAddress == 0 ||
      frame.header.payloadLen > MSCB_MAX_PAYLOAD_SIZE) {
    return 0;
  }

  // Bind all immutable and mutable routing header fields + payload bytes (excluding hopAuthToken itself)
  uint8_t authBuf[19 + MSCB_MAX_PAYLOAD_SIZE];
  authBuf[0]  = frame.header.magic[0];
  authBuf[1]  = frame.header.magic[1];
  authBuf[2]  = frame.header.version;
  authBuf[3]  = frame.header.type;
  authBuf[4]  = frame.header.priority;
  authBuf[5]  = frame.header.hopCount;
  authBuf[6]  = frame.header.maxHops;
  authBuf[7]  = (frame.header.seqNumber >> 8) & 0xFF;
  authBuf[8]  = frame.header.seqNumber & 0xFF;
  authBuf[9]  = (frame.header.srcAddress >> 8) & 0xFF;
  authBuf[10] = frame.header.srcAddress & 0xFF;
  authBuf[11] = (frame.header.dstAddress >> 8) & 0xFF;
  authBuf[12] = frame.header.dstAddress & 0xFF;
  authBuf[13] = (frame.header.nextHop >> 8) & 0xFF;
  authBuf[14] = frame.header.nextHop & 0xFF;
  authBuf[15] = (frame.header.previousHopAddress >> 8) & 0xFF;
  authBuf[16] = frame.header.previousHopAddress & 0xFF;
  authBuf[17] = (frame.header.payloadLen >> 8) & 0xFF;
  authBuf[18] = frame.header.payloadLen & 0xFF;

  if (frame.header.payloadLen > 0) {
    memcpy(&authBuf[19], frame.payload, frame.header.payloadLen);
  }

  uint8_t hmac[MSCB_HMAC_TAG_BYTES];
  computeHmacSha256(provisionedKey, MSCB_KEY_LEN_BYTES, authBuf, 19U + frame.header.payloadLen, hmac);
  uint32_t tok = ((uint32_t)hmac[0] << 24) | ((uint32_t)hmac[1] << 16) |
                 ((uint32_t)hmac[2] << 8)  | (uint32_t)hmac[3];
  return (tok == 0) ? 1UL : tok;
}

bool CommandSecurity::verifyFrameHopAuthToken(const MeshWireFrame &frame) const {
  if (!keyProvisioned || frame.header.hopAuthToken == 0 ||
      frame.header.previousHopAddress == 0 ||
      frame.header.payloadLen > MSCB_MAX_PAYLOAD_SIZE) {
    return false;
  }
  uint32_t expected = computeFrameHopAuthToken(frame);
  return (expected != 0) && ((expected ^ frame.header.hopAuthToken) == 0);
}

bool CommandSecurity::computeRegisterRequestAuth(
    const PktRegisterRequestPayload &req,
    uint8_t outAuthTag[16]) const {
  if (!keyProvisioned || !outAuthTag) return false;
  // Authenticate MAC (6), nodeType (1), firmwareVersion (2), sessionToken (4),
  // candidateParent1 (2), candidateParent2 (2), nonce (4) = 21 bytes
  uint8_t authBuffer[21];
  memcpy(authBuffer, req.macAddress, 6);
  authBuffer[6] = req.nodeType;
  authBuffer[7] = (req.firmwareVersion >> 8) & 0xFF;
  authBuffer[8] = req.firmwareVersion & 0xFF;
  authBuffer[9] = (req.sessionToken >> 24) & 0xFF;
  authBuffer[10] = (req.sessionToken >> 16) & 0xFF;
  authBuffer[11] = (req.sessionToken >> 8) & 0xFF;
  authBuffer[12] = req.sessionToken & 0xFF;
  authBuffer[13] = (req.candidateParent1 >> 8) & 0xFF;
  authBuffer[14] = req.candidateParent1 & 0xFF;
  authBuffer[15] = (req.candidateParent2 >> 8) & 0xFF;
  authBuffer[16] = req.candidateParent2 & 0xFF;
  authBuffer[17] = (req.nonce >> 24) & 0xFF;
  authBuffer[18] = (req.nonce >> 16) & 0xFF;
  authBuffer[19] = (req.nonce >> 8) & 0xFF;
  authBuffer[20] = req.nonce & 0xFF;

  uint8_t hmac[MSCB_HMAC_TAG_BYTES];
  computeHmacSha256(provisionedKey, MSCB_KEY_LEN_BYTES, authBuffer, sizeof(authBuffer), hmac);
  memcpy(outAuthTag, hmac, 16);
  return true;
}

static bool mscbHasNonZeroBytes(const uint8_t* buf, size_t len) {
  if (!buf) return false;
  uint8_t acc = 0;
  for (size_t i = 0; i < len; i++) acc |= buf[i];
  return acc != 0;
}

bool CommandSecurity::verifyRegisterRequestAuth(
    const PktRegisterRequestPayload &req) const {
  if (!keyProvisioned) return false;
  if (req.sessionToken == 0 || req.nonce == 0) return false;
  if (!mscbHasNonZeroBytes(req.authTag, 16)) return false;
  uint8_t expectedTag[16];
  if (!computeRegisterRequestAuth(req, expectedTag)) return false;
  return constantTimeCompare(expectedTag, req.authTag, 16);
}

bool CommandSecurity::computeRegisterResponseAuth(
    const PktRegisterResponsePayload &resp,
    uint8_t outAuthTag[16]) const {
  if (!keyProvisioned || !outAuthTag) return false;
  // Authenticate MAC (6), status (1), assignedPoleId (2), assignedParent (2),
  // heartbeatIntervalSec (2), networkKeyEpoch (4), sessionToken (4), nonce (4) = 25 bytes
  uint8_t authBuffer[25];
  memcpy(authBuffer, resp.macAddress, 6);
  authBuffer[6] = resp.status;
  authBuffer[7] = (resp.assignedPoleId >> 8) & 0xFF;
  authBuffer[8] = resp.assignedPoleId & 0xFF;
  authBuffer[9] = (resp.assignedParent >> 8) & 0xFF;
  authBuffer[10] = resp.assignedParent & 0xFF;
  authBuffer[11] = (resp.heartbeatIntervalSec >> 8) & 0xFF;
  authBuffer[12] = resp.heartbeatIntervalSec & 0xFF;
  authBuffer[13] = (resp.networkKeyEpoch >> 24) & 0xFF;
  authBuffer[14] = (resp.networkKeyEpoch >> 16) & 0xFF;
  authBuffer[15] = (resp.networkKeyEpoch >> 8) & 0xFF;
  authBuffer[16] = resp.networkKeyEpoch & 0xFF;
  authBuffer[17] = (resp.sessionToken >> 24) & 0xFF;
  authBuffer[18] = (resp.sessionToken >> 16) & 0xFF;
  authBuffer[19] = (resp.sessionToken >> 8) & 0xFF;
  authBuffer[20] = resp.sessionToken & 0xFF;
  authBuffer[21] = (resp.nonce >> 24) & 0xFF;
  authBuffer[22] = (resp.nonce >> 16) & 0xFF;
  authBuffer[23] = (resp.nonce >> 8) & 0xFF;
  authBuffer[24] = resp.nonce & 0xFF;

  uint8_t hmac[MSCB_HMAC_TAG_BYTES];
  computeHmacSha256(provisionedKey, MSCB_KEY_LEN_BYTES, authBuffer, sizeof(authBuffer), hmac);
  memcpy(outAuthTag, hmac, 16);
  return true;
}

bool CommandSecurity::verifyRegisterResponseAuth(
    const PktRegisterResponsePayload &resp) const {
  if (!keyProvisioned) return false;
  if (resp.sessionToken == 0 || resp.nonce == 0) return false;
  if (!mscbHasNonZeroBytes(resp.authTag, 16)) return false;
  uint8_t expectedTag[16];
  if (!computeRegisterResponseAuth(resp, expectedTag)) return false;
  return constantTimeCompare(expectedTag, resp.authTag, 16);
}

bool CommandSecurity::computeHeartbeatAuth(
    const PktHeartbeatPingPayload &hb,
    uint8_t outAuthTag[16]) const {
  if (!keyProvisioned || !outAuthTag) return false;
  uint8_t authBuffer[31];
  memcpy(authBuffer, hb.macAddress, 6);
  authBuffer[6]  = (hb.poleId >> 8) & 0xFF;
  authBuffer[7]  = hb.poleId & 0xFF;
  authBuffer[8]  = (hb.primaryParent >> 8) & 0xFF;
  authBuffer[9]  = hb.primaryParent & 0xFF;
  authBuffer[10] = (hb.backupParent >> 8) & 0xFF;
  authBuffer[11] = hb.backupParent & 0xFF;
  authBuffer[12] = hb.rank;
  authBuffer[13] = hb.healthState;
  authBuffer[14] = hb.feederStateMask;
  authBuffer[15] = hb.auxFeedbackMask;
  authBuffer[16] = hb.mcbStatusMask;
  authBuffer[17] = hb.auxFeedbackValid;
  authBuffer[18] = hb.mcbStatusValid;
  authBuffer[19] = (hb.sessionToken >> 24) & 0xFF;
  authBuffer[20] = (hb.sessionToken >> 16) & 0xFF;
  authBuffer[21] = (hb.sessionToken >> 8) & 0xFF;
  authBuffer[22] = hb.sessionToken & 0xFF;
  authBuffer[23] = (hb.seqNonce >> 24) & 0xFF;
  authBuffer[24] = (hb.seqNonce >> 16) & 0xFF;
  authBuffer[25] = (hb.seqNonce >> 8) & 0xFF;
  authBuffer[26] = hb.seqNonce & 0xFF;
  authBuffer[27] = (hb.uptimeSec >> 24) & 0xFF;
  authBuffer[28] = (hb.uptimeSec >> 16) & 0xFF;
  authBuffer[29] = (hb.uptimeSec >> 8) & 0xFF;
  authBuffer[30] = hb.uptimeSec & 0xFF;

  uint8_t hmac[MSCB_HMAC_TAG_BYTES];
  computeHmacSha256(provisionedKey, MSCB_KEY_LEN_BYTES, authBuffer, sizeof(authBuffer), hmac);
  memcpy(outAuthTag, hmac, 16);
  return true;
}

bool CommandSecurity::verifyHeartbeatAuth(
    const PktHeartbeatPingPayload &hb) const {
  if (!keyProvisioned) return false;
  if (hb.seqNonce == 0 || !mscbHasNonZeroBytes(hb.authTag, 16)) return false;
  uint8_t expectedTag[16];
  if (!computeHeartbeatAuth(hb, expectedTag)) return false;
  return constantTimeCompare(expectedTag, hb.authTag, 16);
}

static inline void writeU16BE(uint8_t *dst, uint16_t v) {
  dst[0] = (v >> 8) & 0xFF;
  dst[1] = v & 0xFF;
}

static inline void writeU32BE(uint8_t *dst, uint32_t v) {
  dst[0] = (v >> 24) & 0xFF;
  dst[1] = (v >> 16) & 0xFF;
  dst[2] = (v >> 8) & 0xFF;
  dst[3] = v & 0xFF;
}

bool CommandSecurity::computeRevokeAckAuth(
    const PktRevokeAckPayload &ack,
    uint8_t outAuthTag[32]) const {
  if (!keyProvisioned || !outAuthTag) return false;
  uint8_t buf[31];
  buf[0] = 'R'; buf[1] = 'A';
  memcpy(&buf[2], ack.macAddress, 6);
  writeU16BE(&buf[8], ack.poleId);
  memcpy(&buf[10], ack.txId, 16);
  buf[26] = ack.status;
  writeU32BE(&buf[27], ack.timestamp);
  computeHmacSha256(provisionedKey, MSCB_KEY_LEN_BYTES, buf, sizeof(buf), outAuthTag);
  return true;
}

bool CommandSecurity::verifyRevokeAckAuth(
    const PktRevokeAckPayload &ack) const {
  if (!keyProvisioned || !mscbHasNonZeroBytes(ack.authTag, 32)) return false;
  uint8_t expectedTag[32];
  if (!computeRevokeAckAuth(ack, expectedTag)) return false;
  return constantTimeCompare(expectedTag, ack.authTag, 32);
}

bool CommandSecurity::computeRevokedReappearAuth(
    const PktRevokedReappearPayload &pkt,
    uint8_t outAuthTag[16]) const {
  if (!keyProvisioned || !outAuthTag) return false;
  uint8_t buf[32];
  buf[0] = 'R'; buf[1] = 'R';
  memcpy(&buf[2], pkt.macAddress, 6);
  writeU16BE(&buf[8], pkt.previousPoleId);
  writeU32BE(&buf[10], pkt.uptimeSec);
  writeU32BE(&buf[14], pkt.timestamp);
  writeU16BE(&buf[18], pkt.candidateParent);
  writeU32BE(&buf[20], pkt.sessionToken);
  writeU32BE(&buf[24], pkt.seqNonce);
  writeU32BE(&buf[28], pkt.keyEpoch);
  uint8_t hmac[MSCB_HMAC_TAG_BYTES];
  computeHmacSha256(provisionedKey, MSCB_KEY_LEN_BYTES, buf, sizeof(buf), hmac);
  memcpy(outAuthTag, hmac, 16);
  return true;
}

bool CommandSecurity::verifyRevokedReappearAuth(
    const PktRevokedReappearPayload &pkt) const {
  if (!keyProvisioned || pkt.seqNonce == 0 || pkt.keyEpoch != activeKeyEpoch) return false;
  if (!mscbHasNonZeroBytes(pkt.authTag, 16)) return false;
  uint8_t expectedTag[16];
  if (!computeRevokedReappearAuth(pkt, expectedTag)) return false;
  return constantTimeCompare(expectedTag, pkt.authTag, 16);
}

static void buildDetachHmacInput(const PktDetachCmdPayload &pkt, uint8_t buf[46]) {
  buf[0] = 'D'; buf[1] = 'C';
  writeU16BE(&buf[2], pkt.networkId);
  writeU16BE(&buf[4], pkt.gatewayNodeId);
  writeU16BE(&buf[6], pkt.targetPoleId);
  memcpy(&buf[8], pkt.macAddress, 6);
  writeU32BE(&buf[14], pkt.sequenceNumber);
  writeU32BE(&buf[18], pkt.keyEpoch);
  writeU32BE(&buf[22], pkt.timestamp);
  writeU32BE(&buf[26], pkt.expiryEpoch);
  memcpy(&buf[30], pkt.reason, 16);
}

bool CommandSecurity::createDetachCommand(
    uint16_t targetPoleId,
    const uint8_t mac[6],
    const char* reason,
    uint32_t currentEpochSec,
    uint32_t expiryEpochSec,
    PktDetachCmdPayload &outPkt) {
  if (!keyProvisioned) return false;
  memset(&outPkt, 0, sizeof(outPkt));
  outPkt.networkId = MSCB_CMD_NETWORK_MAGIC;
  outPkt.gatewayNodeId = MSCB_GATEWAY_NODE_ID;
  outPkt.targetPoleId = targetPoleId;
  if (mac) memcpy(outPkt.macAddress, mac, 6);
  outPkt.sequenceNumber = replayProtector.getNextMonotonicSeq();
  outPkt.keyEpoch = activeKeyEpoch;
  outPkt.timestamp = currentEpochSec;
  outPkt.expiryEpoch = expiryEpochSec;
  if (reason) strncpy(outPkt.reason, reason, sizeof(outPkt.reason) - 1);

  uint8_t buf[46];
  buildDetachHmacInput(outPkt, buf);
  computeHmacSha256(provisionedKey, MSCB_KEY_LEN_BYTES, buf, sizeof(buf), outPkt.hmacTag);
  return true;
}

CommandAuthResult CommandSecurity::verifyDetachCommand(
    const PktDetachCmdPayload &pkt,
    uint16_t localNodeId,
    const uint8_t localMac[6],
    uint32_t currentEpochSec) {
  if (!keyProvisioned) return AUTH_ERR_NO_PROVISIONED_KEY;
  if (pkt.networkId != MSCB_CMD_NETWORK_MAGIC) return AUTH_ERR_NETWORK_ID_MISMATCH;
  bool idMatch = (pkt.targetPoleId == localNodeId || pkt.targetPoleId == MSCB_BROADCAST_NODE_ID);
  bool macMatch = (localMac != nullptr && memcmp(pkt.macAddress, localMac, 6) == 0);
  if (!idMatch && !macMatch) return AUTH_ERR_DEST_MISMATCH;
  if (pkt.keyEpoch != activeKeyEpoch) return AUTH_ERR_KEY_EPOCH_MISMATCH;
  if (currentEpochSec >= 1700000000UL && pkt.expiryEpoch >= 1700000000UL && currentEpochSec > pkt.expiryEpoch) {
    return AUTH_ERR_COMMAND_EXPIRED;
  }
  if (replayProtector.checkPacket(pkt.gatewayNodeId, 0, pkt.keyEpoch, pkt.sequenceNumber) != REPLAY_OK_NEW_PACKET) {
    return AUTH_ERR_REPLAY_DETECTED;
  }
  if (!mscbHasNonZeroBytes(pkt.hmacTag, MSCB_HMAC_TAG_BYTES)) return AUTH_ERR_HMAC_INVALID;
  uint8_t buf[46];
  buildDetachHmacInput(pkt, buf);
  uint8_t expectedTag[MSCB_HMAC_TAG_BYTES];
  computeHmacSha256(provisionedKey, MSCB_KEY_LEN_BYTES, buf, sizeof(buf), expectedTag);
  if (!constantTimeCompare(expectedTag, pkt.hmacTag, MSCB_HMAC_TAG_BYTES)) return AUTH_ERR_HMAC_INVALID;
  replayProtector.commitPacket(pkt.gatewayNodeId, 0, pkt.keyEpoch, pkt.sequenceNumber);
  return AUTH_SUCCESS;
}

bool CommandSecurity::computeDetachAckAuth(
    const PktDetachAckPayload &ack,
    uint8_t outAuthTag[32]) const {
  if (!keyProvisioned || !outAuthTag) return false;
  uint8_t buf[15];
  buf[0] = 'D'; buf[1] = 'A';
  memcpy(&buf[2], ack.macAddress, 6);
  writeU16BE(&buf[8], ack.poleId);
  buf[10] = ack.status;
  writeU32BE(&buf[11], ack.timestamp);
  computeHmacSha256(provisionedKey, MSCB_KEY_LEN_BYTES, buf, sizeof(buf), outAuthTag);
  return true;
}

bool CommandSecurity::verifyDetachAckAuth(
    const PktDetachAckPayload &ack) const {
  if (!keyProvisioned || !mscbHasNonZeroBytes(ack.authTag, 32)) return false;
  uint8_t expectedTag[32];
  if (!computeDetachAckAuth(ack, expectedTag)) return false;
  return constantTimeCompare(expectedTag, ack.authTag, 32);
}

static void buildRestoreChallengeInput(const PktRestoreChallengePayload &pkt, uint8_t buf[34]) {
  buf[0] = 'R'; buf[1] = 'S';
  writeU16BE(&buf[2], pkt.networkId);
  writeU16BE(&buf[4], pkt.gatewayNodeId);
  writeU16BE(&buf[6], pkt.previousPoleId);
  memcpy(&buf[8], pkt.macAddress, 6);
  writeU32BE(&buf[14], pkt.sessionToken);
  writeU32BE(&buf[18], pkt.challengeNonce);
  writeU32BE(&buf[22], pkt.keyEpoch);
  writeU32BE(&buf[26], pkt.issuedEpoch);
  writeU32BE(&buf[30], pkt.expiryEpoch);
}

bool CommandSecurity::createRestoreChallenge(
    uint16_t previousPoleId,
    const uint8_t mac[6],
    uint32_t sessionToken,
    uint32_t challengeNonce,
    uint32_t currentEpochSec,
    uint32_t expiryEpochSec,
    PktRestoreChallengePayload &outPkt) const {
  if (!keyProvisioned || !mac || sessionToken == 0 || challengeNonce == 0) return false;
  memset(&outPkt, 0, sizeof(outPkt));
  outPkt.networkId = MSCB_CMD_NETWORK_MAGIC;
  outPkt.gatewayNodeId = MSCB_GATEWAY_NODE_ID;
  outPkt.previousPoleId = previousPoleId;
  memcpy(outPkt.macAddress, mac, 6);
  outPkt.sessionToken = sessionToken;
  outPkt.challengeNonce = challengeNonce;
  outPkt.keyEpoch = activeKeyEpoch;
  outPkt.issuedEpoch = currentEpochSec;
  outPkt.expiryEpoch = expiryEpochSec;

  uint8_t buf[34];
  buildRestoreChallengeInput(outPkt, buf);
  computeHmacSha256(provisionedKey, MSCB_KEY_LEN_BYTES, buf, sizeof(buf), outPkt.hmacTag);
  return true;
}

CommandAuthResult CommandSecurity::verifyRestoreChallenge(
    const PktRestoreChallengePayload &pkt,
    const uint8_t localMac[6],
    uint32_t currentEpochSec) const {
  if (!keyProvisioned) return AUTH_ERR_NO_PROVISIONED_KEY;
  if (pkt.networkId != MSCB_CMD_NETWORK_MAGIC) return AUTH_ERR_NETWORK_ID_MISMATCH;
  if (!localMac || memcmp(pkt.macAddress, localMac, 6) != 0) return AUTH_ERR_DEST_MISMATCH;
  if (pkt.keyEpoch != activeKeyEpoch) return AUTH_ERR_KEY_EPOCH_MISMATCH;
  if (pkt.sessionToken == 0 || pkt.challengeNonce == 0) return AUTH_ERR_REPLAY_DETECTED;
  if (currentEpochSec >= 1700000000UL && pkt.expiryEpoch >= 1700000000UL && currentEpochSec > pkt.expiryEpoch) {
    return AUTH_ERR_COMMAND_EXPIRED;
  }
  if (!mscbHasNonZeroBytes(pkt.hmacTag, MSCB_HMAC_TAG_BYTES)) return AUTH_ERR_HMAC_INVALID;
  uint8_t buf[34];
  buildRestoreChallengeInput(pkt, buf);
  uint8_t expectedTag[MSCB_HMAC_TAG_BYTES];
  computeHmacSha256(provisionedKey, MSCB_KEY_LEN_BYTES, buf, sizeof(buf), expectedTag);
  if (!constantTimeCompare(expectedTag, pkt.hmacTag, MSCB_HMAC_TAG_BYTES)) return AUTH_ERR_HMAC_INVALID;
  return AUTH_SUCCESS;
}

bool CommandSecurity::computeRestoreAckAuth(
    const PktRestoreAckPayload &ack,
    uint8_t outAuthTag[32]) const {
  if (!keyProvisioned || !outAuthTag) return false;
  uint8_t buf[26];
  buf[0] = 'R'; buf[1] = 'K';
  memcpy(&buf[2], ack.macAddress, 6);
  writeU16BE(&buf[8], ack.previousPoleId);
  writeU32BE(&buf[10], ack.sessionToken);
  writeU32BE(&buf[14], ack.challengeNonce);
  writeU32BE(&buf[18], ack.keyEpoch);
  writeU32BE(&buf[22], ack.timestamp);
  computeHmacSha256(provisionedKey, MSCB_KEY_LEN_BYTES, buf, sizeof(buf), outAuthTag);
  return true;
}

bool CommandSecurity::verifyRestoreAckAuth(
    const PktRestoreAckPayload &ack) const {
  if (!keyProvisioned || ack.sessionToken == 0 || ack.challengeNonce == 0 || ack.keyEpoch != activeKeyEpoch) {
    return false;
  }
  if (!mscbHasNonZeroBytes(ack.authTag, 32)) return false;
  uint8_t expectedTag[32];
  if (!computeRestoreAckAuth(ack, expectedTag)) return false;
  return constantTimeCompare(expectedTag, ack.authTag, 32);
}

static void buildRestoreCompleteInput(const PktRestoreCompletePayload &pkt, uint8_t buf[31]) {
  buf[0] = 'R'; buf[1] = 'F';
  writeU16BE(&buf[2], pkt.networkId);
  writeU16BE(&buf[4], pkt.gatewayNodeId);
  writeU16BE(&buf[6], pkt.previousPoleId);
  memcpy(&buf[8], pkt.macAddress, 6);
  writeU32BE(&buf[14], pkt.sessionToken);
  writeU32BE(&buf[18], pkt.challengeNonce);
  writeU32BE(&buf[22], pkt.keyEpoch);
  buf[26] = pkt.status;
  writeU32BE(&buf[27], pkt.timestamp);
}

bool CommandSecurity::createRestoreComplete(
    uint16_t previousPoleId,
    const uint8_t mac[6],
    uint32_t sessionToken,
    uint32_t challengeNonce,
    uint8_t status,
    uint32_t currentEpochSec,
    PktRestoreCompletePayload &outPkt) const {
  if (!keyProvisioned || !mac || sessionToken == 0 || challengeNonce == 0) return false;
  memset(&outPkt, 0, sizeof(outPkt));
  outPkt.networkId = MSCB_CMD_NETWORK_MAGIC;
  outPkt.gatewayNodeId = MSCB_GATEWAY_NODE_ID;
  outPkt.previousPoleId = previousPoleId;
  memcpy(outPkt.macAddress, mac, 6);
  outPkt.sessionToken = sessionToken;
  outPkt.challengeNonce = challengeNonce;
  outPkt.keyEpoch = activeKeyEpoch;
  outPkt.status = status;
  outPkt.timestamp = currentEpochSec;

  uint8_t buf[31];
  buildRestoreCompleteInput(outPkt, buf);
  computeHmacSha256(provisionedKey, MSCB_KEY_LEN_BYTES, buf, sizeof(buf), outPkt.hmacTag);
  return true;
}

CommandAuthResult CommandSecurity::verifyRestoreComplete(
    const PktRestoreCompletePayload &pkt,
    const uint8_t localMac[6]) const {
  if (!keyProvisioned) return AUTH_ERR_NO_PROVISIONED_KEY;
  if (pkt.networkId != MSCB_CMD_NETWORK_MAGIC) return AUTH_ERR_NETWORK_ID_MISMATCH;
  if (!localMac || memcmp(pkt.macAddress, localMac, 6) != 0) return AUTH_ERR_DEST_MISMATCH;
  if (pkt.keyEpoch != activeKeyEpoch) return AUTH_ERR_KEY_EPOCH_MISMATCH;
  if (pkt.sessionToken == 0 || pkt.challengeNonce == 0) return AUTH_ERR_REPLAY_DETECTED;
  if (!mscbHasNonZeroBytes(pkt.hmacTag, MSCB_HMAC_TAG_BYTES)) return AUTH_ERR_HMAC_INVALID;
  uint8_t buf[31];
  buildRestoreCompleteInput(pkt, buf);
  uint8_t expectedTag[MSCB_HMAC_TAG_BYTES];
  computeHmacSha256(provisionedKey, MSCB_KEY_LEN_BYTES, buf, sizeof(buf), expectedTag);
  if (!constantTimeCompare(expectedTag, pkt.hmacTag, MSCB_HMAC_TAG_BYTES)) return AUTH_ERR_HMAC_INVALID;
  return AUTH_SUCCESS;
}

static void buildSetParentInput(const PktSetParentCmdPayload &pkt, uint8_t buf[26]) {
  buf[0] = 'P'; buf[1] = 'R';
  writeU16BE(&buf[2], pkt.networkId);
  writeU16BE(&buf[4], pkt.gatewayNodeId);
  writeU16BE(&buf[6], pkt.targetPoleId);
  writeU16BE(&buf[8], pkt.newParentId);
  writeU16BE(&buf[10], pkt.backupParentId);
  buf[12] = pkt.expectedRank;
  buf[13] = pkt.lockHoldSec;
  writeU32BE(&buf[14], pkt.sequenceNumber);
  writeU32BE(&buf[18], pkt.expiryEpochSec);
  writeU32BE(&buf[22], pkt.keyEpoch);
}

bool CommandSecurity::createSetParentCommand(
    uint16_t targetPoleId,
    uint16_t newParentId,
    uint16_t backupParentId,
    uint8_t  expectedRank,
    uint8_t  lockHoldSec,
    uint32_t expiryEpochSec,
    PktSetParentCmdPayload &outPkt) {
  if (!keyProvisioned || !mscbIsValidAssignedPoleId(targetPoleId) ||
      newParentId == 0 || newParentId == targetPoleId ||
      expectedRank == 0 || expectedRank > MSCB_DEFAULT_MAX_HOPS) {
    return false;
  }
  uint32_t nextSeq = replayProtector.getNextMonotonicSeq();
  if (nextSeq == 0) return false;

  memset(&outPkt, 0, sizeof(outPkt));
  outPkt.networkId = MSCB_CMD_NETWORK_MAGIC;
  outPkt.gatewayNodeId = MSCB_GATEWAY_NODE_ID;
  outPkt.targetPoleId = targetPoleId;
  outPkt.newParentId = newParentId;
  outPkt.backupParentId = backupParentId;
  outPkt.expectedRank = expectedRank;
  outPkt.lockHoldSec = lockHoldSec;
  outPkt.sequenceNumber = nextSeq;
  outPkt.expiryEpochSec = expiryEpochSec;
  outPkt.keyEpoch = activeKeyEpoch;

  uint8_t buf[26];
  buildSetParentInput(outPkt, buf);
  computeHmacSha256(provisionedKey, MSCB_KEY_LEN_BYTES, buf, sizeof(buf), outPkt.hmacTag);
  return true;
}

CommandAuthResult CommandSecurity::verifySetParentCommand(
    const PktSetParentCmdPayload &pkt,
    uint16_t localNodeId,
    uint32_t currentEpochSec) {
  if (!keyProvisioned) return AUTH_ERR_NO_PROVISIONED_KEY;
  if (pkt.networkId != MSCB_CMD_NETWORK_MAGIC) return AUTH_ERR_NETWORK_ID_MISMATCH;
  if (pkt.gatewayNodeId != MSCB_GATEWAY_NODE_ID || pkt.targetPoleId != localNodeId) {
    return AUTH_ERR_DEST_MISMATCH;
  }
  if (pkt.keyEpoch != activeKeyEpoch) return AUTH_ERR_KEY_EPOCH_MISMATCH;
  if (currentEpochSec >= 1700000000UL && pkt.expiryEpochSec >= 1700000000UL &&
      currentEpochSec > pkt.expiryEpochSec) {
    return AUTH_ERR_COMMAND_EXPIRED;
  }
  if (replayProtector.checkPacket(pkt.gatewayNodeId, 0, pkt.keyEpoch, pkt.sequenceNumber) != REPLAY_OK_NEW_PACKET) {
    return AUTH_ERR_REPLAY_DETECTED;
  }
  if (!mscbHasNonZeroBytes(pkt.hmacTag, MSCB_HMAC_TAG_BYTES)) return AUTH_ERR_HMAC_INVALID;
  uint8_t buf[26];
  buildSetParentInput(pkt, buf);
  uint8_t expectedTag[MSCB_HMAC_TAG_BYTES];
  computeHmacSha256(provisionedKey, MSCB_KEY_LEN_BYTES, buf, sizeof(buf), expectedTag);
  if (!constantTimeCompare(expectedTag, pkt.hmacTag, MSCB_HMAC_TAG_BYTES)) {
    return AUTH_ERR_HMAC_INVALID;
  }
  replayProtector.commitPacket(pkt.gatewayNodeId, 0, pkt.keyEpoch, pkt.sequenceNumber);
  return AUTH_SUCCESS;
}

bool CommandSecurity::computeSetParentAckAuth(
    const PktSetParentAckPayload &ack,
    uint8_t outAuthTag[32]) const {
  if (!keyProvisioned || !outAuthTag) return false;
  uint8_t buf[18];
  buf[0] = 'P'; buf[1] = 'A';
  writeU16BE(&buf[2], ack.poleId);
  writeU16BE(&buf[4], ack.appliedParentId);
  writeU16BE(&buf[6], ack.backupParentId);
  buf[8] = ack.appliedRank;
  buf[9] = ack.status;
  writeU32BE(&buf[10], ack.sequenceNumber);
  writeU32BE(&buf[14], ack.timestampSec);
  computeHmacSha256(provisionedKey, MSCB_KEY_LEN_BYTES, buf, sizeof(buf), outAuthTag);
  return true;
}

bool CommandSecurity::verifySetParentAckAuth(
    const PktSetParentAckPayload &ack) const {
  if (!keyProvisioned || !mscbHasNonZeroBytes(ack.hmacTag, 32)) return false;
  uint8_t expectedTag[32];
  if (!computeSetParentAckAuth(ack, expectedTag)) return false;
  return constantTimeCompare(expectedTag, ack.hmacTag, 32);
}

bool CommandSecurity::computeTimeSyncAckAuth(
    const PktTimeSyncAckPayload &ack,
    uint8_t outAuthTag[16]) const {
  if (!keyProvisioned || !outAuthTag) return false;
  uint8_t buf[17];
  buf[0] = 'T';
  buf[1] = 'A';
  writeU16BE(&buf[2], ack.poleId);
  writeU32BE(&buf[4], ack.sequenceNumber);
  writeU32BE(&buf[8], ack.syncedEpochSec);
  buf[12] = ack.status;
  writeU32BE(&buf[13], activeKeyEpoch);
  uint8_t fullMac[MSCB_HMAC_TAG_BYTES];
  computeHmacSha256(provisionedKey, MSCB_KEY_LEN_BYTES, buf, sizeof(buf), fullMac);
  memcpy(outAuthTag, fullMac, 16);
  return true;
}

bool CommandSecurity::verifyTimeSyncAckAuth(
    const PktTimeSyncAckPayload &ack) const {
  if (!keyProvisioned || !mscbHasNonZeroBytes(ack.authTag, 16)) return false;
  uint8_t expectedTag[16];
  if (!computeTimeSyncAckAuth(ack, expectedTag)) return false;
  return constantTimeCompare(expectedTag, ack.authTag, 16);
}
