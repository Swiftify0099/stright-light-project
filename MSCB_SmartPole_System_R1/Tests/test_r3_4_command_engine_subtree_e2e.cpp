/**
 * @file test_r3_4_command_engine_subtree_e2e.cpp
 * @brief MSCB Smart Pole System R3.4 — Unified Command Engine, All 10 Target
 * Kinds, Recursive Sub-GW Subtree BFS, Cycle Guard & Mixed Outcome E2E Suite
 */

#include "ArduinoMock.h"
#include <cstring>
#include <iostream>
#include <set>

#include "../Gateway_ESP32S3/GwAuditLog.h"
#include "../Gateway_ESP32S3/GwCommandEngine.h"
#include "../Gateway_ESP32S3/GwCommandTargetResolver.h"
#include "../Gateway_ESP32S3/GwConfig.h"
#include "../Gateway_ESP32S3/GwHeartbeatMonitor.h"
#include "../Gateway_ESP32S3/GwMeshCoordinator.h"
#include "../Gateway_ESP32S3/GwNetworkQueue.h"
#include "../Gateway_ESP32S3/GwNodeRegistry.h"
#include "../Gateway_ESP32S3/GwRadioDriver.h"
#include "../Gateway_ESP32S3/GwScheduleManager.h"
#include "../Gateway_ESP32S3/GwTelegramBot.h"
#include "../Gateway_ESP32S3/GwWiFiManager.h"
#include "../MSCBShared/CommandSecurity.h"
#include "../MSCBShared/NetworkTypes.h"
#include "../MSCBShared/Protocol.h"

MockSerial Serial;

static int g_pass = 0;
static int g_fail = 0;

static void checkAssert(bool cond, const char* msg, int line) {
  if (cond) {
    std::cout << "  [PASS] " << msg << std::endl;
    g_pass++;
  } else {
    std::cout << "  [FAIL] " << msg << " (Line " << line << ")" << std::endl;
    g_fail++;
  }
}
#define CHECK(cond, msg) checkAssert((cond), (msg), __LINE__)

static uint16_t addPole(const uint8_t mac[6], const char* name, const char* loc,
                        uint16_t parentId, uint32_t nonce, bool confirmHandshake) {
  PktRegisterRequestPayload req;
  memset(&req, 0, sizeof(req));
  memcpy(req.macAddress, mac, 6);
  req.nodeType = 1;
  req.firmwareVersion = 10;
  req.candidateParent1 = parentId;
  req.sessionToken = 0x90000000UL + nonce;
  req.nonce = nonce;
  cmdSecurity.computeRegisterRequestAuth(req, req.authTag);

  PktRegisterResponsePayload resp;
  if (gwRegistry.handleJoinRequest(req, -68, 9, resp) != REG_RESP_PENDING_APPROVAL) {
    return 0;
  }
  uint16_t outId = 0;
  if (!gwRegistry.approvePending(mac, outId, name, loc, "ADMIN")) {
    return 0;
  }
  if (confirmHandshake) {
    gwRegistry.confirmPoleHandshake(outId);
  }
  return outId;
}

static void injectFeederAck(uint16_t poleId, uint32_t seqNum, uint8_t feederId,
                            FeederCommandAckState state, uint8_t relayMask,
                            uint8_t auxMask, uint8_t mcbMask,
                            uint8_t auxValid = 1, uint8_t mcbValid = 1) {
  PktFeederAckPayload ack;
  memset(&ack, 0, sizeof(ack));
  ack.poleId = poleId;
  ack.feederId = feederId;
  ack.sequenceNumber = seqNum;
  ack.ackState = state;
  ack.currentRelayMask = relayMask;
  ack.currentAuxMask = auxMask;
  ack.currentMcbMask = mcbMask;
  ack.auxFeedbackValid = auxValid;
  ack.mcbStatusValid = mcbValid;

  MeshWireFrame f;
  memset(&f, 0, sizeof(f));
  f.header.magic[0] = MSCB_PROTOCOL_MAGIC_0;
  f.header.magic[1] = MSCB_PROTOCOL_MAGIC_1;
  f.header.version = MSCB_PROTOCOL_VERSION;
  f.header.type = PKT_CMD_FEEDER_ACK;
  f.header.srcAddress = poleId;
  f.header.dstAddress = MSCB_GATEWAY_NODE_ID;
  f.header.nextHop = MSCB_GATEWAY_NODE_ID;
  f.header.previousHopAddress = poleId;
  f.header.maxHops = 6;
  f.header.seqNumber = (uint16_t)(seqNum & 0xFFFFU) + feederId;
  f.header.payloadLen = sizeof(ack);
  memcpy(f.payload, &ack, sizeof(ack));
  f.header.hopAuthToken = cmdSecurity.computeFrameHopAuthToken(f);
  gwMesh.processIncomingWireFrame(f, -65, 9);
}

