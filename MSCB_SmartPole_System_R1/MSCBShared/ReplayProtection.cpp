/**
 * @file ReplayProtection.cpp
 * @brief MSCB Smart Pole System - Anti-Replay & Persistent Nonce Lease Implementation
 * @version 1.1.0
 */

#include "ReplayProtection.h"
#include <string.h>

ReplayProtection replayProtector;

ReplayProtection::ReplayProtection() :
  currentLocalSeq(0), activeCeiling(0), activeKeyEpoch(1),
  nvsBank0(NULL), nvsBank1(NULL), transmitterStorageReady(false), reprovisionRequired(false),
  rxNvsBank0(NULL), rxNvsBank1(NULL), rxStorageReady(false), rxStorageCorrupt(false),
  rxSyncCb(NULL), rxSyncCtx(NULL) {
  reset();
}

void ReplayProtection::init() {
  reset();
}

void ReplayProtection::reset() {
  memset(table, 0, sizeof(table));
  currentLocalSeq = 0;
  activeCeiling = 0;
  activeKeyEpoch = 1;
  transmitterStorageReady = false;
  reprovisionRequired = false;
  rxNvsBank0 = NULL;
  rxNvsBank1 = NULL;
  rxStorageReady = false;
  rxStorageCorrupt = false;
  rxSyncCb = NULL;
  rxSyncCtx = NULL;
}

uint32_t ReplayProtection::calculateCrc32(const uint8_t *data, size_t len) const {
  uint32_t crc = 0xFFFFFFFFU;
  for (size_t i = 0; i < len; i++) {
    crc ^= data[i];
    for (int j = 0; j < 8; j++) {
      // FIX M4: Negating an unsigned type is implementation-defined in ISO C++14.
      // Use an explicit signed cast to produce defined two's-complement behaviour
      // that the compiler will then optimise to the same branchless instruction.
      crc = (crc >> 1) ^ (0xEDB88320U & (uint32_t)(-(int32_t)(crc & 1U)));
    }
  }
  return ~crc;
}

bool ReplayProtection::commitCeilingToNvs(uint32_t newCeiling) {
  if (!nvsBank0 || !nvsBank1) return false;
  size_t payloadLen = sizeof(PersistentNonceRecord) - sizeof(uint32_t);

  uint32_t currentGen = 0;
  if (nvsBank0->magic == 0x4E4F4E43 && nvsBank1->magic == 0x4E4F4E43) {
    currentGen = (nvsBank0->generation > nvsBank1->generation) ?
                  nvsBank0->generation : nvsBank1->generation;
  }

  // Phase 1: Write target ceiling to Bank 0 in PREPARED state
  PersistentNonceRecord prepRec;
  prepRec.magic = 0x4E4F4E43;
  prepRec.generation = currentGen + 1;
  prepRec.persistentCeiling = newCeiling;
  prepRec.keyEpoch = activeKeyEpoch;
  prepRec.commitState = NONCE_STATE_PREPARED;
  prepRec.crc32 = calculateCrc32((const uint8_t*)&prepRec, payloadLen);
  *nvsBank0 = prepRec;

  // Phase 2: Durably commit target ceiling to Bank 1 in COMMITTED state
  PersistentNonceRecord commRec1;
  commRec1.magic = 0x4E4F4E43;
  commRec1.generation = currentGen + 2;
  commRec1.persistentCeiling = newCeiling;
  commRec1.keyEpoch = activeKeyEpoch;
  commRec1.commitState = NONCE_STATE_COMMITTED;
  commRec1.crc32 = calculateCrc32((const uint8_t*)&commRec1, payloadLen);
  *nvsBank1 = commRec1;

  // Phase 3: Durably finalize commit in Bank 0 in COMMITTED state
  PersistentNonceRecord commRec0;
  commRec0.magic = 0x4E4F4E43;
  commRec0.generation = currentGen + 3;
  commRec0.persistentCeiling = newCeiling;
  commRec0.keyEpoch = activeKeyEpoch;
  commRec0.commitState = NONCE_STATE_COMMITTED;
  commRec0.crc32 = calculateCrc32((const uint8_t*)&commRec0, payloadLen);
  *nvsBank0 = commRec0;

  return true;
}

