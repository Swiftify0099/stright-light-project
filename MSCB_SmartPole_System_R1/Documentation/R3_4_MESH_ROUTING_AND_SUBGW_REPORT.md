# MSCB Smart Pole R3.4 — Mesh Routing, Forwarding & Sub-Gateway Report

## 1. Downlink Route Resolution & Sub-GW Multi-Hop Forwarding

1. **Gateway First-Hop Resolution (`GwMeshCoordinator::resolveDownlinkFirstHop`)**: Walks registered parent pointers up to `GW_MESH_MAX_HOPS` with cycle protection to select the true direct RF neighbor (`nextHop`) for 1-to-6-hop destinations while computing the per-hop `hopAuthToken`.
2. **Sub-Gateway Relay (`PoleMeshRouter::handleReceivedWireFrame` `L1199-1514`)**:
   - Enforces self-loop (`srcAddress == myNodeId`, `previousHopAddress == myNodeId`), magic/version, payload bounds, replay cache, and `hopAuthToken` cryptographic verification on every frame.
   - **Uplink (`dstAddress == MSCB_GATEWAY_NODE_ID`)**: Records reverse breadcrumb routes (`recordReverseRoute(srcAddress, prevHop, payloadMac)`) and rewrites `nextHop = selectedParent` + fresh `hopAuthToken`.
   - **Downlink (`dstAddress != myNodeId`)**: Requires `frame.header.nextHop == myNodeId` and resolves child/descendant next hop via descendant table, MAC reverse route, or node reverse breadcrumb (`lookupDescendantNextHop`, `lookupReverseHopByMac`, `lookupReverseHopByNode`), preventing reflection back up `primaryParent` or `prevHop`.

---

## 2. Sub-Gateway Local Relays vs. Complete Subtree Separation

| Capability | Target Kind | Behavior | Guards |
| :--- | :--- | :--- | :--- |
| **Sub-GW Local Control** | `CMD_TARGET_SUBGW_LOCAL` (`SUBGW_CONF:` / `SUBGW_EXEC:` / `/subgw_on` / `/subgw_off`) | Commands ONLY the Sub-GW's 6 physical relay channels; mesh child routing continues uninterrupted | Blocks `PENDING_ACK` targets and rejects nodes with `0` active children (redirects to leaf Pole Detail) |
| **Complete Sub-GW Subtree** | `CMD_TARGET_SUBGW_SUBTREE` (`SUBTREE_CONF:` / `SUBTREE_EXEC:` / `/subtree_on` / `/subtree_off`) | Iterative cycle-guarded BFS collecting `rootSubGwId` AND every active descendant across rank 1..N | Tracks `visited[]` to stop routing cycles (`cycleDetectedCount`), skips `PENDING_ACK` nodes (`skippedPendingCount`), and continues BFS traversal even if an intermediate Sub-GW has `skippedNoFeedersCount > 0` |

---

## 3. Reverse ACK Pipeline & Wire E2E Verification

Verified end-to-end across a 2-hop hierarchy (`Gateway 0x0001 <-> Sub-GW 0x0002 <-> Leaf 0x0003`) in `test_r3_4_wire_e2e_pipeline.cpp` (`16/16 PASS`) and `test_r4_6node_mesh_telegram.cpp` (`123/123 PASS`):

- **Time-Sync Breadcrumb & Auth**: Broadcast `PKT_CMD_TIME_SYNC` forwarded by `0x0002` (`hopCount=1`), verified by `0x0003`; signed `PKT_CMD_TIME_SYNC_ACK` reverse-forwarded by `0x0002 -> 0x0001` cleanly populates reverse routes and confirms `TIME_SYNC_CONFIRMED`.
- **Command & 3-Stage Reverse ACK**: `F_SET:3:2:1` & `F_SET:3:2:0` route via `nextHop = 0x0002 -> 0x0003`; `PoleFeederManager` emits all three `PKT_CMD_FEEDER_ACK` progression frames (`FEEDER_ACK_RECEIVED`, `FEEDER_ACK_ACCEPTED`, terminal `FEEDER_ACK_REJECTED_LOCKED` on ON / `FEEDER_ACK_FEEDBACK_NOT_CONNECTED` on OFF) which reverse-forward back to Gateway and render truthful verdicts in Telegram.