int main() {
  std::cout << "\n========================================================\n";
  std::cout << " R3.4 COMMAND ENGINE, 10 TARGET KINDS & SUBTREE E2E SUITE\n";
  std::cout << "========================================================\n";

  const uint8_t kMaster[MSCB_KEY_LEN_BYTES] = {
      0x10, 0x20, 0x30, 0x40, 0x50, 0x60, 0x70, 0x80,
      0x11, 0x21, 0x31, 0x41, 0x51, 0x61, 0x71, 0x81,
      0x12, 0x22, 0x32, 0x42, 0x52, 0x62, 0x72, 0x82,
      0x13, 0x23, 0x33, 0x43, 0x53, 0x63, 0x73, 0x83};
  cmdSecurity.provisionKey(kMaster, sizeof(kMaster), 1);

  gwRadio.begin();
  gwRadio.setRadioDetected(true);
  gwRegistry.begin();
  gwHeartbeat.begin();
  gwAuditLog.begin();
  gwCmdEngine.begin();
  gwMesh.begin();
  gwSchedule.begin();
  gwWifi.begin();
  gwWifi.setConnected(true);
  gwTelegram.begin();

  const int64_t chatId = 5505296197LL;
  gwTelegram.setTestAllowlistOverride(&chatId, 1);

  g_simulatedMillis = 5000UL;

  // Build topology:
  //   0x0001 GW
  //     ├── 0x0002 (Sub-GW Root)
  //     │     ├── 0x0003 (Child Sub-GW)
  //     │     │     ├── 0x0004 (Grandchild Leaf)
  //     │     │     └── 0x0007 (Pending ACK child — MUST be skipped!)
  //     │     └── 0x0005 (Direct child Leaf)
  //     └── 0x0006 (Sibling Leaf directly on GW)
  const uint8_t m2[6] = {0xAA, 0x01, 0x00, 0x00, 0x00, 0x02};
  const uint8_t m3[6] = {0xAA, 0x01, 0x00, 0x00, 0x00, 0x03};
  const uint8_t m4[6] = {0xAA, 0x01, 0x00, 0x00, 0x00, 0x04};
  const uint8_t m5[6] = {0xAA, 0x01, 0x00, 0x00, 0x00, 0x05};
  const uint8_t m6[6] = {0xAA, 0x01, 0x00, 0x00, 0x00, 0x06};
  const uint8_t m7[6] = {0xAA, 0x01, 0x00, 0x00, 0x00, 0x07};

  uint16_t id2 = addPole(m2, "SubGW-2", "Main Rd", MSCB_GATEWAY_NODE_ID, 1, true);
  uint16_t id3 = addPole(m3, "SubGW-3", "East Ln", id2, 2, true);
  uint16_t id4 = addPole(m4, "Leaf-4", "Alley 4", id3, 3, true);
  uint16_t id5 = addPole(m5, "Leaf-5", "Alley 5", id2, 4, true);
  uint16_t id6 = addPole(m6, "Sibling-6", "West Rd", MSCB_GATEWAY_NODE_ID, 5, true);
  uint16_t id7 = addPole(m7, "Pending-7", "Alley 7", id3, 6, false);

  CHECK(id2 == 2 && id3 == 3 && id4 == 4 && id5 == 5 && id6 == 6 && id7 == 7,
        "Topology provisioned with Sub-GW Root, Child Sub-GW, Grandchild, Leaf, Sibling, Pending");

  // ------------------------------------------------------------------
  // 1. Target Kinds 1..4 (Single Pole, Single Feeder, All 6, Selected Mask)
  // ------------------------------------------------------------------
  {
    GwCommandRequest r1;
    gwInitCommandRequest(r1, CMD_TARGET_SINGLE_FEEDER, id6, 3, 0, 1, chatId, "TEST");
    GwResolvedTargets res1;
    char err[96] = {0};
    gwRadio.clearCapturedTx();
    CHECK(gwCmdEngine.submitRequest(r1, err, sizeof(err), &res1) && res1.count == 1 &&
              res1.nodes[0].feederId == 3 && res1.nodes[0].expectedMask == 0x04,
          "TargetKind CMD_TARGET_SINGLE_FEEDER resolves single channel F3");
    MeshWireFrame txF;
    CHECK(gwRadio.popCapturedTx(txF) && txF.header.type == PKT_CMD_FEEDER_SWITCH,
          "CMD_TARGET_SINGLE_FEEDER transmits wire frame");
    PktFeederCmdPayload cmdP;
    memcpy(&cmdP, txF.payload, sizeof(cmdP));
    CHECK(cmdP.feederId == 3 && cmdP.groupMask == 0x00,
          "Single-feeder wire packet enforces feederId=3 and groupMask=0x00");
    injectFeederAck(id6, cmdP.sequenceNumber, 3, FEEDER_ACK_CONTACTOR_CLOSED, 0x04, 0x04, 0x00);
    GwSingleCommandResult done1;
    CHECK(gwCmdEngine.pollSingleResult(done1) && done1.valid &&
              done1.exec.status == CMD_EXEC_CONFIRMED_AUX,
          "Single-feeder ACK resolves to CMD_EXEC_CONFIRMED_AUX");
  }

  {
    GwCommandRequest rMask;
    gwInitCommandRequest(rMask, CMD_TARGET_POLE_FEEDER_MASK, id6, 0, 0x0A, 1, chatId, "MASK");
    GwResolvedTargets resMask;
    gwRegistry.setFeederStatus(id6, 2, FEEDER_STATUS_DEACTIVATED); // disable F2 -> only F4 (0x08) remains!
    CHECK(gwCmdEngine.submitRequest(rMask, nullptr, 0, &resMask) &&
              resMask.count == 1 && resMask.nodes[0].expectedMask == 0x08,
          "CMD_TARGET_POLE_FEEDER_MASK filters out deactivated feeders cleanly");
    gwCmdEngine.onFeederAck(PktFeederAckPayload{}); // no-op safety
    g_simulatedMillis += 15000UL;
    gwCmdEngine.service();
    {
      GwSingleCommandResult drSr;
      while (gwCmdEngine.pollSingleResult(drSr)) {}
      GwTrackedCommand drTc;
      while (gwMesh.pollCompletedCommand(drTc)) {}
    }
    // Complete it cleanly via injected ACK
    gwRadio.clearCapturedTx();
    gwCmdEngine.submitRequest(rMask, nullptr, 0, &resMask);
    MeshWireFrame tf;
    PktFeederCmdPayload cp;
    if (gwRadio.popCapturedTx(tf)) {
      memcpy(&cp, tf.payload, sizeof(cp));
      injectFeederAck(id6, cp.sequenceNumber, 4, FEEDER_ACK_FEEDBACK_NOT_CONNECTED, 0x08, 0x00, 0x00, 0, 0);
    }
    g_simulatedMillis += 10000UL;
    gwCmdEngine.service();
    GwSingleCommandResult sr;
    while (gwCmdEngine.pollSingleResult(sr)) {}
    gwRegistry.setFeederStatus(id6, 2, FEEDER_STATUS_ACTIVE);
  }

  {
    GwCommandRequest rSinglePole, rAllFdr;
    gwInitCommandRequest(rSinglePole, CMD_TARGET_SINGLE_POLE, id5, 0, 0, 1, chatId, "SP");
    gwInitCommandRequest(rAllFdr, CMD_TARGET_POLE_ALL_FEEDERS, id5, 0, 0, 0, chatId, "PA");
    GwResolvedTargets rs, ra;
    CHECK(GwCommandTargetResolver::resolve(rSinglePole, rs) && rs.nodes[0].expectedMask == 0x3F,
          "CMD_TARGET_SINGLE_POLE targets controllable 0x3F mask");
    CHECK(GwCommandTargetResolver::resolve(rAllFdr, ra) && ra.nodes[0].expectedMask == 0x3F,
          "CMD_TARGET_POLE_ALL_FEEDERS targets all 6 controllable feeders");
  }

  // ------------------------------------------------------------------
  // 2. Target Kind 7 (SUBGW_LOCAL) vs Target Kind 8 (SUBGW_SUBTREE)
  // ------------------------------------------------------------------
  {
    GwCommandRequest rLocal;
    gwInitCommandRequest(rLocal, CMD_TARGET_SUBGW_LOCAL, id2, 0, MSCB_FEEDER_MASK_ALL, 1, chatId, "SGL");
    GwResolvedTargets resL;
    CHECK(GwCommandTargetResolver::resolve(rLocal, resL) && resL.count == 1 &&
              resL.nodes[0].poleId == id2 && resL.nodes[0].isSubGwRoot,
          "CMD_TARGET_SUBGW_LOCAL targets ONLY Sub-GW 0x0002 own relays");

    GwCommandRequest rTree;
    gwInitCommandRequest(rTree, CMD_TARGET_SUBGW_SUBTREE, id2, 0, MSCB_FEEDER_MASK_ALL, 1, chatId, "TREE");
    GwResolvedTargets resT;
    CHECK(GwCommandTargetResolver::resolve(rTree, resT) && resT.count == 4 &&
              resT.skippedPendingCount == 1,
          "CMD_TARGET_SUBGW_SUBTREE resolves 4 active nodes (2,3,4,5) and skips pending 0x0007");
    std::set<uint16_t> treeIds;
    for (uint8_t i = 0; i < resT.count; i++) treeIds.insert(resT.nodes[i].poleId);
    CHECK(treeIds.count(id2) && treeIds.count(id3) && treeIds.count(id4) && treeIds.count(id5) &&
              treeIds.count(id6) == 0 && treeIds.count(id7) == 0,
          "Subtree excludes external sibling 0x0006 and pending 0x0007");
  }

  // ------------------------------------------------------------------
  // 3. Sub-GW with ALL Local Feeders Deactivated Still Traverses Children + Cycle Guard
  // ------------------------------------------------------------------
  {
    for (uint8_t f = 1; f <= 6; f++) gwRegistry.setFeederStatus(id2, f, FEEDER_STATUS_DEACTIVATED);
    RegisteredPole* p4 = gwRegistry.findPoleById(id4);
    uint16_t origPar4 = p4->primaryParent;
    // Inject corrupt cyclic link id2 -> id4 temporarily to test cycle protection
    RegisteredPole* p2 = gwRegistry.findPoleById(id2);
    uint16_t origPar2 = p2->primaryParent;
    p2->primaryParent = id4;

    GwCommandRequest rTree2;
    gwInitCommandRequest(rTree2, CMD_TARGET_SUBGW_SUBTREE, id2, 0, MSCB_FEEDER_MASK_ALL, 1, chatId, "TR2");
    GwResolvedTargets res2;
    CHECK(GwCommandTargetResolver::resolve(rTree2, res2) &&
              res2.count == 3 &&
              res2.skippedNoFeedersCount == 1 &&
              res2.cycleDetectedCount >= 1,
          "Subtree BFS continues past deactivated root 0x0002 to descendants (3,4,5) and blocks cycle");

    p2->primaryParent = origPar2;
    p4->primaryParent = origPar4;
    for (uint8_t f = 1; f <= 6; f++) gwRegistry.setFeederStatus(id2, f, FEEDER_STATUS_ACTIVE);
  }

  // ------------------------------------------------------------------
  // 4. Execute Subtree Batch with Mixed Outcomes (AUX / NoAUX / MCB Trip / Timeout)
  // ------------------------------------------------------------------
  {
    GwCommandRequest rTreeExec;
    gwInitCommandRequest(rTreeExec, CMD_TARGET_SUBGW_SUBTREE, id2, 0, MSCB_FEEDER_MASK_ALL, 1, chatId, "TREE_E");
    gwRadio.clearCapturedTx();
    CHECK(gwCmdEngine.submitRequest(rTreeExec), "Submitted full Sub-GW Subtree batch");

    // Step through settle budget to dispatch all 4 targets, injecting mixed ACKs
    uint16_t ackedPoles = 0;
    for (int step = 0; step < 30 && gwCmdEngine.isBatchActive(); step++) {
      g_simulatedMillis += 1800UL;
      gwCmdEngine.service();
      MeshWireFrame tf;
      while (gwRadio.popCapturedTx(tf)) {
        if (tf.header.type != PKT_CMD_FEEDER_SWITCH) continue;
        PktFeederCmdPayload cp;
        memcpy(&cp, tf.payload, sizeof(cp));
        if (tf.header.dstAddress == id2) {
          for (uint8_t f = 1; f <= 6; f++)
            injectFeederAck(id2, cp.sequenceNumber, f, FEEDER_ACK_CONTACTOR_CLOSED, 0x3F, 0x3F, 0x00, 1, 1);
          ackedPoles++;
        } else if (tf.header.dstAddress == id3) {
          for (uint8_t f = 1; f <= 6; f++)
            injectFeederAck(id3, cp.sequenceNumber, f, FEEDER_ACK_FEEDBACK_NOT_CONNECTED, 0x3F, 0x00, 0x00, 0, 0);
          ackedPoles++;
        } else if (tf.header.dstAddress == id4) {
          injectFeederAck(id4, cp.sequenceNumber, 1, FEEDER_ACK_MCB_TRIPPED, 0x00, 0x00, 0x01, 1, 1);
          for (uint8_t f = 2; f <= 6; f++)
            injectFeederAck(id4, cp.sequenceNumber, f, FEEDER_ACK_CONTACTOR_CLOSED, 0x3E, 0x3E, 0x00, 1, 1);
          ackedPoles++;
        }
        // Intentionally omit ACKs from id5 -> tests honest CMD_EXEC_TIMEOUT!
      }
    }

    GwCommandBatchSummary sum;
    CHECK(ackedPoles == 3 && gwCmdEngine.pollCompletedBatch(sum) && sum.valid,
          "Subtree batch completed after mixed ACKs + honest timeout");
    CHECK(sum.totalTargets == 4 &&
              sum.confirmedAuxCount == 1 &&
              sum.confirmedOutputOnlyCount == 1 &&
              sum.partialCount == 1 &&
              sum.timeoutCount == 1 &&
              sum.mcbFaultTargetCount == 1,
          "Exact batch accounting: 1 AUX, 1 OutputNoAux, 1 Partial(MCB), 1 Timeout");

    char mdBuf[700];
    GwCommandEngine::formatBatchResultMarkdown(sum, mdBuf, sizeof(mdBuf));
    CHECK(strstr(mdBuf, "ISSUES") != nullptr &&
              strstr(mdBuf, "MCB Tripped") != nullptr &&
              strstr(mdBuf, "0x0005(TIMEOUT)") != nullptr,
          "Batch result report exposes issues, MCB trips, and per-pole failure cause");
  }

  // ------------------------------------------------------------------
  // 5. Target Kinds 5, 6, 9, 10 (Logical F1..6, Explicit Group, ALL Active, Emergency OFF Preemption)
  // ------------------------------------------------------------------
  {
    GwCommandRequest rLog, rGrp, rAll;
    gwInitCommandRequest(rLog, CMD_TARGET_LOGICAL_FEEDER_NETWORK, 0, 4, 0, 1, chatId, "LOG4");
    GwResolvedTargets resLog, resGrp, resAll;
    CHECK(GwCommandTargetResolver::resolve(rLog, resLog) && resLog.count == 5,
          "CMD_TARGET_LOGICAL_FEEDER_NETWORK targets F4 across 5 confirmed active poles");

    gwInitCommandRequest(rGrp, CMD_TARGET_POLE_GROUP, 0, 2, 0, 1, chatId, "GRP");
    rGrp.explicitPoleCount = 3;
    rGrp.explicitPoleIds[0] = id2;
    rGrp.explicitPoleIds[1] = id4;
    rGrp.explicitPoleIds[2] = id7; // pending -> skipped
    CHECK(GwCommandTargetResolver::resolve(rGrp, resGrp) && resGrp.count == 2 &&
              resGrp.skippedPendingCount == 1,
          "CMD_TARGET_POLE_GROUP selects explicit subset {2,4} and skips pending 7");

    gwInitCommandRequest(rAll, CMD_TARGET_ALL_ACTIVE_POLES, 0, 0, 0, 1, chatId, "ALL");
    CHECK(GwCommandTargetResolver::resolve(rAll, resAll) && resAll.count == 5,
          "CMD_TARGET_ALL_ACTIVE_POLES resolves all 5 confirmed active poles");

    // Disable F1 on id6; verify normal ALL respects deactivation while EMERGENCY_OFF overrides deactivation!
    gwRegistry.setFeederStatus(id6, 1, FEEDER_STATUS_DEACTIVATED);
    GwCommandRequest rEmerg;
    gwInitCommandRequest(rEmerg, CMD_TARGET_EMERGENCY_OFF, 0, 0, MSCB_FEEDER_MASK_ALL, 0, chatId, "EMERG");
    GwResolvedTargets resEm;
    CHECK(GwCommandTargetResolver::resolve(rEmerg, resEm) && resEm.count == 5,
          "CMD_TARGET_EMERGENCY_OFF includes all 5 active poles");
    bool id6HasF1InEmerg = false;
    for (uint8_t i = 0; i < resEm.count; i++) {
      if (resEm.nodes[i].poleId == id6 && (resEm.nodes[i].expectedMask & 0x01)) id6HasF1InEmerg = true;
    }
    CHECK(id6HasF1InEmerg, "EMERGENCY_OFF overrides soft DEACTIVATED bit so all 6 relays cut OFF safely");

    // Start ALL ON batch, preempt immediately with EMERGENCY_OFF
    CHECK(gwCmdEngine.submitRequest(rAll) && gwCmdEngine.isBatchActive(),
          "ALL ON batch started prior to emergency preemption");
    gwCmdEngine.cancelBatch("EMERGENCY_PREEMPT");
    GwCommandBatchSummary cancelled;
    gwCmdEngine.pollCompletedBatch(cancelled);
    CHECK(gwCmdEngine.submitRequest(rEmerg) && gwCmdEngine.isBatchActive() &&
              gwCmdEngine.getActiveBatch().targetKind == CMD_TARGET_EMERGENCY_OFF,
          "EMERGENCY_OFF preempts active ON batch cleanly");
    g_simulatedMillis += 12000UL;
    for (int s = 0; s < 40 && gwCmdEngine.isBatchActive(); s++) {
      g_simulatedMillis += 2000UL;
      gwCmdEngine.service();
    }
    GwCommandBatchSummary emDone;
    gwCmdEngine.pollCompletedBatch(emDone);
    CHECK(!gwCmdEngine.isBatchActive(), "Preempting EMERGENCY_OFF batch completed cleanly");
    gwRegistry.setFeederStatus(id6, 1, FEEDER_STATUS_ACTIVE);
  }

  // ------------------------------------------------------------------
  // 6. Legacy GwNetworkQueue Compatibility Wrapper Delegates to gwCmdEngine
  // ------------------------------------------------------------------
  {
    CHECK(gwNetworkQueue.startNetworkBatch(1, chatId) &&
              gwNetworkQueue.isInProgress() &&
              gwNetworkQueue.getTotalPoles() == 5,
          "GwNetworkQueue wrapper starts batch inside unified gwCmdEngine");
    const NetworkPoleTask* task0 = gwNetworkQueue.getTask(0);
    CHECK(task0 != nullptr && task0->seqNumber > 0,
          "GwNetworkQueue::getTask exposes dispatched sequence from gwCmdEngine");
    PktFeederAckPayload a;
    memset(&a, 0, sizeof(a));
    a.poleId = task0->poleId;
    a.feederId = 1;
    a.sequenceNumber = task0->seqNumber;
    a.ackState = FEEDER_ACK_COMPLETED;
    a.currentRelayMask = 0x3F;
    a.auxFeedbackValid = 1;
    a.currentAuxMask = 0x3F;
    gwNetworkQueue.onFeederAck(a);
    CHECK((gwNetworkQueue.getTask(0)->outputConfirmedMask & 0x01) != 0,
          "GwNetworkQueue::onFeederAck updates unified gwCmdEngine state");
  }

  std::cout << "\n========================================================\n";
  std::cout << " R3.4 COMMAND ENGINE SUITE: " << g_pass << " PASSED, " << g_fail << " FAILED\n";
  std::cout << "========================================================\n";
  return (g_fail == 0) ? 0 : 1;
}