bool ReplayProtection::initTransmitterStorage(PersistentNonceRecord *flashBank0, PersistentNonceRecord *flashBank1) {
  if (!flashBank0 || !flashBank1) return false;
  nvsBank0 = flashBank0;
  nvsBank1 = flashBank1;

  bool bank0Valid = false;
  bool bank1Valid = false;
  size_t payloadLen = sizeof(PersistentNonceRecord) - sizeof(uint32_t);

  if (nvsBank0->magic == 0x4E4F4E43 &&
      nvsBank0->crc32 == calculateCrc32((const uint8_t*)nvsBank0, payloadLen)) {
    bank0Valid = true;
  }

  if (nvsBank1->magic == 0x4E4F4E43 &&
      nvsBank1->crc32 == calculateCrc32((const uint8_t*)nvsBank1, payloadLen)) {
    bank1Valid = true;
  }

  // STRICT FAIL-CLOSED RULE:
  // If EITHER bank is corrupt, missing, or has invalid CRC:
  // We CANNOT determine whether nonces from a newer ceiling were already issued!
  // Falling back to a single intact older bank could silently roll back counters.
  // Therefore: Fail Closed immediately!
  if (!bank0Valid || !bank1Valid) {
    transmitterStorageReady = false;
    reprovisionRequired = true;
    return false;
  }

  // Both records have valid CRC. Now verify dual durable commit status:
  // Both records MUST have commitState == NONCE_STATE_COMMITTED,
  // matching persistentCeiling, and matching keyEpoch.
  if (nvsBank0->commitState != NONCE_STATE_COMMITTED ||
      nvsBank1->commitState != NONCE_STATE_COMMITTED ||
      nvsBank0->persistentCeiling != nvsBank1->persistentCeiling ||
      nvsBank0->keyEpoch != nvsBank1->keyEpoch) {
    // Interrupted commit or ceiling mismatch: Latest ceiling is uncertain!
    // STRICT FAIL CLOSED!
    transmitterStorageReady = false;
    reprovisionRequired = true;
    return false;
  }

  uint32_t confirmedCeiling = nvsBank0->persistentCeiling;
  activeKeyEpoch = nvsBank0->keyEpoch;

  // Advance to next block
  activeCeiling = confirmedCeiling + NVS_COUNTER_BLOCK_SIZE;
  currentLocalSeq = confirmedCeiling;

  // Commit new leased ceiling to BOTH banks before issuing any sequence numbers!
  if (!commitCeilingToNvs(activeCeiling)) {
    transmitterStorageReady = false;
    reprovisionRequired = true;
    return false;
  }

  transmitterStorageReady = true;
  reprovisionRequired = false;
  return true;
}

bool ReplayProtection::reprovisionStorage(uint32_t newKeyEpoch, PersistentNonceRecord *flashBank0, PersistentNonceRecord *flashBank1) {
  if (!flashBank0 || !flashBank1) return false;
  nvsBank0 = flashBank0;
  nvsBank1 = flashBank1;

  activeKeyEpoch = newKeyEpoch;
  activeCeiling = NVS_COUNTER_BLOCK_SIZE;
  currentLocalSeq = 1;

  size_t payloadLen = sizeof(PersistentNonceRecord) - sizeof(uint32_t);

  // Phase 1: Bank 0 PREPARED
  PersistentNonceRecord prepRec;
  prepRec.magic = 0x4E4F4E43;
  prepRec.generation = 1;
  prepRec.persistentCeiling = activeCeiling;
  prepRec.keyEpoch = activeKeyEpoch;
  prepRec.commitState = NONCE_STATE_PREPARED;
  prepRec.crc32 = calculateCrc32((const uint8_t*)&prepRec, payloadLen);
  *nvsBank0 = prepRec;

  // Phase 2: Bank 1 COMMITTED
  PersistentNonceRecord commRec1;
  commRec1.magic = 0x4E4F4E43;
  commRec1.generation = 2;
  commRec1.persistentCeiling = activeCeiling;
  commRec1.keyEpoch = activeKeyEpoch;
  commRec1.commitState = NONCE_STATE_COMMITTED;
  commRec1.crc32 = calculateCrc32((const uint8_t*)&commRec1, payloadLen);
  *nvsBank1 = commRec1;

  // Phase 3: Bank 0 COMMITTED
  PersistentNonceRecord commRec0;
  commRec0.magic = 0x4E4F4E43;
  commRec0.generation = 3;
  commRec0.persistentCeiling = activeCeiling;
  commRec0.keyEpoch = activeKeyEpoch;
  commRec0.commitState = NONCE_STATE_COMMITTED;
  commRec0.crc32 = calculateCrc32((const uint8_t*)&commRec0, payloadLen);
  *nvsBank0 = commRec0;

  transmitterStorageReady = true;
  reprovisionRequired = false;
  return true;
}

