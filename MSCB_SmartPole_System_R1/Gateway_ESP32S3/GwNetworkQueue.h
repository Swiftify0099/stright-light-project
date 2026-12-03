/**
 * @file GwNetworkQueue.h
 * @brief MSCB Smart Pole Gateway - Bounded Network-Wide Batch Facade (R3.4)
 *
 * Delegates all batch execution, pacing, concurrency control, timeout handling,
 * and ACK classification to the single authoritative GwCommandEngine.
 */

#ifndef GW_NETWORK_QUEUE_H
#define GW_NETWORK_QUEUE_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#if defined(ARDUINO)
  #include <Arduino.h>
#else
  #include "../Tests/ArduinoMock.h"
#endif

#include "GwConfig.h"
#include "GwCommandEngine.h"

enum NetworkTaskState : uint8_t {
  NET_TASK_IDLE        = 0,
  NET_TASK_QUEUED      = 1,
  NET_TASK_DISPATCHED  = 2,
  NET_TASK_CONFIRMED   = 3,
  NET_TASK_PARTIAL     = 4,
  NET_TASK_FAILED      = 5,
  NET_TASK_TIMEOUT     = 6,
  NET_TASK_OFFLINE     = 7
};

inline const char* networkTaskStateToString(NetworkTaskState s) {
  switch (s) {
    case NET_TASK_IDLE:       return "IDLE";
    case NET_TASK_QUEUED:     return "QUEUED";
    case NET_TASK_DISPATCHED: return "DISPATCHED";
    case NET_TASK_CONFIRMED:  return "CONFIRMED";
    case NET_TASK_PARTIAL:    return "PARTIAL";
    case NET_TASK_FAILED:     return "FAILED";
    case NET_TASK_TIMEOUT:    return "TIMEOUT";
    case NET_TASK_OFFLINE:    return "OFFLINE";
    default:                  return "UNKNOWN";
  }
}

struct NetworkPoleTask {
  uint16_t         poleId;
  uint8_t          action;
  uint8_t          feederId;
  uint8_t          expectedMask;
  uint32_t         seqNumber;
  NetworkTaskState state;
  uint32_t         dispatchTimeMs;
  uint8_t          retries;
  uint8_t          receivedAckMask;
  uint8_t          terminalAckMask;
  uint8_t          outputConfirmedMask;
  uint8_t          auxConfirmedMask;
  uint8_t          mcbFaultMask;
  uint8_t          rejectedMask;
};

class GwNetworkQueue {
public:
  GwNetworkQueue();

  bool begin();
  void service();

  bool startNetworkBatch(uint8_t action, int64_t adminChatId);
  void onFeederAck(const PktFeederAckPayload& ack);

  bool isInProgress() const;
  uint8_t getAction() const;
  uint8_t getTotalPoles() const { return totalPoles; }
  uint8_t getDispatchedCount() const { return dispatchedCount; }
  uint8_t getCompletedCount() const { return completedCount; }
  uint8_t getPartialCount() const { return partialCount; }
  uint8_t getFailedCount() const { return failedCount; }
  const NetworkPoleTask* getTask(uint8_t idx) const {
    return (idx < totalPoles) ? &tasks[idx] : nullptr;
  }

  void cancelBatch();

private:
  void syncFromEngine();

  bool            ownsEngineBatch;
  uint8_t         batchAction;
  uint8_t         totalPoles;
  uint8_t         dispatchedCount;
  uint8_t         completedCount;
  uint8_t         partialCount;
  uint8_t         failedCount;
  NetworkPoleTask tasks[GW_MAX_MANAGED_POLES];
};

extern GwNetworkQueue gwNetworkQueue;

#endif // GW_NETWORK_QUEUE_H