uint32_t ReplayProtection::getNextMonotonicSeq() {
  if (!transmitterStorageReady || reprovisionRequired) {
    return 0; // Refuses to generate nonces when storage cannot guarantee uniqueness!
  }

  // Counter overflow protection:
  // If sequence number reaches saturation boundary, FAIL CLOSED immediately.
  // Never wrap around or reuse sequence numbers under the same key/epoch!
  if (currentLocalSeq >= 0xFFFFFFFFUL - NVS_COUNTER_BLOCK_SIZE) {
    transmitterStorageReady = false;
    reprovisionRequired = true;
    return 0;
  }

  // If we have exhausted the current leased ceiling, pre-commit next block
  if (currentLocalSeq >= activeCeiling) {
    if (activeCeiling > 0xFFFFFFFFUL - NVS_COUNTER_BLOCK_SIZE) {
      transmitterStorageReady = false;
      reprovisionRequired = true;
      return 0;
    }
    activeCeiling += NVS_COUNTER_BLOCK_SIZE;
    if (!commitCeilingToNvs(activeCeiling)) {
      transmitterStorageReady = false;
      reprovisionRequired = true;
      return 0;
    }
  }

  return currentLocalSeq++;
}

void ReplayProtection::constructGcmNonce96(uint16_t senderNodeId, uint16_t keyEpoch, uint64_t monotonicSeq, uint8_t outNonce[12]) {
  outNonce[0] = (uint8_t)(senderNodeId >> 8);
  outNonce[1] = (uint8_t)(senderNodeId & 0xFF);
  outNonce[2] = (uint8_t)(keyEpoch >> 8);
  outNonce[3] = (uint8_t)(keyEpoch & 0xFF);
  for (int i = 0; i < 8; ++i) {
    outNonce[4 + i] = (uint8_t)((monotonicSeq >> (56 - i * 8)) & 0xFF);
  }
}

void ReplayProtection::simulatePowerLoss() {
  // On power loss / brownout: volatile memory is lost,
  // but NVS banks retain the committed activeCeiling.
  // Re-initializing re-reads from NVS and jumps to next block.
  transmitterStorageReady = false;
  currentLocalSeq = 0;
  activeCeiling = 0;
}

void ReplayProtection::simulateNvsCorruption(bool bank0, bool bank1) {
  if (bank0 && nvsBank0) {
    nvsBank0->crc32 ^= 0xFFFFFFFF; // Corrupt CRC
  }
  if (bank1 && nvsBank1) {
    nvsBank1->crc32 ^= 0xFFFFFFFF; // Corrupt CRC
  }
}

void ReplayProtection::simulateRxPowerLoss() {
  // Simulates sudden reboot on receiver: volatile RAM table wiped while dual NVS banks remain on flash.
  memset(table, 0, sizeof(table));
  rxStorageReady = false;
}

void ReplayProtection::simulateRxNvsCorruption(bool bank0, bool bank1) {
  if (bank0 && rxNvsBank0) {
    rxNvsBank0->crc32 ^= 0xFFFFFFFFU;
  }
  if (bank1 && rxNvsBank1) {
    rxNvsBank1->crc32 ^= 0xFFFFFFFFU;
  }
}

void ReplayProtection::simulateFactoryReset() {
  if (nvsBank0) memset(nvsBank0, 0xFF, sizeof(PersistentNonceRecord));
  if (nvsBank1) memset(nvsBank1, 0xFF, sizeof(PersistentNonceRecord));
  if (rxNvsBank0) memset(rxNvsBank0, 0xFF, sizeof(PersistentRxReplayRecord));
  if (rxNvsBank1) memset(rxNvsBank1, 0xFF, sizeof(PersistentRxReplayRecord));
  reset();
}

void ReplayProtection::setRxSyncCallback(MscbRxReplaySyncCb cb, void *ctx) {
  rxSyncCb = cb;
  rxSyncCtx = ctx;
}

bool ReplayProtection::isRxRecordBlank(const PersistentRxReplayRecord *rec) const {
  if (!rec) return false;
  const uint8_t *raw = reinterpret_cast<const uint8_t*>(rec);
  for (size_t i = 0; i < sizeof(PersistentRxReplayRecord); i++) {
    if (raw[i] != 0xFF) return false;
  }
  return true;
}

void ReplayProtection::populateFromRxRecord(const PersistentRxReplayRecord *rec) {
  memset(table, 0, sizeof(table));
  if (!rec) return;
  uint8_t n = (rec->entryCount <= MSCB_PERSISTED_RX_SLOTS) ? rec->entryCount : MSCB_PERSISTED_RX_SLOTS;
  for (uint8_t i = 0; i < n; i++) {
    const PersistentRxReplayEntry &e = rec->entries[i];
    if (!e.initialized || e.node_id == 0x0000 || e.node_id == 0xFFFF) continue;
    int idx = findOrAllocateIndex(e.node_id);
    if (idx >= 0) {
      table[idx].node_id = e.node_id;
      table[idx].initialized = true;
      table[idx].current_session_id = e.current_session_id;
      table[idx].key_epoch = e.key_epoch;
      table[idx].max_seq = e.max_seq;
      table[idx].window_mask = e.window_mask;
      table[idx].total_replays_detected = 0;
    }
  }
}

bool ReplayProtection::commitRxToNvs() {
  if (!rxNvsBank0 || !rxNvsBank1) return false;
  size_t payloadLen = sizeof(PersistentRxReplayRecord) - sizeof(uint32_t);

  uint32_t currentGen = 0;
  if (rxNvsBank0->magic == MSCB_RX_REPLAY_MAGIC && rxNvsBank1->magic == MSCB_RX_REPLAY_MAGIC) {
    currentGen = (rxNvsBank0->generation > rxNvsBank1->generation)
                     ? rxNvsBank0->generation
                     : rxNvsBank1->generation;
  } else if (rxNvsBank0->magic == MSCB_RX_REPLAY_MAGIC) {
    currentGen = rxNvsBank0->generation;
  } else if (rxNvsBank1->magic == MSCB_RX_REPLAY_MAGIC) {
    currentGen = rxNvsBank1->generation;
  }

  PersistentRxReplayRecord base;
  memset(&base, 0, sizeof(base));
  base.magic = MSCB_RX_REPLAY_MAGIC;

  // Always preserve Gateway node (0x0001) first, then any other active senders
  uint8_t count = 0;
  auto appendSlot = [&](const MscbNodeReplayState &st) {
    if (count >= MSCB_PERSISTED_RX_SLOTS) return;
    if (!st.initialized || st.node_id == 0x0000 || st.node_id == 0xFFFF) return;
    PersistentRxReplayEntry &dst = base.entries[count++];
    dst.node_id = st.node_id;
    dst.initialized = 1;
    dst.reserved = 0;
    dst.current_session_id = st.current_session_id;
    dst.key_epoch = st.key_epoch;
    dst.max_seq = st.max_seq;
    dst.window_mask = st.window_mask;
  };
  if (table[1].initialized && table[1].node_id == 0x0001) {
    appendSlot(table[1]);
  }
  for (int i = 0; i < MSCB_MAX_TRACKED_NODES && count < MSCB_PERSISTED_RX_SLOTS; i++) {
    if (i == 1 && table[1].initialized && table[1].node_id == 0x0001) continue;
    appendSlot(table[i]);
  }
  base.entryCount = count;

  // Phase 1: Write Bank 0 as PREPARED
  PersistentRxReplayRecord prep = base;
  prep.generation = currentGen + 1;
  prep.commitState = NONCE_STATE_PREPARED;
  prep.crc32 = calculateCrc32(reinterpret_cast<const uint8_t*>(&prep), payloadLen);
  *rxNvsBank0 = prep;

  // Phase 2: Commit Bank 1 as COMMITTED
  PersistentRxReplayRecord comm1 = base;
  comm1.generation = currentGen + 2;
  comm1.commitState = NONCE_STATE_COMMITTED;
  comm1.crc32 = calculateCrc32(reinterpret_cast<const uint8_t*>(&comm1), payloadLen);
  *rxNvsBank1 = comm1;

  // Phase 3: Finalize Bank 0 as COMMITTED
  PersistentRxReplayRecord comm0 = base;
  comm0.generation = currentGen + 3;
  comm0.commitState = NONCE_STATE_COMMITTED;
  comm0.crc32 = calculateCrc32(reinterpret_cast<const uint8_t*>(&comm0), payloadLen);
  *rxNvsBank0 = comm0;

  if (rxSyncCb) {
    rxSyncCb(rxNvsBank0, rxNvsBank1, rxSyncCtx);
  }
  return true;
}

bool ReplayProtection::initReceiverStorage(PersistentRxReplayRecord *flashBank0,
                                             PersistentRxReplayRecord *flashBank1) {
  if (!flashBank0 || !flashBank1) return false;
  rxNvsBank0 = flashBank0;
  rxNvsBank1 = flashBank1;

  size_t payloadLen = sizeof(PersistentRxReplayRecord) - sizeof(uint32_t);
  bool b0Blank = isRxRecordBlank(rxNvsBank0);
  bool b1Blank = isRxRecordBlank(rxNvsBank1);

  bool b0Valid = (!b0Blank &&
                  rxNvsBank0->magic == MSCB_RX_REPLAY_MAGIC &&
                  rxNvsBank0->entryCount <= MSCB_PERSISTED_RX_SLOTS &&
                  rxNvsBank0->crc32 == calculateCrc32(reinterpret_cast<const uint8_t*>(rxNvsBank0), payloadLen));
  bool b1Valid = (!b1Blank &&
                  rxNvsBank1->magic == MSCB_RX_REPLAY_MAGIC &&
                  rxNvsBank1->entryCount <= MSCB_PERSISTED_RX_SLOTS &&
                  rxNvsBank1->crc32 == calculateCrc32(reinterpret_cast<const uint8_t*>(rxNvsBank1), payloadLen));

  // Case 1: Clean blank dual-flash on first commissioning boot
  if (b0Blank && b1Blank) {
    memset(table, 0, sizeof(table));
    rxStorageReady = true;
    rxStorageCorrupt = false;
    return commitRxToNvs();
  }

  // Case 2: Interrupted initial format during Phase 1 (Bank 0 PREPARED gen=1, Bank 1 still blank)
  if (b0Valid && rxNvsBank0->commitState == NONCE_STATE_PREPARED &&
      rxNvsBank0->generation == 1 && b1Blank) {
    populateFromRxRecord(rxNvsBank0);
    rxStorageReady = true;
    rxStorageCorrupt = false;
    return commitRxToNvs();
  }

  // Strict fail-closed if either non-blank bank has invalid magic/CRC/bounds
  if (!b0Valid || !b1Valid) {
    memset(table, 0, sizeof(table));
    rxStorageReady = false;
    rxStorageCorrupt = true;
    return false;
  }

  // Case 3: Both COMMITTED with matching payload
  if (rxNvsBank0->commitState == NONCE_STATE_COMMITTED &&
      rxNvsBank1->commitState == NONCE_STATE_COMMITTED &&
      rxNvsBank0->entryCount == rxNvsBank1->entryCount &&
      memcmp(rxNvsBank0->entries, rxNvsBank1->entries, sizeof(rxNvsBank0->entries)) == 0) {
    populateFromRxRecord(rxNvsBank0);
    rxStorageReady = true;
    rxStorageCorrupt = false;
    return true;
  }

  // Case 4: Interrupted between Phase 1 (Bank 0 PREPARED, newer generation) and Phase 2 (Bank 1 COMMITTED)
  if (rxNvsBank0->commitState == NONCE_STATE_PREPARED &&
      rxNvsBank1->commitState == NONCE_STATE_COMMITTED &&
      rxNvsBank0->generation > rxNvsBank1->generation) {
    populateFromRxRecord(rxNvsBank0);
    rxStorageReady = true;
    rxStorageCorrupt = false;
    return commitRxToNvs();
  }

  // Case 5: Interrupted between Phase 2 (Bank 1 COMMITTED, newer generation) and Phase 3 (Bank 0 COMMITTED)
  if (rxNvsBank0->commitState == NONCE_STATE_PREPARED &&
      rxNvsBank1->commitState == NONCE_STATE_COMMITTED &&
      rxNvsBank1->generation > rxNvsBank0->generation &&
      rxNvsBank0->entryCount == rxNvsBank1->entryCount &&
      memcmp(rxNvsBank0->entries, rxNvsBank1->entries, sizeof(rxNvsBank0->entries)) == 0) {
    populateFromRxRecord(rxNvsBank1);
    rxStorageReady = true;
    rxStorageCorrupt = false;
    return commitRxToNvs();
  }

  // Unreconcilable mismatch -> strict fail-closed
  memset(table, 0, sizeof(table));
  rxStorageReady = false;
  rxStorageCorrupt = true;
  return false;
}

bool ReplayProtection::reprovisionReceiverStorage(PersistentRxReplayRecord *flashBank0,
                                                    PersistentRxReplayRecord *flashBank1) {
  if (!flashBank0 || !flashBank1) return false;
  memset(flashBank0, 0xFF, sizeof(PersistentRxReplayRecord));
  memset(flashBank1, 0xFF, sizeof(PersistentRxReplayRecord));
  rxNvsBank0 = flashBank0;
  rxNvsBank1 = flashBank1;
  memset(table, 0, sizeof(table));
  rxStorageReady = true;
  rxStorageCorrupt = false;
  return commitRxToNvs();
}

int ReplayProtection::findOrAllocateIndex(uint16_t nodeId) {
  if (nodeId == 0x0000 || nodeId == 0xFFFF) return -1;
  if (nodeId < MSCB_MAX_TRACKED_NODES) {
    return (int)nodeId;
  }
  // Fallback linear scan
  int freeIdx = -1;
  for (int i = 0; i < MSCB_MAX_TRACKED_NODES; i++) {
    if (table[i].initialized && table[i].node_id == nodeId) return i;
    if (!table[i].initialized && freeIdx == -1) freeIdx = i;
  }
  return freeIdx;
}

const MscbNodeReplayState* ReplayProtection::getNodeState(uint16_t nodeId) const {
  if (nodeId < MSCB_MAX_TRACKED_NODES && table[nodeId].initialized) {
    return &table[nodeId];
  }
  for (int i = 0; i < MSCB_MAX_TRACKED_NODES; i++) {
    if (table[i].initialized && table[i].node_id == nodeId) return &table[i];
  }
  return NULL;
}

void ReplayProtection::registerNewSession(uint16_t nodeId, uint32_t newSessionId, uint32_t keyEpoch, uint32_t startSeq) {
  int idx = findOrAllocateIndex(nodeId);
  if (idx < 0) return;

  MscbNodeReplayState *entry = &table[idx];
  entry->node_id = nodeId;
  entry->initialized = true;
  entry->current_session_id = newSessionId;
  entry->key_epoch = keyEpoch;
  entry->max_seq = startSeq;
  entry->window_mask = 1ULL;
  if (rxStorageReady && rxNvsBank0 && rxNvsBank1) {
    commitRxToNvs();
  }
}

void ReplayProtection::handleKeyRotation(uint16_t nodeId, uint32_t newKeyEpoch) {
  int idx = findOrAllocateIndex(nodeId);
  if (idx < 0) return;

  MscbNodeReplayState *entry = &table[idx];
  if (entry->initialized) {
    entry->key_epoch = newKeyEpoch;
    entry->max_seq = 0;
    entry->window_mask = 0ULL;
    if (rxStorageReady && rxNvsBank0 && rxNvsBank1) {
      commitRxToNvs();
    }
  }
}

ReplayCheckResult ReplayProtection::checkPacket(uint16_t nodeId, uint32_t sessionId, uint32_t keyEpoch, uint32_t seq) {
  if (rxStorageCorrupt || ((rxNvsBank0 != NULL || rxNvsBank1 != NULL) && !rxStorageReady)) {
    return REPLAY_ERR_TOO_OLD_WINDOW_EXCEEDED;
  }
  int idx = findOrAllocateIndex(nodeId);
  if (idx < 0) return REPLAY_ERR_UNKNOWN_NODE;

  MscbNodeReplayState *entry = &table[idx];
  if (!entry->initialized) {
    return REPLAY_OK_NEW_PACKET;
  }

  // 1. Key Epoch check
  if (keyEpoch < entry->key_epoch) {
    entry->total_replays_detected++;
    return REPLAY_ERR_KEY_EPOCH_MISMATCH;
  }

  // 2. Session Token check
  // NOTE: bootSessionId is an unforgeable random token; do NOT perform numeric < or > ordering!
  if (sessionId != entry->current_session_id) {
    // If packet comes with a different session ID without handshake registration:
    entry->total_replays_detected++;
    return REPLAY_ERR_STALE_SESSION;
  }

  // Higher key epoch starts a clean monotonic epoch window once authenticated
  if (keyEpoch > entry->key_epoch) {
    return REPLAY_OK_NEW_PACKET;
  }

  // 3. Monotonic Sequence check within active session
  if (seq > entry->max_seq) {
    return REPLAY_OK_NEW_PACKET;
  }

  uint32_t diff = entry->max_seq - seq;
  if (diff >= MSCB_REPLAY_WINDOW_BITS) {
    entry->total_replays_detected++;
    return REPLAY_ERR_TOO_OLD_WINDOW_EXCEEDED;
  }

  if (entry->window_mask & (1ULL << diff)) {
    entry->total_replays_detected++;
    return REPLAY_ERR_DUPLICATE_PACKET;
  }

  // Out-of-order in-window new packet
  return REPLAY_OK_NEW_PACKET;
}

bool ReplayProtection::commitPacket(uint16_t nodeId, uint32_t sessionId, uint32_t keyEpoch, uint32_t seq) {
  if (rxStorageCorrupt || ((rxNvsBank0 != NULL || rxNvsBank1 != NULL) && !rxStorageReady)) {
    return false;
  }
  int idx = findOrAllocateIndex(nodeId);
  if (idx < 0) return false;

  MscbNodeReplayState *entry = &table[idx];
  bool dirty = false;
  if (!entry->initialized) {
    entry->node_id = nodeId;
    entry->initialized = true;
    entry->current_session_id = sessionId;
    entry->key_epoch = keyEpoch;
    entry->max_seq = seq;
    entry->window_mask = 1ULL;
    dirty = true;
  } else if (keyEpoch > entry->key_epoch && sessionId == entry->current_session_id) {
    entry->key_epoch = keyEpoch;
    entry->max_seq = seq;
    entry->window_mask = 1ULL;
    dirty = true;
  } else if (seq > entry->max_seq) {
    uint32_t shift = seq - entry->max_seq;
    if (shift >= MSCB_REPLAY_WINDOW_BITS) {
      entry->window_mask = 1ULL;
    } else {
      entry->window_mask = (entry->window_mask << shift) | 1ULL;
    }
    entry->max_seq = seq;
    dirty = true;
  } else {
    uint32_t diff = entry->max_seq - seq;
    if (diff < MSCB_REPLAY_WINDOW_BITS && (entry->window_mask & (1ULL << diff)) == 0) {
      entry->window_mask |= (1ULL << diff);
      dirty = true;
    }
  }

  if (dirty && rxStorageReady && rxNvsBank0 && rxNvsBank1) {
    return commitRxToNvs();
  }
  return true;
}
